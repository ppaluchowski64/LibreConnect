#include <NetworkMicrophoneModule.h>
#include <VMicAPI.h>
#include <VMicTypes.h>
#include <NetworkMicrophoneEvents.h>
#include <MicrophoneTypes.h>

#include <opus/opus.h>
#include <array>
#include <chrono>
#include <cstring>

namespace {
    constexpr int kAudioSampleRate = 48000;
    constexpr int kFrameSamples = 960; // 20ms at 48kHz
    constexpr size_t kMonoFrameBytes = static_cast<size_t>(kFrameSamples) * sizeof(int16_t);
    constexpr size_t kStereoFrameBytes = kMonoFrameBytes * 2;
    constexpr size_t kJitterRingSize = 16;
    constexpr size_t kTargetPlayoutDepth = 2;  // 40ms jitter tolerance
    constexpr size_t kMaxPlayoutDepth = 5;     // 100ms hard cap against burst/clock drift
    constexpr int kMaxConsecutivePlc = 5;      // 100ms concealment before fading to silence
    constexpr uint32_t kVmicHighWatermarkFrames = 3840; // 80ms queued in VMic ring

    inline int16_t SeqDiff(const uint16_t a, const uint16_t b) {
        return static_cast<int16_t>(a - b);
    }

    struct JitterSlot {
        bool occupied{false};
        uint16_t seq{0};
        std::vector<uint8_t> payload;
    };

    struct AudioJitterBuffer {
        std::mutex mutex;
        std::array<JitterSlot, kJitterRingSize> ringSlots{};
        bool initialized{false};
        bool playoutStarted{false};
        uint16_t nextSeq{0};
        size_t bufferedCount{0};
        bool streamClosed{false};

        void Push(const uint16_t seq, std::vector<uint8_t>&& data) {
            std::lock_guard<std::mutex> lock(mutex);
            if (!initialized) {
                initialized = true;
                nextSeq = seq;
            }

            const int16_t delta = SeqDiff(seq, nextSeq);
            if (delta < 0) {
                // Late packet behind playout cursor; if wildly out of sync (e.g., sender restarted), resync
                if (delta < -32) {
                    ClearLocked();
                    initialized = true;
                    nextSeq = seq;
                } else {
                    return;
                }
            } else if (delta >= static_cast<int16_t>(kJitterRingSize)) {
                // Large jump forward: resync playout window
                ClearLocked();
                initialized = true;
                nextSeq = seq;
            }

            auto& slot = ringSlots[seq % kJitterRingSize];
            if (!slot.occupied) {
                ++bufferedCount;
            }
            slot.occupied = true;
            slot.seq = seq;
            slot.payload = std::move(data);

            // Prevent unbounded latency growth under burst arrival or sender clock drift
            while (bufferedCount > kMaxPlayoutDepth) {
                auto& oldest = ringSlots[nextSeq % kJitterRingSize];
                if (oldest.occupied && oldest.seq == nextSeq) {
                    oldest.occupied = false;
                    --bufferedCount;
                }
                ++nextSeq;
            }

            if (!playoutStarted && bufferedCount >= kTargetPlayoutDepth) {
                playoutStarted = true;
            }
        }

        enum class PopResult {
            WaitForPrime,
            PacketReady,
            FecAvailable,
            Missing
        };

        PopResult PopNext(std::vector<uint8_t>& outPayload) {
            std::lock_guard<std::mutex> lock(mutex);
            if (!initialized || !playoutStarted) {
                return PopResult::WaitForPrime;
            }

            auto& slot = ringSlots[nextSeq % kJitterRingSize];
            if (slot.occupied && slot.seq == nextSeq) {
                outPayload = std::move(slot.payload);
                slot.occupied = false;
                if (bufferedCount > 0) --bufferedCount;
                ++nextSeq;
                return PopResult::PacketReady;
            }

            // Check if nextSeq + 1 is already present so we can use Opus in-band FEC
            const uint16_t lookaheadSeq = static_cast<uint16_t>(nextSeq + 1);
            const auto& nextSlot = ringSlots[lookaheadSeq % kJitterRingSize];
            if (nextSlot.occupied && nextSlot.seq == lookaheadSeq) {
                outPayload = nextSlot.payload; // copy for FEC; keep slot for next tick
                ++nextSeq;
                return PopResult::FecAvailable;
            }

            ++nextSeq;
            return PopResult::Missing;
        }

        void ClearLocked() {
            for (auto& s : ringSlots) {
                s.occupied = false;
            }
            bufferedCount = 0;
            playoutStarted = false;
        }
    };

    void UpmixMonoToStereo(const int16_t* mono, int16_t* stereo, const int samples) {
        for (int i = 0; i < samples; ++i) {
            const int16_t s = mono[i];
            stereo[2 * i] = s;
            stereo[2 * i + 1] = s;
        }
    }
}

void NetworkMicrophoneModule::CreateAudioDevice(const std::string& name) {
    std::shared_ptr<NetworkMicrophoneModule> instance = std::dynamic_pointer_cast<NetworkMicrophoneModule>(shared_from_this());
    asio::post(m_moduleStrand, [instance, name]() {
        // 120ms buffer (5760 frames at 48kHz) instead of 1000ms (48000 frames)
        constexpr uint32_t bufferSize = 5760;
        char id[256]{};

        const VMicResult result = VMic_CreateDevice(name.c_str(), id, bufferSize);
        if (result != VMIC_SUCCESS) {
            const std::unique_ptr<QEvent> event = std::make_unique<VirtualMicrophoneErrorEvent>(result);
            ConnectionManager::SendEvent(event);
            return;
        }

        instance->GetAudioDeviceList();
    });
}

void NetworkMicrophoneModule::SelectDevice(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_deviceID = id;
}

void NetworkMicrophoneModule::GetAudioDeviceList() {
    std::shared_ptr<NetworkMicrophoneModule> instance = std::dynamic_pointer_cast<NetworkMicrophoneModule>(shared_from_this());
    asio::post(m_moduleStrand, [instance]() {
        std::vector<VMicDeviceInfo> devices;
        uint32_t count = 0;

        const VMicResult result1 = VMic_GetAvailableDevices(nullptr, &count);
        if (result1 != VMIC_SUCCESS) {
            const std::unique_ptr<QEvent> event = std::make_unique<VirtualMicrophoneErrorEvent>(result1);
            ConnectionManager::SendEvent(event);
            return;
        }

        devices.resize(count);
        if (count > 0) {
            const VMicResult result2 = VMic_GetAvailableDevices(devices.data(), &count);
            if (result2 != VMIC_SUCCESS) {
                const std::unique_ptr<QEvent> event = std::make_unique<VirtualMicrophoneErrorEvent>(result2);
                ConnectionManager::SendEvent(event);
                return;
            }
            devices.resize(count);
        }

        std::vector<MicrophoneDevice> resultDevices;
        resultDevices.reserve(count);
        for (const auto& device : devices) {
            resultDevices.push_back(MicrophoneDevice{device.name, device.id});
        }

        const std::unique_ptr<QEvent> event = std::make_unique<AudioDeviceListEvent>(resultDevices);
        ConnectionManager::SendEvent(event);
    });
}

asio::awaitable<void> NetworkMicrophoneModule::InitializeStream() {
    std::string deviceId;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        deviceId = m_deviceID;
    }

    constexpr VMicFormat format{
        .sampleRate = AUDIO_SAMPLE_RATE,
        .bitDepth = 16,
        .channels = 2
    };

    VMicHandle handle{};
    const VMicResult result = VMic_OpenDevice(&handle, deviceId.c_str(), &format);
    if (result != VMIC_SUCCESS) {
        Debug::LogError("NetworkMicrophoneModule: Failed to open virtual microphone device: {}", static_cast<int>(result));
        throw std::runtime_error("Failed to open virtual microphone device");
    }

    auto stream = std::make_shared<SRTP::Stream>(
        m_context,
        m_localKey,
        m_remoteKey,
        AUDIO_SAMPLE_RATE
    );

    const UDPEndpoint endpoint = stream->Bind();

    {
        std::lock_guard<std::mutex> lock(m_handleMutex);
        if (m_handle) {
            VMic_StopStream(m_handle);
            VMic_Close(m_handle);
        }
        m_handle = handle;
        if (m_audioStream) {
            m_audioStream->Close();
        }
        m_audioStream = std::move(stream);
    }

    Debug::Log("NetworkMicrophoneModule: SRTP audio stream bound to port {}", endpoint.port());
    ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_START_STREAM, endpoint.port());
    co_return;
}

asio::awaitable<void> NetworkMicrophoneModule::StartStream() {
    std::shared_ptr<SRTP::Stream> stream;
    {
        std::lock_guard<std::mutex> lock(m_handleMutex);
        if (!m_handle || !m_audioStream) {
            co_return;
        }
        const VMicResult result = VMic_StartStream(m_handle);
        if (result != VMIC_SUCCESS) {
            Debug::LogError("NetworkMicrophoneModule: Failed to start virtual microphone stream: {}", static_cast<int>(result));
            co_return;
        }
        stream = m_audioStream;
    }

    const uint64_t generation = m_streamGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto jitter = std::make_shared<AudioJitterBuffer>();
    auto instance = std::dynamic_pointer_cast<NetworkMicrophoneModule>(shared_from_this());

    // Coroutine 1: Receive SRTP packets and push into sequence-ordered jitter buffer
    asio::co_spawn(m_context, [instance, stream, jitter, generation]() -> asio::awaitable<void> {
        std::vector<uint8_t> payload;
        payload.reserve(512);
        try {
            while (instance->m_streamGeneration.load(std::memory_order_acquire) == generation &&
                   (instance->GetModuleState() == ModuleState::Enabling ||
                    instance->GetModuleState() == ModuleState::Enabled)) {
                uint16_t seq = 0;
                uint32_t ts = 0;
                co_await stream->AsyncReceiveRawPacket(payload, seq, ts);
                if (payload.empty()) {
                    continue;
                }

                std::vector<uint8_t> packetCopy;
                packetCopy.swap(payload);
                jitter->Push(seq, std::move(packetCopy));
            }
        } catch (const std::exception& e) {
            if (instance->m_streamGeneration.load(std::memory_order_acquire) == generation) {
                Debug::LogError("NetworkMicrophoneModule: SRTP receive loop error: {}", e.what());
            }
        }

        {
            std::lock_guard<std::mutex> lock(jitter->mutex);
            jitter->streamClosed = true;
        }
        Debug::Log("NetworkMicrophoneModule: SRTP receive loop stopped");
    }, asio::detached);

    // Coroutine 2: 20ms paced Opus decoder + FEC/PLC + drift-controlled virtual mic playout
    asio::co_spawn(m_context, [instance, jitter, generation]() -> asio::awaitable<void> {
        int err = OPUS_OK;
        OpusDecoder* decoder = opus_decoder_create(kAudioSampleRate, 1, &err);
        if (err != OPUS_OK || !decoder) {
            Debug::LogError("NetworkMicrophoneModule: Failed to create Opus decoder: {}", opus_strerror(err));
            co_return;
        }

        std::array<int16_t, kFrameSamples> monoPcm{};
        std::array<int16_t, kFrameSamples * 2> stereoPcm{};
        std::vector<uint8_t> packet;
        packet.reserve(512);

        asio::steady_timer timer(instance->m_context.get_executor());
        auto nextTick = std::chrono::steady_clock::now();
        int consecutivePlc = 0;

        try {
            while (instance->m_streamGeneration.load(std::memory_order_acquire) == generation &&
                   (instance->GetModuleState() == ModuleState::Enabling ||
                    instance->GetModuleState() == ModuleState::Enabled)) {
                nextTick += std::chrono::milliseconds(20);
                const auto now = std::chrono::steady_clock::now();
                if (nextTick < now - std::chrono::milliseconds(60)) {
                    nextTick = now + std::chrono::milliseconds(20);
                }

                timer.expires_at(nextTick);
                co_await timer.async_wait(asio::use_awaitable);

                if (instance->m_streamGeneration.load(std::memory_order_acquire) != generation) {
                    break;
                }

                const auto popRes = jitter->PopNext(packet);
                if (popRes == AudioJitterBuffer::PopResult::WaitForPrime) {
                    continue;
                }

                int decodedFrames = 0;
                bool isLegacyStereoPcm = false;

                if (popRes == AudioJitterBuffer::PopResult::PacketReady) {
                    consecutivePlc = 0;
                    if (packet.size() == kStereoFrameBytes) {
                        // Legacy raw 48kHz stereo PCM fallback
                        std::memcpy(stereoPcm.data(), packet.data(), kStereoFrameBytes);
                        decodedFrames = kFrameSamples;
                        isLegacyStereoPcm = true;
                    } else if (packet.size() == kMonoFrameBytes) {
                        // Legacy raw 48kHz mono PCM fallback
                        std::memcpy(monoPcm.data(), packet.data(), kMonoFrameBytes);
                        decodedFrames = kFrameSamples;
                    } else {
                        decodedFrames = opus_decode(
                            decoder,
                            packet.data(),
                            static_cast<opus_int32>(packet.size()),
                            monoPcm.data(),
                            kFrameSamples,
                            0
                        );
                    }
                } else if (popRes == AudioJitterBuffer::PopResult::FecAvailable) {
                    consecutivePlc = 0;
                    decodedFrames = opus_decode(
                        decoder,
                        packet.data(),
                        static_cast<opus_int32>(packet.size()),
                        monoPcm.data(),
                        kFrameSamples,
                        1 // decode in-band FEC
                    );
                } else {
                    // Missing packet: run Opus PLC briefly, then emit silence
                    ++consecutivePlc;
                    if (consecutivePlc <= kMaxConsecutivePlc) {
                        decodedFrames = opus_decode(
                            decoder,
                            nullptr,
                            0,
                            monoPcm.data(),
                            kFrameSamples,
                            0
                        );
                    } else {
                        monoPcm.fill(0);
                        decodedFrames = kFrameSamples;
                    }
                }

                if (decodedFrames <= 0) {
                    continue;
                }

                if (!isLegacyStereoPcm) {
                    UpmixMonoToStereo(monoPcm.data(), stereoPcm.data(), decodedFrames);
                }

                std::lock_guard<std::mutex> handleLock(instance->m_handleMutex);
                if (!instance->m_handle || instance->m_streamGeneration.load(std::memory_order_acquire) != generation) {
                    break;
                }

                // Gentle clock-drift protection: if VMic ring already holds > 80ms, skip 1 frame
                uint32_t availFrames = 0;
                if (VMic_GetAvailableSpace(instance->m_handle, &availFrames) == VMIC_SUCCESS) {
                    // Ring capacity is ~5760 frames (120ms); < 1920 free means >= 80ms queued
                    if (availFrames < static_cast<uint32_t>(decodedFrames)) {
                        continue;
                    }
                    if (availFrames < (5760 - kVmicHighWatermarkFrames) && decodedFrames == kFrameSamples) {
                        // Drop 1 frame smoothly to prevent latency creep
                        continue;
                    }
                }

                VMic_PushSamples(instance->m_handle, stereoPcm.data(), static_cast<uint32_t>(decodedFrames));
            }
        } catch (const std::exception& e) {
            if (instance->m_streamGeneration.load(std::memory_order_acquire) == generation) {
                Debug::LogError("NetworkMicrophoneModule: Playout loop error: {}", e.what());
            }
        }

        opus_decoder_destroy(decoder);
        Debug::Log("NetworkMicrophoneModule: Opus playout loop stopped");
    }, asio::detached);

    co_return;
}

void NetworkMicrophoneModule::EnableResponseCallbacks() {
    std::shared_ptr<NetworkMicrophoneModule> instance = std::dynamic_pointer_cast<NetworkMicrophoneModule>(shared_from_this());
    ConnectionManager::AddResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_ENABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("NetworkMicrophoneModule: Received enable request");
        if (instance->GetModuleState() == ModuleState::Enabled) {
            Debug::Log("NetworkMicrophoneModule: Already enabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED, true);
            return;
        }
        instance->Enable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_DISABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("NetworkMicrophoneModule: Received disable request");
        if (instance->GetModuleState() == ModuleState::Disabled) {
            Debug::Log("NetworkMicrophoneModule: Already disabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED, false);
            return;
        }
        instance->Disable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED, [instance](PC_Package&& package) mutable {
        const bool peerEnabled = package->GetValue<bool>();
        Debug::Log("NetworkMicrophoneModule: Peer module state changed: {}", peerEnabled);
        instance->m_peerModuleEnabled.store(peerEnabled);
        if (!peerEnabled) {
            instance->Disable(true);
        }
    });
}

void NetworkMicrophoneModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_DISABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED);
}

void NetworkMicrophoneModule::OnInitialize() {
    const VMicResult result = VMic_Initialize();
    if (result != VMIC_SUCCESS && result != VMIC_ERROR_DEVICE_ALREADY_INITIALIZED) {
        const std::unique_ptr<QEvent> event = std::make_unique<VirtualMicrophoneErrorEvent>(result);
        ConnectionManager::SendEvent(event);
    }
}

asio::awaitable<void> NetworkMicrophoneModule::OnEnable() {
    m_localKey = SRTP::Stream::GenerateKey();

    {
        const std::optional<PC_Package> response = co_await ConnectionManager::SendRequest(
            PC_PackageType::NETWORK_MICROPHONE_MODULE_REMOTE_KEY_REQUEST,
            m_localKey
        );

        if (!response.has_value()) {
            Debug::LogError("NetworkMicrophoneModule: Failed to exchange keys with peer");
            co_return;
        }

        response.value()->GetValue(m_remoteKey);
    }
    ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_ENABLE);

    try {
        co_await InitializeStream();
        co_await StartStream();
    } catch (const std::exception& e) {
        Debug::LogError("NetworkMicrophoneModule: Failed to enable module: {}", e.what());
    }

    co_return;
}

asio::awaitable<void> NetworkMicrophoneModule::OnDisable() {
    ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_DISABLE);

    // Bump generation first so receive & playout coroutines stop touching m_handle / m_audioStream
    m_streamGeneration.fetch_add(1, std::memory_order_acq_rel);

    std::shared_ptr<SRTP::Stream> streamToClose;
    VMicHandle handleToClose{};
    {
        std::lock_guard<std::mutex> lock(m_handleMutex);
        streamToClose = std::move(m_audioStream);
        handleToClose = m_handle;
        m_handle = nullptr;
    }

    if (streamToClose) {
        streamToClose->Close();
    }

    if (handleToClose) {
        VMic_StopStream(handleToClose);
        VMic_Close(handleToClose);
    }

    ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED, false);
    co_return;
}

asio::awaitable<void> NetworkMicrophoneModule::OnShutdown() {
    co_await OnDisable();
    VMic_Shutdown();
    co_return;
}

const char* NetworkMicrophoneModule::GetModuleName() const {
    return "NetworkMicrophoneModule";
}

ModuleType NetworkMicrophoneModule::GetModuleType() const {
    return ModuleType::NetworkMicrophone;
}
