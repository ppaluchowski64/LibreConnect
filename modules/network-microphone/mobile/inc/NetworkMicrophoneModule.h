#ifndef NETWORK_MICROPHONE_MODULE_H
#define NETWORK_MICROPHONE_MODULE_H

#include <BaseModule.h>
#include <SRTP_Stream.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

struct OpusEncoder;

class NetworkMicrophoneModule : public BaseModule {
public:
    ~NetworkMicrophoneModule() override;

    void ProcessAndSendAudio(const uint8_t* pcmData, size_t pcmBytes);
    void ProcessAndSendAudio(const std::vector<uint8_t>& pcm);

private:
    static constexpr int AUDIO_SAMPLE_RATE = 48000;
    static constexpr int AUDIO_CHANNELS = 1;
    static constexpr int FRAME_SAMPLES = 960; // 20ms at 48kHz
    static constexpr size_t MONO_FRAME_BYTES = static_cast<size_t>(FRAME_SAMPLES) * sizeof(int16_t);
    static constexpr size_t STEREO_FRAME_BYTES = MONO_FRAME_BYTES * 2;
    static constexpr int OPUS_BITRATE_BPS = 32000;
    static constexpr int OPUS_COMPLEXITY = 5;

    asio::awaitable<void> InitializeStream(uint16_t port);
    void InitOpusEncoderLocked();
    void DestroyOpusEncoderLocked();

    std::vector<uint8_t> m_localKey;
    std::vector<uint8_t> m_remoteKey;

    std::mutex m_streamMutex;
    std::shared_ptr<SRTP::Stream> m_audioStream;
    OpusEncoder* m_opusEncoder{nullptr};
    std::array<int16_t, FRAME_SAMPLES> m_monoScratch{};
    std::array<uint8_t, 512> m_opusPacketBuffer{};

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
