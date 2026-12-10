#include <RemoteInputModule.h>
#include <ConnectionManager.h>
#include <MediaTrackInfo.h>
#include <SystemVolumeController.h>
#include <RemoteInputEvents.h>

#include <asio/post.hpp>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#if __has_include(<QImage>)
#include <QBuffer>
#include <QByteArray>
#include <QImage>
#define LIBRECONNECT_HAS_QIMAGE 1
#endif

#ifdef MACOS_DEVICE
#include <ApplicationServices/ApplicationServices.h>
#endif

namespace {
constexpr size_t MAX_MEDIA_COVER_WIRE_BYTES = 60 * 1024; // Strictly < MAX_PACKAGE_SIZE (64KB)
constexpr int MAX_MEDIA_COVER_DIM = 256;
constexpr auto PERMISSION_STATE_POLL_INTERVAL = std::chrono::seconds(2);
constexpr auto SLIDER_COALESCE_DELAY = std::chrono::milliseconds(50);

bool IsInputDeliveryState(const ModuleState state) {
    return state == ModuleState::Enabled || state == ModuleState::Enabling;
}

uint64_t HashBytes64(const std::vector<uint8_t>& bytes) {
    uint64_t h = 14695981039346656037ULL;
    for (const uint8_t b : bytes) {
        h ^= b;
        h *= 1099511628211ULL;
    }
    return h;
}

std::vector<uint8_t> CompressCoverArtForWire(const std::vector<uint8_t>& rawCover) {
    if (rawCover.empty()) {
        return {};
    }

    const bool isAlreadySmallJpeg = rawCover.size() <= 24 * 1024 &&
                                    rawCover.size() >= 2 &&
                                    rawCover[0] == 0xFF && rawCover[1] == 0xD8;
    if (isAlreadySmallJpeg) {
        return rawCover;
    }

#ifdef LIBRECONNECT_HAS_QIMAGE
    QImage img;
    if (img.loadFromData(rawCover.data(), static_cast<int>(rawCover.size()))) {
        if (img.width() > MAX_MEDIA_COVER_DIM || img.height() > MAX_MEDIA_COVER_DIM) {
            img = img.scaled(MAX_MEDIA_COVER_DIM, MAX_MEDIA_COVER_DIM, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        }
        for (const int quality : {75, 55, 40}) {
            QByteArray encoded;
            QBuffer qbuf(&encoded);
            qbuf.open(QIODevice::WriteOnly);
            if (img.save(&qbuf, "JPG", quality) && static_cast<size_t>(encoded.size()) <= MAX_MEDIA_COVER_WIRE_BYTES) {
                return std::vector<uint8_t>(encoded.begin(), encoded.end());
            }
        }
    }
#endif

    if (rawCover.size() <= MAX_MEDIA_COVER_WIRE_BYTES) {
        return rawCover;
    }
    return {};
}

struct MediaInfoSnapshot {
    std::string title;
    std::string artist;
    std::string collection;
    std::string elapsed;
    bool playing = false;
    double positionSeconds = 0.0;
    double durationSeconds = 0.0;
    std::vector<uint8_t> coverBytes;
    uint64_t coverHash = 0;
    size_t rawCoverSize = 0;
    int volume = 0;
};

std::string FormatElapsedTime(const long long elapsedSeconds) {
    const long long safeSeconds = std::max(0LL, elapsedSeconds);
    const long long hours = safeSeconds / 3600;
    const long long minutes = (safeSeconds % 3600) / 60;
    const long long seconds = safeSeconds % 60;

    std::ostringstream stream;
    stream << std::setfill('0');
    if (hours > 0) {
        stream << hours << ':' << std::setw(2) << minutes << ':' << std::setw(2) << seconds;
        return stream.str();
    }

    stream << minutes << ':' << std::setw(2) << seconds;
    return stream.str();
}

MediaInfoSnapshot GetMediaInfoSnapshot() {
    MediaInfoSnapshot snapshot;
    snapshot.volume = SystemVolumeController::GetVolume();

    if (const auto track = MediaTrackInfo::GetCurrentTrack(); track.has_value()) {
        snapshot.title = track->title;
        snapshot.artist = track->artist;
        snapshot.collection = track->album;
        snapshot.playing = track->playing;
        snapshot.positionSeconds = std::max(0.0, track->position);
        snapshot.durationSeconds = std::max(0.0, track->duration);

        if (snapshot.positionSeconds > 0.0) {
            snapshot.elapsed = FormatElapsedTime(static_cast<long long>(snapshot.positionSeconds));
        }

        if (!track->cover.empty()) {
            snapshot.coverHash = HashBytes64(track->cover);
            snapshot.rawCoverSize = track->cover.size();
            snapshot.coverBytes = track->cover;
        }
    }

    return snapshot;
}

void SendMediaInfoSnapshot(const MediaInfoSnapshot& snapshot, std::vector<uint8_t> coverPayload) {
    ConnectionManager::Send(
        PC_PackageType::REMOTE_INPUT_MODULE_MEDIA_INFO_UPDATE,
        snapshot.title,
        snapshot.artist,
        snapshot.collection,
        snapshot.elapsed,
        snapshot.playing,
        snapshot.positionSeconds,
        snapshot.durationSeconds,
        std::move(coverPayload),
        snapshot.volume
    );
}

#ifdef MACOS_DEVICE
bool IsAccessibilityTrusted(const bool promptForPermission) {
    const void* keys[] = { kAXTrustedCheckOptionPrompt };
    const void* values[] = { promptForPermission ? kCFBooleanTrue : kCFBooleanFalse };
    CFDictionaryRef options = CFDictionaryCreate(
        kCFAllocatorDefault,
        keys,
        values,
        1,
        &kCFCopyStringDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks
    );

    const bool trusted = AXIsProcessTrustedWithOptions(options);
    if (options != nullptr) {
        CFRelease(options);
    }

    return trusted;
}

void ReportRemoteInputPermissionState(const bool granted, const bool requestStarted, const bool forceEmitState) {
    static std::optional<bool> s_lastReportedState = std::nullopt;

    const bool stateChanged = !s_lastReportedState.has_value() || s_lastReportedState.value() != granted;
    if (!stateChanged && !forceEmitState) {
        return;
    }

    if (!granted) {
        if (requestStarted) {
            ConnectionManager::Send(PC_PackageType::PERMISSION_REQUESTED, PermissionType::Accessibility);
        }
        ConnectionManager::Send(PC_PackageType::PERMISSION_REJECTED, PermissionType::Accessibility);
    } else {
        ConnectionManager::Send(PC_PackageType::PERMISSION_GRANTED, PermissionType::Accessibility);
    }

    s_lastReportedState = granted;
}

bool EnsureRemoteInputPermission(const bool promptForPermission, const bool forceEmitState = false) {
    const bool trusted = IsAccessibilityTrusted(promptForPermission);
    ReportRemoteInputPermissionState(trusted, promptForPermission && !trusted, forceEmitState);
    return trusted;
}
#else
bool EnsureRemoteInputPermission(const bool promptForPermission, const bool forceEmitState = false) {
    (void)promptForPermission;
    (void)forceEmitState;
    return true;
}
#endif
}

void RemoteInputModule::ResetMediaDiffState() {
    std::lock_guard<std::mutex> lock(m_mediaStateMutex);
    m_lastTrackKey.clear();
    m_lastCoverHash = 0;
    m_lastCoverSize = 0;
    m_lastPlaying = false;
    m_lastVolume = -1;
    m_lastDuration = -1.0;
    m_lastPosition = -1.0;
    m_lastSentAt = {};
    m_hasSentMediaOnce = false;
}

void RemoteInputModule::EnableResponseCallbacks() {
    const std::shared_ptr<RemoteInputModule> instance = std::static_pointer_cast<RemoteInputModule>(shared_from_this());

    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_ENABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("RemoteInputModule: Received enable request");
        if (instance->GetModuleState() == ModuleState::Enabled) {
            Debug::Log("RemoteInputModule: Already enabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED, true);
            return;
        }
        instance->Enable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_DISABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("RemoteSyncModule: Received disable request");
        if (instance->GetModuleState() == ModuleState::Disabled) {
            Debug::Log("RemoteSyncModule: Already disabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED, false);
            return;
        }
        instance->Disable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED, [instance](PC_Package&& package) mutable {
        const bool peerEnabled = package->GetValue<bool>();
        Debug::Log("RemoteInputModule: Peer module state changed: {}", peerEnabled);
        instance->m_peerModuleEnabled.store(peerEnabled);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SEND_INPUT, [instance](PC_Package&& package) mutable {
        if (!IsInputDeliveryState(instance->GetModuleState())) {
            return;
        }

        if (!EnsureRemoteInputPermission(false)) {
            return;
        }

        const Key key = package->GetValue<Key>();
        const InputEventType type = package->GetValue<InputEventType>();

        asio::post(instance->m_moduleStrand, [instance, key, type]() {
            switch (type) {
            case InputEventType::PRESS:
                instance->m_keyboard.PressKey(key);
                break;

            case InputEventType::RELEASE:
                instance->m_keyboard.ReleaseKey(key);
                break;

            case InputEventType::PRESS_AND_RELEASE:
                instance->m_keyboard.PressAndReleaseKey(key);
                break;
            }
        });
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SEND_MEDIA_INPUT, [instance](PC_Package&& package) mutable {
        if (!IsInputDeliveryState(instance->GetModuleState())) {
            return;
        }

        if (!EnsureRemoteInputPermission(false)) {
            return;
        }

        const MediaSignal key = package->GetValue<MediaSignal>();
        asio::post(instance->m_moduleStrand, [instance, key]() {
            instance->m_remote.ExecuteSignal(key);
        });
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_REQUEST_MEDIA_INFO, [instance](PC_Package&& package) mutable {
        (void)package;
        if (!IsInputDeliveryState(instance->GetModuleState())) {
            return;
        }

        asio::post(instance->m_moduleStrand, [instance]() {
            const MediaInfoSnapshot snapshot = GetMediaInfoSnapshot();
            const std::string trackKey = snapshot.title + "\x1f" + snapshot.artist + "\x1f" + snapshot.collection;
            const auto now = std::chrono::steady_clock::now();

            bool shouldSend = false;
            bool includeCover = false;
            {
                std::lock_guard<std::mutex> lock(instance->m_mediaStateMutex);
                const bool trackChanged = !instance->m_hasSentMediaOnce || trackKey != instance->m_lastTrackKey;
                const bool coverChanged = trackChanged ||
                                          snapshot.coverHash != instance->m_lastCoverHash ||
                                          snapshot.rawCoverSize != instance->m_lastCoverSize;
                const bool metaChanged = trackChanged ||
                                         snapshot.playing != instance->m_lastPlaying ||
                                         snapshot.volume != instance->m_lastVolume ||
                                         std::abs(snapshot.durationSeconds - instance->m_lastDuration) >= 1.0;

                // While playing, predict current position locally on phone; only resync on seek/drift >= 3.0s
                double expectedPos = instance->m_lastPosition;
                if (instance->m_hasSentMediaOnce && instance->m_lastPlaying) {
                    expectedPos += std::chrono::duration<double>(now - instance->m_lastSentAt).count();
                }
                const bool positionDrifted = instance->m_hasSentMediaOnce &&
                                             std::abs(snapshot.positionSeconds - expectedPos) >= 3.0;

                if (metaChanged || coverChanged || positionDrifted) {
                    shouldSend = true;
                    includeCover = coverChanged && !snapshot.coverBytes.empty();
                    instance->m_lastTrackKey = trackKey;
                    instance->m_lastCoverHash = snapshot.coverHash;
                    instance->m_lastCoverSize = snapshot.rawCoverSize;
                    instance->m_lastPlaying = snapshot.playing;
                    instance->m_lastVolume = snapshot.volume;
                    instance->m_lastDuration = snapshot.durationSeconds;
                    instance->m_lastPosition = snapshot.positionSeconds;
                    instance->m_lastSentAt = now;
                    instance->m_hasSentMediaOnce = true;
                }
            }

            if (!shouldSend) {
                return;
            }

            std::vector<uint8_t> coverPayload;
            if (includeCover) {
                coverPayload = CompressCoverArtForWire(snapshot.coverBytes);
            }
            SendMediaInfoSnapshot(snapshot, std::move(coverPayload));
        });
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_MEDIA_POSITION, [instance](PC_Package&& package) mutable {
        if (!IsInputDeliveryState(instance->GetModuleState())) {
            return;
        }

        if (!EnsureRemoteInputPermission(false)) {
            return;
        }

        const double seconds = std::max(0.0, package->GetValue<double>());
        instance->m_pendingSeekSeconds.store(seconds, std::memory_order_release);
        if (!instance->m_seekCoalesceScheduled.exchange(true, std::memory_order_acq_rel)) {
            asio::co_spawn(instance->m_moduleStrand, [instance]() -> asio::awaitable<void> {
                asio::steady_timer timer(instance->m_moduleStrand);
                timer.expires_after(SLIDER_COALESCE_DELAY);
                asio::error_code ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                instance->m_seekCoalesceScheduled.store(false, std::memory_order_release);
                const double latest = instance->m_pendingSeekSeconds.exchange(-1.0, std::memory_order_acq_rel);
                if (latest >= 0.0) {
                    MediaTrackInfo::SetPosition(latest);
                }
            }, asio::detached);
        }
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_VOLUME, [instance](PC_Package&& package) mutable {
        if (!IsInputDeliveryState(instance->GetModuleState())) {
            return;
        }

        if (!EnsureRemoteInputPermission(false)) {
            return;
        }

        const int volume = std::clamp(package->GetValue<int>(), 0, 100);
        instance->m_pendingVolume.store(volume, std::memory_order_release);
        if (!instance->m_volumeCoalesceScheduled.exchange(true, std::memory_order_acq_rel)) {
            asio::co_spawn(instance->m_moduleStrand, [instance]() -> asio::awaitable<void> {
                asio::steady_timer timer(instance->m_moduleStrand);
                timer.expires_after(SLIDER_COALESCE_DELAY);
                asio::error_code ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                instance->m_volumeCoalesceScheduled.store(false, std::memory_order_release);
                const int latest = instance->m_pendingVolume.exchange(-1, std::memory_order_acq_rel);
                if (latest >= 0) {
                    SystemVolumeController::SetVolume(latest);
                }
            }, asio::detached);
        }
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_MEDIA_INFO_UPDATE, [instance](PC_Package&& package) mutable {
        (void)instance;
        const std::string title = package->GetValue<std::string>();
        const std::string artist = package->GetValue<std::string>();
        const std::string collection = package->GetValue<std::string>();
        const std::string elapsed = package->GetValue<std::string>();
        const bool playing = package->GetValue<bool>();
        double positionSeconds = 0.0;
        double durationSeconds = 0.0;
        std::vector<uint8_t> coverBytes;
        int volume = 0;

        try {
            positionSeconds = package->GetValue<double>();
            durationSeconds = package->GetValue<double>();
            coverBytes = package->GetValue<std::vector<uint8_t>>();
            volume = package->GetValue<int>();
        } catch (...) {}

        const std::unique_ptr<QEvent> event = std::make_unique<RemoteMediaInfoEvent>(
            title,
            artist,
            collection,
            elapsed,
            playing,
            positionSeconds,
            durationSeconds,
            std::move(coverBytes),
            volume
        );
        ConnectionManager::SendEvent(event);
    });
}

void RemoteInputModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_DISABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SEND_INPUT);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SEND_MEDIA_INPUT);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_REQUEST_MEDIA_INFO);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_MEDIA_POSITION);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_VOLUME);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_MEDIA_INFO_UPDATE);
}

void RemoteInputModule::OnInitialize() {}

asio::awaitable<void> RemoteInputModule::OnEnable() {
    const uint64_t generation = m_enableGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    ResetMediaDiffState();

    const bool trusted = EnsureRemoteInputPermission(true, true);
    if (!trusted) {
        Debug::LogWarning("RemoteInputModule: Accessibility permission not granted; remote input delivery is blocked.");
    }

    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_ENABLE);
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED, true);

#ifdef MACOS_DEVICE
    // Only poll Accessibility status at 0.5 Hz until granted, then stop completely (zero idle wakeups!)
    if (!trusted) {
        auto instance = std::static_pointer_cast<RemoteInputModule>(shared_from_this());
        asio::co_spawn(m_context, [instance, generation]() -> asio::awaitable<void> {
            asio::steady_timer timer(instance->m_context.get_executor());
            while (instance->m_enableGeneration.load(std::memory_order_acquire) == generation &&
                   !instance->ShouldAbortEnable()) {
                timer.expires_after(PERMISSION_STATE_POLL_INTERVAL);
                asio::error_code ec;
                co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                if (ec || instance->m_enableGeneration.load(std::memory_order_acquire) != generation) {
                    co_return;
                }
                if (EnsureRemoteInputPermission(false)) {
                    co_return;
                }
            }
        }, asio::detached);
    }
#else
    (void)generation;
#endif

    co_return;
}

asio::awaitable<void> RemoteInputModule::OnDisable() {
    m_enableGeneration.fetch_add(1, std::memory_order_acq_rel);
    ResetMediaDiffState();
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_DISABLE);
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED, false);
    co_return;
}

asio::awaitable<void> RemoteInputModule::OnShutdown() {
    m_enableGeneration.fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

const char* RemoteInputModule::GetModuleName() const {
    return "RemoteInputModule";
}

ModuleType RemoteInputModule::GetModuleType() const {
    return ModuleType::RemoteInput;
}
