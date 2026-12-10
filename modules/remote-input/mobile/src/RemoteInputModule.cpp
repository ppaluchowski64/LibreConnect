#include <RemoteInputModule.h>
#include <ConnectionManager.h>
#include <RemoteInputEvents.h>
#include <MediaTrackInfo.h>
#include <SystemVolumeController.h>
#include <asio/post.hpp>

#ifdef ANDROID_DEVICE
#include <MediaNotificationManager.h>
#endif

#include <memory>
#include <vector>
#include <atomic>
#include <chrono>
#include <algorithm>

constexpr std::chrono::milliseconds MEDIA_INFO_POLL_PLAYING{3500};
constexpr std::chrono::milliseconds MEDIA_INFO_POLL_IDLE{10000};

namespace {
    std::atomic<bool> g_mirroringEnabled{false};
}

void RemoteInputModule::SendInput(const Key key, const InputEventType type) {
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_SEND_INPUT, key, type);
}

void RemoteInputModule::SendMediaInput(const MediaSignal signal) {
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_SEND_MEDIA_INPUT, signal);
}

void RemoteInputModule::RequestMediaInfo() {
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_REQUEST_MEDIA_INFO);
}

void RemoteInputModule::SetMediaPosition(const double seconds) {
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_SET_MEDIA_POSITION, seconds);
}

void RemoteInputModule::SetVolume(const int volume) {
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_SET_VOLUME, volume);
}

void RemoteInputModule::SendMediaInfoUpdate(
    const std::string& title,
    const std::string& artist,
    const std::string& collection,
    const std::string& elapsed,
    const bool playing,
    const double positionSeconds,
    const double durationSeconds,
    const std::vector<uint8_t>& coverBytes,
    const int volume
) {
    ConnectionManager::Send(
        PC_PackageType::REMOTE_INPUT_MODULE_MEDIA_INFO_UPDATE,
        title,
        artist,
        collection,
        elapsed,
        playing,
        positionSeconds,
        durationSeconds,
        coverBytes,
        volume
    );
}

void RemoteInputModule::SetMirroringEnabled(bool enabled) {
    g_mirroringEnabled.store(enabled);
}

bool RemoteInputModule::IsMirroringEnabled() {
    return g_mirroringEnabled.load();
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
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_MEDIA_INFO_UPDATE, [instance](PC_Package&& package) mutable {
        const std::string title = package->GetValue<std::string>();
        const std::string artist = package->GetValue<std::string>();
        const std::string collection = package->GetValue<std::string>();
        const std::string elapsed = package->GetValue<std::string>();
        const bool playing = package->GetValue<bool>();
        double positionSeconds = 0.0;
        double durationSeconds = 0.0;
        std::vector<uint8_t> coverBytes;
        int volume = 0;

        // Keep compatibility with peers that still send the old 5-field payload.
        try {
            positionSeconds = package->GetValue<double>();
            durationSeconds = package->GetValue<double>();
            coverBytes = package->GetValue<std::vector<uint8_t>>();
            volume = package->GetValue<int>();
        } catch (...) {}

        instance->m_remoteMediaPlaying.store(playing, std::memory_order_relaxed);

        // Reuse cached cover bytes when desktop omits unchanged cover art for the same track
        const std::string trackKey = title + "\x1f" + artist + "\x1f" + collection;
        {
            std::lock_guard<std::mutex> lock(instance->m_cachedCoverMutex);
            if (title.empty() && artist.empty()) {
                instance->m_cachedTrackKey.clear();
                instance->m_cachedCoverBytes.clear();
            } else if (!coverBytes.empty()) {
                instance->m_cachedTrackKey = trackKey;
                instance->m_cachedCoverBytes = coverBytes;
            } else if (trackKey == instance->m_cachedTrackKey && !instance->m_cachedCoverBytes.empty()) {
                coverBytes = instance->m_cachedCoverBytes;
            } else if (trackKey != instance->m_cachedTrackKey) {
                instance->m_cachedTrackKey = trackKey;
                instance->m_cachedCoverBytes.clear();
            }
        }

#ifdef ANDROID_DEVICE
        if (title.empty() && artist.empty()) {
            MediaNotificationManager::Hide();
        } else {
            TrackMetadata meta;
            meta.title = title;
            meta.artist = artist;
            meta.album = collection;
            meta.duration = durationSeconds;
            meta.cover = coverBytes;

            MediaNotificationManager::Show();
            MediaNotificationManager::UpdateMetadata(meta);
            MediaNotificationManager::UpdatePlaybackState(playing, positionSeconds);
        }
#endif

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
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SEND_MEDIA_INPUT, [instance](PC_Package&& package) mutable {
        const MediaSignal key = package->GetValue<MediaSignal>();
        Debug::Log("Mobile RemoteInputModule: Received REMOTE_INPUT_MODULE_SEND_MEDIA_INPUT package: key={}", static_cast<int>(key));
        if (key == MediaSignal::VolumeDown) {
            SystemVolumeController::SetVolume(SystemVolumeController::GetVolume() - 5);
            return;
        }

        if (key == MediaSignal::VolumeUp) {
            SystemVolumeController::SetVolume(SystemVolumeController::GetVolume() + 5);
            return;
        }

        if (key == MediaSignal::VolumeMute) {
            SystemVolumeController::SetVolume(0);
            return;
        }

        instance->m_remote.ExecuteSignal(key);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_MEDIA_POSITION, [instance](PC_Package&& package) mutable {
        (void)instance;
        const double seconds = std::max(0.0, package->GetValue<double>());
        Debug::Log("Mobile RemoteInputModule: Received REMOTE_INPUT_MODULE_SET_MEDIA_POSITION package: position={:.2f}s", seconds);
        MediaTrackInfo::SetPosition(seconds);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_VOLUME, [instance](PC_Package&& package) mutable {
        (void)instance;
        const int volume = std::clamp(package->GetValue<int>(), 0, 100);
        Debug::Log("Mobile RemoteInputModule: Received REMOTE_INPUT_MODULE_SET_VOLUME package: volume={}", volume);
        SystemVolumeController::SetVolume(volume);
    });
}

void RemoteInputModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_DISABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_MEDIA_INFO_UPDATE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SEND_MEDIA_INPUT);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_MEDIA_POSITION);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::REMOTE_INPUT_MODULE_SET_VOLUME);
}

void RemoteInputModule::OnInitialize() {}

asio::awaitable<void> RemoteInputModule::OnEnable() {
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_ENABLE);
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED, true);

#ifdef ANDROID_DEVICE
    MediaNotificationManager::SetActionCallback([](MediaSignal signal) {
        RemoteInputModule::SendMediaInput(signal);
    });

    MediaNotificationManager::SetSeekCallback([](double posSeconds) {
        RemoteInputModule::SetMediaPosition(posSeconds);
    });
#endif

    const std::shared_ptr<RemoteInputModule> instance = std::static_pointer_cast<RemoteInputModule>(shared_from_this());
    MediaTrackInfo::SetTrackCallback([instance](const TrackMetadata& metadata) {
        const bool mirroring = IsMirroringEnabled();
        Debug::Log("Mobile RemoteInputModule: MediaTrackInfo track update callback triggered. title='{}', playing={}, mirroringEnabled={}",
                   metadata.title, metadata.playing, mirroring);
        if (!mirroring) {
            return;
        }
        asio::post(instance->m_context.get_executor(), [instance, metadata]() {
            Debug::Log("Mobile RemoteInputModule: Posting SendMediaInfoUpdate package to desktop");
            SendMediaInfoUpdate(
                metadata.title,
                metadata.artist,
                metadata.album,
                "", // elapsed
                metadata.playing,
                metadata.position,
                metadata.duration,
                metadata.cover,
                SystemVolumeController::GetVolume()
            );
        });
    });

    const uint64_t pollGen = m_pollGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    asio::co_spawn(m_context, [instance, pollGen]() -> asio::awaitable<void> {
        asio::steady_timer timer(instance->m_context.get_executor());
        // Fetch initial media snapshot immediately, then sleep adaptively (3.5s playing / 10s idle)
        while (instance->m_pollGeneration.load(std::memory_order_acquire) == pollGen &&
               !instance->ShouldAbortEnable()) {
            if (ConnectionManager::GetConnectionState() == ConnectionState::CONNECTED) {
                RequestMediaInfo();
            }
            const auto waitInterval = instance->m_remoteMediaPlaying.load(std::memory_order_relaxed)
                ? MEDIA_INFO_POLL_PLAYING
                : MEDIA_INFO_POLL_IDLE;
            timer.expires_after(waitInterval);
            asio::error_code ec;
            co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                co_return;
            }
        }
    }, asio::detached);

    co_return;
}

asio::awaitable<void> RemoteInputModule::OnDisable() {
    m_pollGeneration.fetch_add(1, std::memory_order_acq_rel);
    m_remoteMediaPlaying.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_cachedCoverMutex);
        m_cachedTrackKey.clear();
        m_cachedCoverBytes.clear();
        m_cachedCoverBytes.shrink_to_fit();
    }
#ifdef ANDROID_DEVICE
    MediaNotificationManager::Hide();
    MediaNotificationManager::SetActionCallback(nullptr);
    MediaNotificationManager::SetSeekCallback(nullptr);
#endif

    MediaTrackInfo::SetTrackCallback(nullptr);
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_DISABLE);
    ConnectionManager::Send(PC_PackageType::REMOTE_INPUT_MODULE_STATE_CHANGED, false);
    co_return;
}

asio::awaitable<void> RemoteInputModule::OnShutdown() {
    m_pollGeneration.fetch_add(1, std::memory_order_acq_rel);
    co_return;
}

const char* RemoteInputModule::GetModuleName() const {
    return "RemoteInputModule";
}

ModuleType RemoteInputModule::GetModuleType() const {
    return ModuleType::RemoteInput;
}
