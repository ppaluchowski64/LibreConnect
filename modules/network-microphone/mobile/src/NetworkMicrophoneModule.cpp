#include <NetworkMicrophoneModule.h>
#include <DebugLog.h>
#include <ConnectionManager.h>
#include <PermissionManager.h>

#include <opus/opus.h>
#include <cstring>

#ifdef Q_OS_ANDROID
#include <QJniObject>
#include <QJniEnvironment>
#include <AndroidContextProvider.h>
#endif

namespace {
    void SetMicrophoneCaptureEnabled(const bool enabled) {
#ifdef Q_OS_ANDROID
        // Use AndroidContextProvider::FindClass to resolve the MicrophoneReceiver class,
        // because QJniObject::getStaticObjectField uses JNIEnv::FindClass which fails
        // from native C++ threads (uses system classloader instead of app classloader).
        AndroidContextProvider::WithJniEnv([enabled](JNIEnv* env) {
            jclass receiverClass = AndroidContextProvider::FindClass(env, "com/LibreConnect/mobile/MicrophoneReceiver");
            if (!receiverClass) {
                Debug::LogError("NetworkMicrophoneModule: Failed to find MicrophoneReceiver class");
                return;
            }

            jfieldID instanceField = env->GetStaticFieldID(receiverClass, "INSTANCE", "Lcom/LibreConnect/mobile/MicrophoneReceiver;");
            if (!instanceField) {
                env->ExceptionClear();
                Debug::LogError("NetworkMicrophoneModule: Failed to find INSTANCE field on MicrophoneReceiver");
                env->DeleteLocalRef(receiverClass);
                return;
            }

            jobject instance = env->GetStaticObjectField(receiverClass, instanceField);
            if (!instance) {
                Debug::LogError("NetworkMicrophoneModule: MicrophoneReceiver INSTANCE is null");
                env->DeleteLocalRef(receiverClass);
                return;
            }

            if (enabled) {
                jmethodID startMethod = env->GetMethodID(receiverClass, "start", "()Z");
                if (startMethod) {
                    env->CallBooleanMethod(instance, startMethod);
                } else {
                    env->ExceptionClear();
                    Debug::LogError("NetworkMicrophoneModule: Failed to find start() method");
                }
            } else {
                jmethodID stopMethod = env->GetMethodID(receiverClass, "stop", "()V");
                if (stopMethod) {
                    env->CallVoidMethod(instance, stopMethod);
                } else {
                    env->ExceptionClear();
                    Debug::LogError("NetworkMicrophoneModule: Failed to find stop() method");
                }
            }

            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
            }

            env->DeleteLocalRef(instance);
            env->DeleteLocalRef(receiverClass);
        });
#endif
    }
}

NetworkMicrophoneModule::~NetworkMicrophoneModule() {
    std::lock_guard<std::mutex> lock(m_streamMutex);
    DestroyOpusEncoderLocked();
}

void NetworkMicrophoneModule::InitOpusEncoderLocked() {
    if (m_opusEncoder) {
        return;
    }

    int err = OPUS_OK;
    m_opusEncoder = opus_encoder_create(AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, OPUS_APPLICATION_VOIP, &err);
    if (err != OPUS_OK || !m_opusEncoder) {
        Debug::LogError("NetworkMicrophoneModule: Failed to create Opus encoder: {}", opus_strerror(err));
        m_opusEncoder = nullptr;
        return;
    }

    opus_encoder_ctl(m_opusEncoder, OPUS_SET_BITRATE(OPUS_BITRATE_BPS));
    opus_encoder_ctl(m_opusEncoder, OPUS_SET_COMPLEXITY(OPUS_COMPLEXITY));
    opus_encoder_ctl(m_opusEncoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(m_opusEncoder, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(m_opusEncoder, OPUS_SET_PACKET_LOSS_PERC(5));
    opus_encoder_ctl(m_opusEncoder, OPUS_SET_DTX(1));
}

void NetworkMicrophoneModule::DestroyOpusEncoderLocked() {
    if (m_opusEncoder) {
        opus_encoder_destroy(m_opusEncoder);
        m_opusEncoder = nullptr;
    }
}

void NetworkMicrophoneModule::ProcessAndSendAudio(const std::vector<uint8_t>& pcm) {
    ProcessAndSendAudio(pcm.data(), pcm.size());
}

void NetworkMicrophoneModule::ProcessAndSendAudio(const uint8_t* pcmData, const size_t pcmBytes) {
    if (!pcmData || pcmBytes == 0 || GetModuleState() != ModuleState::Enabled) {
        return;
    }

    std::lock_guard<std::mutex> lock(m_streamMutex);
    if (!m_audioStream) {
        return;
    }

    if (!m_opusEncoder) {
        InitOpusEncoderLocked();
    }

    if (!m_opusEncoder) {
        // Fallback if Opus failed to initialize
        m_audioStream->SendRaw(pcmData, pcmBytes);
        return;
    }

    const int16_t* monoInput = nullptr;
    if (pcmBytes == MONO_FRAME_BYTES) {
        if ((reinterpret_cast<uintptr_t>(pcmData) % alignof(int16_t)) == 0) {
            monoInput = reinterpret_cast<const int16_t*>(pcmData);
        } else {
            std::memcpy(m_monoScratch.data(), pcmData, MONO_FRAME_BYTES);
            monoInput = m_monoScratch.data();
        }
    } else if (pcmBytes == STEREO_FRAME_BYTES) {
        // Downmix stereo 16-bit PCM to mono
        const auto* stereo = reinterpret_cast<const int16_t*>(pcmData);
        for (int i = 0; i < FRAME_SAMPLES; ++i) {
            const int32_t mixed = (static_cast<int32_t>(stereo[2 * i]) + static_cast<int32_t>(stereo[2 * i + 1])) / 2;
            m_monoScratch[static_cast<size_t>(i)] = static_cast<int16_t>(mixed);
        }
        monoInput = m_monoScratch.data();
    } else {
        // Unexpected frame size: send raw fallback
        m_audioStream->SendRaw(pcmData, pcmBytes);
        return;
    }

    const opus_int32 encodedBytes = opus_encode(
        m_opusEncoder,
        monoInput,
        FRAME_SAMPLES,
        m_opusPacketBuffer.data(),
        static_cast<opus_int32>(m_opusPacketBuffer.size())
    );

    if (encodedBytes > 0) {
        // Opus DTX returns 1-byte TOC packet during silence; still lightweight and keeps RTP clock aligned
        m_audioStream->SendRaw(m_opusPacketBuffer.data(), static_cast<size_t>(encodedBytes));
    } else if (encodedBytes < 0) {
        Debug::LogError("NetworkMicrophoneModule: opus_encode failed: {}", opus_strerror(encodedBytes));
    }
}

asio::awaitable<void> NetworkMicrophoneModule::InitializeStream(uint16_t port) {
    auto stream = std::make_shared<SRTP::Stream>(
        m_context,
        m_localKey,
        m_remoteKey,
        AUDIO_SAMPLE_RATE
    );

    const IPAddress peerAddress = ConnectionManager::GetPeerAddress();
    stream->Bind({peerAddress, port});

    {
        std::lock_guard<std::mutex> lock(m_streamMutex);
        if (m_audioStream) {
            m_audioStream->Close();
        }
        m_audioStream = std::move(stream);
        InitOpusEncoderLocked();
    }

    Debug::Log("NetworkMicrophoneModule: Opus SRTP stream initialized to {}:{} ({} bps, FEC+DTX)",
               peerAddress.to_string(), port, OPUS_BITRATE_BPS);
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
    });

    ConnectionManager::AddResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_START_STREAM, [instance](PC_Package&& package) mutable {
        const uint16_t port = package->GetValue<uint16_t>();
        asio::co_spawn(instance->m_context, instance->InitializeStream(port), asio::detached);
    });

    ConnectionManager::AddResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_REMOTE_KEY_REQUEST, [instance](PC_Package&& package) mutable {
        const size_t requestID = package->GetValue<size_t>();
        instance->m_remoteKey = package->GetValue<std::vector<uint8_t>>();
        instance->m_localKey = SRTP::Stream::GenerateKey();
        ConnectionManager::SendRequestResponse(requestID, PC_PackageType::NETWORK_MICROPHONE_MODULE_REMOTE_KEY_REQUEST, instance->m_localKey);
    });
}

void NetworkMicrophoneModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_DISABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_START_STREAM);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_MICROPHONE_MODULE_REMOTE_KEY_REQUEST);
}

void NetworkMicrophoneModule::OnInitialize() {}

asio::awaitable<void> NetworkMicrophoneModule::OnEnable() {
    Debug::Log("NetworkMicrophoneModule: OnEnable() called");
    ConnectionManager::Send(PC_PackageType::PERMISSION_REQUESTED, PermissionType::Microphone);
    if (!co_await PermissionManager::RequestMicrophoneAccessPermission()) {
        Debug::Log("NetworkMicrophoneModule: Permission denied");
        ConnectionManager::Send(PC_PackageType::PERMISSION_REJECTED, PermissionType::Microphone);
        Disable();
        co_return;
    }
    Debug::Log("NetworkMicrophoneModule: Permission granted, enabling capture");
    ConnectionManager::Send(PC_PackageType::PERMISSION_GRANTED, PermissionType::Microphone);

    SetMicrophoneCaptureEnabled(true);
    ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED, true);
    co_return;
}

asio::awaitable<void> NetworkMicrophoneModule::OnDisable() {
    Debug::Log("NetworkMicrophoneModule: OnDisable() called");
    SetMicrophoneCaptureEnabled(false);

    {
        std::lock_guard<std::mutex> lock(m_streamMutex);
        if (m_audioStream) {
            m_audioStream->Close();
            m_audioStream.reset();
        }
        DestroyOpusEncoderLocked();
    }

    ConnectionManager::Send(PC_PackageType::NETWORK_MICROPHONE_MODULE_STATE_CHANGED, false);
    co_return;
}

asio::awaitable<void> NetworkMicrophoneModule::OnShutdown() {
    co_await OnDisable();
    co_return;
}

const char* NetworkMicrophoneModule::GetModuleName() const {
    return "NetworkMicrophoneModule";
}

ModuleType NetworkMicrophoneModule::GetModuleType() const {
    return ModuleType::NetworkMicrophone;
}
