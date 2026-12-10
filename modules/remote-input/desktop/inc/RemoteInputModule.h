#ifndef REMOTEINPUTMODULE_H
#define REMOTEINPUTMODULE_H

#include <BaseModule.h>
#include <Keyboard.h>
#include <MediaRemote.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

class RemoteInputModule : public BaseModule {
private:
    Keyboard m_keyboard{};
    MediaRemote m_remote{};

    std::atomic<uint64_t> m_enableGeneration{0};
    std::mutex m_mediaStateMutex;
    std::string m_lastTrackKey;
    uint64_t m_lastCoverHash{0};
    size_t m_lastCoverSize{0};
    bool m_lastPlaying{false};
    int m_lastVolume{-1};
    double m_lastDuration{-1.0};
    double m_lastPosition{-1.0};
    std::chrono::steady_clock::time_point m_lastSentAt{};
    bool m_hasSentMediaOnce{false};

    // Slider coalescing (50ms latest-wins)
    std::atomic<int> m_pendingVolume{-1};
    std::atomic<bool> m_volumeCoalesceScheduled{false};
    std::atomic<double> m_pendingSeekSeconds{-1.0};
    std::atomic<bool> m_seekCoalesceScheduled{false};

    void ResetMediaDiffState();

protected:
    void EnableResponseCallbacks() override;
    void DisableResponseCallbacks() override;

    void OnInitialize() override;
    asio::awaitable<void> OnEnable() override;
    asio::awaitable<void> OnDisable() override;
    asio::awaitable<void> OnShutdown() override;

    const char* GetModuleName() const override;
    ModuleType GetModuleType() const override;
};

#endif // REMOTEINPUTMODULE_H
