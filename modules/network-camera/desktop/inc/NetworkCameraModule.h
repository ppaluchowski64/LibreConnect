#ifndef NETWORK_CAMERA_MODULE_H
#define NETWORK_CAMERA_MODULE_H

#include <BaseModule.h>
#include <ConnectionManager.h>
#include <SRTP_Stream.h>
#include <CameraSpecification.h>
#include <CameraUtilities.h>
#include <VirtualCamera.h>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>
#include <deque>
#include <thread>
#include <condition_variable>

extern "C" {
    #include <libswscale/swscale.h>
    #include <libavcodec/avcodec.h>
    #include <libavformat/avformat.h>
    #include <libavutil/imgutils.h>
    #include <libavutil/hwcontext.h>
}

enum class StreamStartFailReason : uint8_t {
    None = 0,
    IncorrectConfig = 1,
    InternalError = 2
};

class NetworkCameraModule final : public BaseModule {
public:
    std::vector<CameraSpecification> GetCamerasSpecification() const;
    void RequestCamerasSpecificationRefresh();
    void SetCameraSettings(CameraSettings settings);
    void FlipCamera();
    bool IsCameraFlipped() const;

private:
    asio::awaitable<bool> PrepareReceiverAndCamera();
    void ProcessEncodedFrame(const std::vector<uint8_t>& frameBuffer);
    asio::awaitable<void> ReceiveFrames();
    void RequestKeyframeRateLimited();
    void UpdateAdaptiveBitrate(uint32_t lossEvents, uint32_t receivedFrames);
    void CleanupDecoderAndBuffers();

    std::shared_ptr<SRTP::Stream> m_videoStream;
    std::vector<uint8_t> m_localKey;
    std::vector<uint8_t> m_remoteKey;
    mutable std::mutex m_camerasSpecificationMutex;
    std::vector<CameraSpecification> m_camerasSpecification;
    std::atomic<bool> m_specFetchInFlight{false};
    std::atomic<uint64_t> m_lastSpecFetchMs{0};
    asio::awaitable<void> UpdateCamerasSpecificationList();

    VirtualCamera m_camera;
    mutable std::mutex m_cameraSettingsMutex;
    CameraSettings m_cameraSettings{};
    std::atomic_bool m_cameraFlipped{false};

    AVCodecContext* m_codecContext{nullptr};
    const AVCodec* m_codec{nullptr};
    AVBufferRef* m_hwDeviceCtx{nullptr};
    AVPixelFormat m_hwPixFmt{AV_PIX_FMT_NONE};
    CodecID m_activeCodecId{CodecID::H264};

    AVFrame* m_frame{nullptr};
    AVFrame* m_hwTransferFrame{nullptr};
    AVPacket* m_packet{nullptr};
    SwsContext* m_swsContext{nullptr};
    AVPixelFormat m_swsSrcFormat{AV_PIX_FMT_NONE};
    int m_swsWidth{0};
    int m_swsHeight{0};
    int m_swsDstWidth{0};
    int m_swsDstHeight{0};
    int m_swsSrcRange{-1};
    int m_swsColorspace{-1};
    bool m_seenVps{false};
    bool m_seenSps{false};
    bool m_seenPps{false};
    std::atomic<bool> m_waitForIdrAfterLoss{false};
    std::atomic<bool> m_decoderNeedsFlush{false};
    std::atomic<uint64_t> m_waitForIdrStartMs{0};
    std::atomic<uint32_t> m_waitForIdrDroppedFrames{0};
    std::atomic<int64_t> m_decodePacketPts{0};
    std::atomic<bool> m_acceptFrames{false};
    std::atomic<bool> m_receiveFramesRunning{false};
    std::atomic<uint64_t> m_lastPliRequestMs{0};

    // Adaptive bitrate tracking
    int32_t m_baseBitrateBps{2'000'000};
    int32_t m_currentBitrateBps{2'000'000};
    uint64_t m_abrWindowStartMs{0};
    uint32_t m_abrWindowLoss{0};
    uint32_t m_abrWindowFrames{0};

    // Single reusable output buffer owned by decode thread (zero pacer/double-copy overhead)
    std::vector<uint8_t> m_pushFrameBuffer;

    void DecodeFramesLoop();
    std::thread m_decodeThread;
    std::mutex m_encodedMutex;
    std::condition_variable m_encodedCv;
    std::deque<std::vector<uint8_t>> m_encodedQueue;
    std::vector<std::vector<uint8_t>> m_encodedFreeBuffers;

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

#endif //NETWORK_CAMERA_MODULE_H
