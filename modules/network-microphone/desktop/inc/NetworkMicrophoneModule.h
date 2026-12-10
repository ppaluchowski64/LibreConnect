#ifndef NETWORK_MICROPHONE_MODULE_H
#define NETWORK_MICROPHONE_MODULE_H

#include <BaseModule.h>
#include <VMicTypes.h>
#include <SRTP_Stream.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class NetworkMicrophoneModule : public BaseModule {
public:
    void CreateAudioDevice(const std::string& name);
    void SelectDevice(const std::string& id);
    void GetAudioDeviceList();

private:
    static constexpr int AUDIO_SAMPLE_RATE = 48000;
    static constexpr int FRAME_SAMPLES = 960; // 20ms at 48kHz

    asio::awaitable<void> InitializeStream();
    asio::awaitable<void> StartStream();

    std::mutex m_mutex;
    std::mutex m_handleMutex;

    std::string m_deviceID;
    std::vector<uint8_t> m_localKey;
    std::vector<uint8_t> m_remoteKey;

    std::shared_ptr<SRTP::Stream> m_audioStream;
    VMicHandle m_handle{};
    std::atomic<uint64_t> m_streamGeneration{0};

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

#endif //NETWORK_MICROPHONE_MODULE_H
