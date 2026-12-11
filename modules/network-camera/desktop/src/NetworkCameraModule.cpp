#include <NetworkCameraModule.h>
#include <CameraUtilities.h>
#include <magic_enum/magic_enum.hpp>
#include <asio.hpp>
#include <asio/co_spawn.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

extern "C" {
    #include <libavutil/pixdesc.h>
}

namespace {
    constexpr uint64_t kMaxWaitForIdrAfterLossMs = 1500;
    constexpr uint64_t kMinPliIntervalMs = 250;
    constexpr uint64_t kAbrWindowMs = 2000;
    constexpr int64_t kFullHdPixels = 1920 * 1080;
    constexpr size_t kMaxEncodedQueueDepth = 3;

    uint64_t GetMonotonicTimeMs() {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()
            ).count()
        );
    }

    int32_t ComputeBaseBitrate(const int width, const int height, const int fps) {
        const int64_t pixels = static_cast<int64_t>(std::max(1, width)) * static_cast<int64_t>(std::max(1, height));
        const int64_t safeFps = std::max(1, fps);
        double targetBpp = 0.09;
        if (pixels > kFullHdPixels) {
            targetBpp = 0.04;
        } else if (pixels > 921600) {
            targetBpp = (safeFps > 35) ? 0.055 : 0.065;
        } else if (pixels > 307200) {
            targetBpp = 0.075;
        }
        const int64_t maxBitrate = (pixels > kFullHdPixels) ? 10'000'000 : 8'000'000;
        const int64_t bitrate = std::llround(static_cast<double>(pixels * safeFps) * targetBpp);
        return static_cast<int32_t>(std::clamp<int64_t>(bitrate, 600'000, maxBitrate));
    }

    AVPixelFormat NormalizeDeprecatedYuvjFormat(const AVPixelFormat format) {
        switch (format) {
            case AV_PIX_FMT_YUVJ420P: return AV_PIX_FMT_YUV420P;
            case AV_PIX_FMT_YUVJ422P: return AV_PIX_FMT_YUV422P;
            case AV_PIX_FMT_YUVJ444P: return AV_PIX_FMT_YUV444P;
            case AV_PIX_FMT_YUVJ440P: return AV_PIX_FMT_YUV440P;
            case AV_PIX_FMT_YUVJ411P: return AV_PIX_FMT_YUV411P;
            default: return format;
        }
    }

    bool IsFullRangeFrame(const AVFrame* frame) {
        if (!frame) return false;
        if (frame->color_range == AVCOL_RANGE_JPEG) return true;
        const AVPixelFormat srcFmt = static_cast<AVPixelFormat>(frame->format);
        return srcFmt == AV_PIX_FMT_YUVJ420P || srcFmt == AV_PIX_FMT_YUVJ422P ||
               srcFmt == AV_PIX_FMT_YUVJ444P || srcFmt == AV_PIX_FMT_YUVJ440P ||
               srcFmt == AV_PIX_FMT_YUVJ411P;
    }

    int ResolveSwsColorspace(const AVFrame* frame) {
        if (!frame) return SWS_CS_DEFAULT;
        switch (frame->colorspace) {
            case AVCOL_SPC_BT709: return SWS_CS_ITU709;
            case AVCOL_SPC_BT470BG:
            case AVCOL_SPC_SMPTE170M: return SWS_CS_SMPTE170M;
            case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
            default:
                return (frame->width >= 1280 || frame->height > 576) ? SWS_CS_ITU709 : SWS_CS_SMPTE170M;
        }
    }

    void RotateNv12Buffer180(uint8_t* buffer, const int width, const int height) {
        if (!buffer || width <= 0 || height <= 0) return;

        const size_t yPlaneSize = static_cast<size_t>(width) * static_cast<size_t>(height);
        std::reverse(buffer, buffer + yPlaneSize);

        uint8_t* uvPlane = buffer + yPlaneSize;
        const size_t uvPairCount = (static_cast<size_t>(width) * static_cast<size_t>(height / 2)) / 2;
        if (uvPairCount < 2) return;

        uint16_t* uvPairs = reinterpret_cast<uint16_t*>(uvPlane);
        std::reverse(uvPairs, uvPairs + uvPairCount);
    }

    size_t FindStart(const uint8_t* data, const size_t size, const size_t from) {
        for (size_t j = from; j + 3 < size; ++j) {
            if (data[j] == 0x00 && data[j + 1] == 0x00 &&
                (data[j + 2] == 0x01 || (data[j + 2] == 0x00 && data[j + 3] == 0x01))) {
                return j;
            }
        }
        return size;
    }

    struct NalSummary {
        bool hasIdr{false};
        bool hasVps{false};
        bool hasSps{false};
        bool hasPps{false};
    };

    NalSummary AnalyzeNalUnits(const std::vector<uint8_t>& frame, const CodecID codecId) {
        NalSummary summary;
        const size_t size = frame.size();
        if (size < 5) return summary;

        size_t pos = 0;
        while (pos < size) {
            const size_t start = FindStart(frame.data(), size, pos);
            if (start >= size) break;

            const size_t scSize = (frame[start + 2] == 0x01) ? 3 : 4;
            const size_t nalStart = start + scSize;
            if (nalStart >= size) break;

            if (codecId == CodecID::H265) {
                if (nalStart + 1 >= size) break;
                const uint8_t nalType = static_cast<uint8_t>((frame[nalStart] >> 1) & 0x3F);
                summary.hasIdr = summary.hasIdr || nalType == 19 || nalType == 20 || nalType == 21;
                summary.hasVps = summary.hasVps || nalType == 32;
                summary.hasSps = summary.hasSps || nalType == 33;
                summary.hasPps = summary.hasPps || nalType == 34;
                if (summary.hasIdr && summary.hasVps && summary.hasSps && summary.hasPps) break;
            } else {
                const uint8_t nalType = static_cast<uint8_t>(frame[nalStart] & 0x1F);
                summary.hasIdr = summary.hasIdr || nalType == 5;
                summary.hasSps = summary.hasSps || nalType == 7;
                summary.hasPps = summary.hasPps || nalType == 8;
                if (summary.hasIdr && summary.hasSps && summary.hasPps) break;
            }

            pos = nalStart;
        }

        return summary;
    }

    SRTP::VideoCodec ToSrtpVideoCodec(const CodecID codecId) {
        return codecId == CodecID::H265 ? SRTP::VideoCodec::H265 : SRTP::VideoCodec::H264;
    }

    ModuleFailReason ToModuleFailReason(const StreamStartFailReason reason) {
        switch (reason) {
            case StreamStartFailReason::IncorrectConfig: return ModuleFailReason::IncorrectConfig;
            case StreamStartFailReason::InternalError:   return ModuleFailReason::InternalError;
            case StreamStartFailReason::None: break;
        }
        return ModuleFailReason::Unknown;
    }

    bool IsHardwarePixelFormat(const AVPixelFormat format) {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
        return desc && ((desc->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0);
    }
}

std::vector<CameraSpecification> NetworkCameraModule::GetCamerasSpecification() const {
    std::scoped_lock lock(m_camerasSpecificationMutex);
    return m_camerasSpecification;
}

void NetworkCameraModule::SetCameraSettings(CameraSettings settings) {
    std::lock_guard<std::mutex> lock(m_cameraSettingsMutex);
    m_cameraSettings = std::move(settings);
}

void NetworkCameraModule::FlipCamera() {
    m_cameraFlipped.store(!m_cameraFlipped.load());
}

bool NetworkCameraModule::IsCameraFlipped() const {
    return m_cameraFlipped.load();
}

void NetworkCameraModule::RequestKeyframeRateLimited() {
    const uint64_t nowMs = GetMonotonicTimeMs();
    uint64_t lastMs = m_lastPliRequestMs.load(std::memory_order_relaxed);
    if (lastMs != 0 && nowMs >= lastMs && (nowMs - lastMs) < kMinPliIntervalMs) {
        return;
    }
    if (m_lastPliRequestMs.compare_exchange_strong(lastMs, nowMs, std::memory_order_acq_rel)) {
        ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_REQUEST_KEYFRAME);
    }
}

void NetworkCameraModule::UpdateAdaptiveBitrate(const uint32_t lossEvents, const uint32_t receivedFrames) {
    const uint64_t nowMs = GetMonotonicTimeMs();
    if (m_abrWindowStartMs == 0) {
        m_abrWindowStartMs = nowMs;
    }
    m_abrWindowLoss += lossEvents;
    m_abrWindowFrames += receivedFrames;

    if (nowMs < m_abrWindowStartMs + kAbrWindowMs) {
        return;
    }

    const int32_t minBitrate = std::max<int32_t>(400'000, m_baseBitrateBps / 3);
    int32_t newBitrate = m_currentBitrateBps;

    if (m_abrWindowLoss >= 2) {
        // Step down 25% on packet loss
        newBitrate = std::max(minBitrate, (m_currentBitrateBps * 3) / 4);
    } else if (m_abrWindowLoss == 0 && m_abrWindowFrames >= 20 && m_currentBitrateBps < m_baseBitrateBps) {
        // Gradually ramp up 12% when clean
        newBitrate = std::min(m_baseBitrateBps, (m_currentBitrateBps * 9) / 8);
    }

    if (newBitrate != m_currentBitrateBps) {
        m_currentBitrateBps = newBitrate;
        Debug::Log("NetworkCameraModule: ABR adjusting mobile bitrate to {} bps (window loss={})", newBitrate, m_abrWindowLoss);
        ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_SET_BITRATE, newBitrate);
    }

    m_abrWindowStartMs = nowMs;
    m_abrWindowLoss = 0;
    m_abrWindowFrames = 0;
}

void NetworkCameraModule::CleanupDecoderAndBuffers() {
    if (m_packet) {
        av_packet_free(&m_packet);
    }
    if (m_frame) {
        av_frame_free(&m_frame);
    }
    if (m_hwTransferFrame) {
        av_frame_free(&m_hwTransferFrame);
    }
    if (m_swsContext) {
        sws_freeContext(m_swsContext);
        m_swsContext = nullptr;
        m_swsSrcFormat = AV_PIX_FMT_NONE;
        m_swsWidth = 0;
        m_swsHeight = 0;
        m_swsDstWidth = 0;
        m_swsDstHeight = 0;
        m_swsSrcRange = -1;
        m_swsColorspace = -1;
    }
    if (m_codecContext) {
        avcodec_free_context(&m_codecContext);
    }
    if (m_hwDeviceCtx) {
        av_buffer_unref(&m_hwDeviceCtx);
    }
    m_hwPixFmt = AV_PIX_FMT_NONE;
    m_codec = nullptr;
    m_seenVps = false;
    m_seenSps = false;
    m_seenPps = false;
    m_pushFrameBuffer.clear();
    m_pushFrameBuffer.shrink_to_fit();
}

asio::awaitable<bool> NetworkCameraModule::PrepareReceiverAndCamera() {
    Debug::Log("NetworkCameraModule: PrepareReceiverAndCamera");
    CameraSettings settings;
    {
        std::lock_guard<std::mutex> lock(m_cameraSettingsMutex);
        settings = m_cameraSettings;
    }

    CameraSpecification cameraSpecification;
    bool cameraFound = false;
    {
        std::scoped_lock lock(m_camerasSpecificationMutex);
        for (const auto& spec : m_camerasSpecification) {
            if (spec.id == settings.id) {
                cameraSpecification = spec;
                cameraFound = true;
                break;
            }
        }
    }

    std::string cameraName;
    if (settings.customCameraNameEnabled && !settings.cameraName.empty()) {
        cameraName = settings.cameraName;
    } else if (cameraFound) {
        cameraName = cameraSpecification.description;
    } else {
        Debug::LogError(
            "NetworkCameraModule: Camera id '{}' not found in {} reported camera specifications",
            settings.id,
            GetCamerasSpecification().size()
        );
        ProcessError(ModuleFailReason::IncorrectConfig);
        co_return false;
    }

    if (cameraName.empty()) {
        ProcessError(ModuleFailReason::IncorrectConfig);
        co_return false;
    }

    if (!m_camera.Start(cameraName, settings.pixelFormat, settings.width, settings.height, settings.framerate)) {
        Debug::LogError("NetworkCameraModule: Failed to start virtual camera");
        ProcessError(ModuleFailReason::InternalError);
        co_return false;
    }

    CleanupDecoderAndBuffers();

    const int64_t pixels = static_cast<int64_t>(settings.width) * static_cast<int64_t>(settings.height);
    const CodecID targetCodecId = (pixels > kFullHdPixels) ? CodecID::H265 : CodecID::H264;
    m_activeCodecId = targetCodecId;
    m_baseBitrateBps = ComputeBaseBitrate(settings.width, settings.height, settings.framerate);
    m_currentBitrateBps = m_baseBitrateBps;
    m_abrWindowStartMs = 0;
    m_abrWindowLoss = 0;
    m_abrWindowFrames = 0;

    if (!CameraUtilitiesLC::OpenVideoDecoder(
            targetCodecId,
            settings.width,
            settings.height,
            settings.framerate,
            m_codec,
            m_codecContext,
            m_hwDeviceCtx,
            m_hwPixFmt
        )) {
        Debug::LogError("Failed to open FFmpeg video decoder");
        m_camera.Stop();
        ProcessError(ModuleFailReason::InternalError);
        co_return false;
    }

    Debug::Log(
        "NetworkCameraModule: Opened decoder '{}' (hwaccel={})",
        (m_codec && m_codec->name) ? m_codec->name : "unknown",
        m_hwDeviceCtx != nullptr ? "true" : "false"
    );

    m_packet = av_packet_alloc();
    m_frame = av_frame_alloc();
    m_seenVps = false;
    m_seenSps = false;
    m_seenPps = false;
    m_waitForIdrAfterLoss.store(false);
    m_decoderNeedsFlush.store(false);
    m_waitForIdrStartMs.store(0);
    m_waitForIdrDroppedFrames.store(0);
    m_decodePacketPts.store(0);
    m_lastPliRequestMs.store(0);

    {
        std::lock_guard<std::mutex> lock(m_encodedMutex);
        m_encodedQueue.clear();
        m_encodedFreeBuffers.clear();
    }

    m_acceptFrames.store(true);
    m_decodeThread = std::thread([this]() {
        DecodeFramesLoop();
    });
    asio::co_spawn(m_context, ReceiveFrames(), asio::detached);
    co_return true;
}

void NetworkCameraModule::ProcessEncodedFrame(const std::vector<uint8_t>& frameBuffer) {
    if (!m_acceptFrames.load() || !m_codecContext || !m_packet || !m_frame || frameBuffer.empty()) {
        return;
    }

    CameraSettings settings;
    {
        std::lock_guard<std::mutex> lock(m_cameraSettingsMutex);
        settings = m_cameraSettings;
    }

    const uint64_t nowMs = GetMonotonicTimeMs();
    const bool usingH265 = (m_activeCodecId == CodecID::H265);
    const NalSummary nalSummary = AnalyzeNalUnits(frameBuffer, m_activeCodecId);
    const bool hasIdr = nalSummary.hasIdr;

    if (m_waitForIdrAfterLoss.load()) {
        if (!hasIdr) {
            const uint64_t waitStartMs = m_waitForIdrStartMs.load();
            const uint64_t waitMs = (waitStartMs != 0 && nowMs >= waitStartMs) ? (nowMs - waitStartMs) : 0;
            const uint32_t droppedFrames = m_waitForIdrDroppedFrames.fetch_add(1) + 1;

            if (waitMs < kMaxWaitForIdrAfterLossMs) {
                if ((droppedFrames % 10) == 1) {
                    RequestKeyframeRateLimited();
                }
                return;
            }

            Debug::LogWarning(
                "IDR wait timeout after packet loss ({} ms, {} dropped frames); resuming decode",
                waitMs,
                droppedFrames
            );
            m_waitForIdrAfterLoss.store(false);
            m_waitForIdrStartMs.store(0);
            m_waitForIdrDroppedFrames.store(0);
        } else {
            const uint64_t waitStartMs = m_waitForIdrStartMs.load();
            const uint64_t waitMs = (waitStartMs != 0 && nowMs >= waitStartMs) ? (nowMs - waitStartMs) : 0;
            const uint32_t droppedFrames = m_waitForIdrDroppedFrames.exchange(0);
            Debug::Log("Recovered stream sync on IDR after loss ({} ms, {} dropped frames)", waitMs, droppedFrames);
            avcodec_flush_buffers(m_codecContext);
            m_waitForIdrAfterLoss.store(false);
            m_waitForIdrStartMs.store(0);
        }
    }

    if (usingH265) {
        m_seenVps = m_seenVps || nalSummary.hasVps;
        m_seenSps = m_seenSps || nalSummary.hasSps;
        m_seenPps = m_seenPps || nalSummary.hasPps;
        if (!m_seenVps || !m_seenSps || !m_seenPps) {
            RequestKeyframeRateLimited();
            return;
        }
    } else {
        m_seenSps = m_seenSps || nalSummary.hasSps;
        m_seenPps = m_seenPps || nalSummary.hasPps;
        if (!m_seenSps || !m_seenPps) {
            RequestKeyframeRateLimited();
            return;
        }
    }

    av_packet_unref(m_packet);
    if (av_new_packet(m_packet, static_cast<int>(frameBuffer.size())) < 0) {
        return;
    }
    std::memcpy(m_packet->data, frameBuffer.data(), frameBuffer.size());
    const int64_t decodePts = m_decodePacketPts.fetch_add(1, std::memory_order_relaxed);
    m_packet->pts = decodePts;
    m_packet->dts = decodePts;
    m_packet->duration = 1;
    m_packet->time_base = m_codecContext->pkt_timebase;

    auto drainFrames = [&]() {
        while (true) {
            const int recvRet = avcodec_receive_frame(m_codecContext, m_frame);
            if (recvRet == AVERROR(EAGAIN) || recvRet == AVERROR_EOF) {
                break;
            }
            if (recvRet < 0) {
                break;
            }

            const AVPixelFormat decodedFormat = static_cast<AVPixelFormat>(m_frame->format);
            const bool decodedWithHardwareFormat = IsHardwarePixelFormat(decodedFormat);
            const AVFrame* decodeFrame = m_frame;

            if (decodedWithHardwareFormat) {
                if (!m_hwTransferFrame) {
                    m_hwTransferFrame = av_frame_alloc();
                    if (!m_hwTransferFrame) {
                        av_frame_unref(m_frame);
                        break;
                    }
                }
                av_frame_unref(m_hwTransferFrame);
                if (av_hwframe_transfer_data(m_hwTransferFrame, m_frame, 0) < 0) {
                    av_frame_unref(m_frame);
                    continue;
                }
                decodeFrame = m_hwTransferFrame;
            }

            const int targetW = settings.width;
            const int targetH = settings.height;
            constexpr AVPixelFormat targetFmt = AV_PIX_FMT_NV12;
            const int bufferSize = av_image_get_buffer_size(targetFmt, targetW, targetH, 1);
            if (bufferSize <= 0) {
                av_frame_unref(m_frame);
                if (decodedWithHardwareFormat && m_hwTransferFrame) av_frame_unref(m_hwTransferFrame);
                continue;
            }

            if (m_pushFrameBuffer.size() != static_cast<size_t>(bufferSize)) {
                m_pushFrameBuffer.resize(static_cast<size_t>(bufferSize));
            }

            const AVPixelFormat swsSrcFormat = NormalizeDeprecatedYuvjFormat(static_cast<AVPixelFormat>(decodeFrame->format));
            const bool needsConvert = (swsSrcFormat != targetFmt) ||
                                      (decodeFrame->width != targetW) ||
                                      (decodeFrame->height != targetH);

            if (needsConvert) {
                const int srcRange = IsFullRangeFrame(decodeFrame) ? 1 : 0;
                const int colorspace = ResolveSwsColorspace(decodeFrame);

                const bool needNewCtx = !m_swsContext ||
                    m_swsWidth != decodeFrame->width ||
                    m_swsHeight != decodeFrame->height ||
                    m_swsDstWidth != targetW ||
                    m_swsDstHeight != targetH ||
                    m_swsSrcFormat != swsSrcFormat;

                if (needNewCtx) {
                    if (m_swsContext) sws_freeContext(m_swsContext);
                    m_swsContext = sws_getContext(
                        decodeFrame->width,
                        decodeFrame->height,
                        swsSrcFormat,
                        targetW,
                        targetH,
                        targetFmt,
                        SWS_FAST_BILINEAR,
                        nullptr,
                        nullptr,
                        nullptr
                    );
                    m_swsSrcFormat = swsSrcFormat;
                    m_swsWidth = decodeFrame->width;
                    m_swsHeight = decodeFrame->height;
                    m_swsDstWidth = targetW;
                    m_swsDstHeight = targetH;
                    m_swsSrcRange = -1;
                    m_swsColorspace = -1;
                }

                if (m_swsContext) {
                    // Only call sws_setColorspaceDetails when colorspace/range actually changes!
                    if (m_swsSrcRange != srcRange || m_swsColorspace != colorspace) {
                        if (const int* cs = sws_getCoefficients(colorspace)) {
                            sws_setColorspaceDetails(m_swsContext, cs, srcRange, cs, 0, 0, 1 << 16, 1 << 16);
                        }
                        m_swsSrcRange = srcRange;
                        m_swsColorspace = colorspace;
                    }

                    // Scale DIRECTLY into m_pushFrameBuffer (eliminates intermediate m_frameNv12 copy!)
                    uint8_t* dstData[4]{};
                    int dstLinesize[4]{};
                    av_image_fill_arrays(dstData, dstLinesize, m_pushFrameBuffer.data(), targetFmt, targetW, targetH, 1);
                    sws_scale(
                        m_swsContext,
                        decodeFrame->data,
                        decodeFrame->linesize,
                        0,
                        decodeFrame->height,
                        dstData,
                        dstLinesize
                    );
                }
            } else {
                av_image_copy_to_buffer(
                    m_pushFrameBuffer.data(),
                    static_cast<int>(m_pushFrameBuffer.size()),
                    decodeFrame->data,
                    decodeFrame->linesize,
                    targetFmt,
                    targetW,
                    targetH,
                    1
                );
            }

            av_frame_unref(m_frame);
            if (decodedWithHardwareFormat && m_hwTransferFrame) {
                av_frame_unref(m_hwTransferFrame);
            }

            if (m_cameraFlipped.load(std::memory_order_relaxed)) {
                RotateNv12Buffer180(m_pushFrameBuffer.data(), targetW, targetH);
            }

            // Push directly to VirtualCamera on dedicated decode thread (zero FramePacer latency & never blocks Asio!)
            m_camera.PushFrame(m_pushFrameBuffer.data());
        }
    };

    int sendRet = avcodec_send_packet(m_codecContext, m_packet);
    if (sendRet == AVERROR(EAGAIN)) {
        drainFrames();
        sendRet = avcodec_send_packet(m_codecContext, m_packet);
    }

    if (sendRet < 0) {
        drainFrames();
        if (sendRet == AVERROR_EXTERNAL) {
            avcodec_flush_buffers(m_codecContext);
            RequestKeyframeRateLimited();
        }
    } else {
        drainFrames();
    }

    av_packet_unref(m_packet);
}

asio::awaitable<void> NetworkCameraModule::ReceiveFrames() {
    m_receiveFramesRunning.store(true);
    Debug::Log("NetworkCameraModule: ReceiveFrames started");

    std::vector<uint8_t> frameBuffer;
    frameBuffer.reserve(256 * 1024);

    while (m_acceptFrames.load()) {
        const std::shared_ptr<SRTP::Stream> stream = m_videoStream;
        if (!stream) break;

        co_await stream->AsyncReceive(frameBuffer);
        if (!m_acceptFrames.load()) {
            break;
        }

        const uint32_t lossCount = stream->ConsumeReceiveLossCount();
        if (lossCount > 0) {
            bool expected = false;
            if (m_waitForIdrAfterLoss.compare_exchange_strong(expected, true)) {
                Debug::LogWarning("RTP loss detected (count={}), requesting IDR keyframe", lossCount);
                m_waitForIdrStartMs.store(GetMonotonicTimeMs());
                m_waitForIdrDroppedFrames.store(0);
            }
            RequestKeyframeRateLimited();
        }

        if (frameBuffer.empty()) {
            UpdateAdaptiveBitrate(lossCount, 0);
            continue;
        }

        UpdateAdaptiveBitrate(lossCount, 1);

        {
            std::lock_guard<std::mutex> lock(m_encodedMutex);
            if (m_encodedQueue.size() >= kMaxEncodedQueueDepth) {
                // Keep decode latency bounded to ~3 frames max!
                while (!m_encodedQueue.empty()) {
                    if (m_encodedFreeBuffers.size() < 4) {
                        m_encodedFreeBuffers.push_back(std::move(m_encodedQueue.front()));
                    }
                    m_encodedQueue.pop_front();
                }

                bool expected = false;
                if (m_waitForIdrAfterLoss.compare_exchange_strong(expected, true)) {
                    m_waitForIdrStartMs.store(GetMonotonicTimeMs());
                    m_waitForIdrDroppedFrames.store(0);
                    m_decoderNeedsFlush.store(true);
                }
                RequestKeyframeRateLimited();
            }

            m_encodedQueue.push_back(std::move(frameBuffer));
            if (!m_encodedFreeBuffers.empty()) {
                frameBuffer = std::move(m_encodedFreeBuffers.back());
                m_encodedFreeBuffers.pop_back();
                frameBuffer.clear();
            } else {
                frameBuffer.clear();
                frameBuffer.reserve(256 * 1024);
            }
            m_encodedCv.notify_one();
        }
    }

    m_receiveFramesRunning.store(false);
}

void NetworkCameraModule::DecodeFramesLoop() {
    while (m_acceptFrames.load()) {
        std::vector<uint8_t> frameBuffer;
        {
            std::unique_lock<std::mutex> lock(m_encodedMutex);
            m_encodedCv.wait(lock, [this]() {
                return !m_encodedQueue.empty() || !m_acceptFrames.load();
            });

            if (!m_acceptFrames.load() && m_encodedQueue.empty()) {
                break;
            }

            if (!m_encodedQueue.empty()) {
                frameBuffer = std::move(m_encodedQueue.front());
                m_encodedQueue.pop_front();
            }
        }

        if (!m_acceptFrames.load()) {
            break;
        }

        if (!frameBuffer.empty()) {
            if (m_decoderNeedsFlush.exchange(false) && m_codecContext) {
                avcodec_flush_buffers(m_codecContext);
            }
            ProcessEncodedFrame(frameBuffer);

            std::lock_guard<std::mutex> lock(m_encodedMutex);
            if (m_encodedFreeBuffers.size() < 4 && frameBuffer.capacity() <= 2 * 1024 * 1024) {
                frameBuffer.clear();
                m_encodedFreeBuffers.push_back(std::move(frameBuffer));
            }
        }
    }
}

void NetworkCameraModule::RequestCamerasSpecificationRefresh() {
    if (ConnectionManager::GetConnectionState() != ConnectionState::CONNECTED ||
        (GetModuleState() != ModuleState::Disabled && GetModuleState() != ModuleState::Initializing)) {
        return;
    }

    constexpr uint64_t kMinSpecFetchIntervalMs = 2000;
    const uint64_t nowMs = GetMonotonicTimeMs();
    const uint64_t lastMs = m_lastSpecFetchMs.load(std::memory_order_relaxed);
    if (lastMs != 0 && nowMs >= lastMs && (nowMs - lastMs) < kMinSpecFetchIntervalMs) {
        return;
    }

    if (m_specFetchInFlight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    m_lastSpecFetchMs.store(nowMs, std::memory_order_relaxed);
    const std::shared_ptr<BaseModule> instance = shared_from_this();
    asio::co_spawn(m_context, [instance, this]() -> asio::awaitable<void> {
        co_await UpdateCamerasSpecificationList();
    }, asio::detached);
}

asio::awaitable<void> NetworkCameraModule::UpdateCamerasSpecificationList() {
    struct InFlightGuard {
        std::atomic<bool>& flag;
        ~InFlightGuard() { flag.store(false, std::memory_order_release); }
    } guard{m_specFetchInFlight};

    // Fetch on connect / permission grant (with at most 2 retries if empty) instead of polling Camera2 every 20s forever.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (GetModuleState() == ModuleState::Uninitialized ||
            ConnectionManager::GetConnectionState() != ConnectionState::CONNECTED) {
            co_return;
        }

        const ModuleState state = GetModuleState();
        if (state == ModuleState::Disabled || state == ModuleState::Initializing) {
            const std::optional<PC_Package> response = co_await ConnectionManager::SendRequest(
                PC_PackageType::NETWORK_CAMERA_MODULE_REQUEST_CAMERAS_SPECIFICATION_LIST
            );
            if (response.has_value()) {
                std::vector<CameraSpecification> updatedSpecifications;
                response.value()->GetValue(updatedSpecifications);
                if (!updatedSpecifications.empty()) {
                    std::scoped_lock lock(m_camerasSpecificationMutex);
                    m_camerasSpecification = std::move(updatedSpecifications);
                    co_return;
                }
            }
        }

        if (attempt + 1 >= 3) {
            break;
        }

        asio::steady_timer timer(m_context);
        timer.expires_after(std::chrono::seconds(2));
        std::error_code ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec) co_return;
    }
}

void NetworkCameraModule::EnableResponseCallbacks() {
    const std::shared_ptr<BaseModule> instance = shared_from_this();
    ConnectionManager::AddResponseHandler(PC_PackageType::NETWORK_CAMERA_MODULE_ENABLE, [instance, this](PC_Package&&) mutable {
        if (GetModuleState() == ModuleState::Enabled) {
            ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_STATE_CHANGED, true);
            return;
        }
        Enable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::NETWORK_CAMERA_MODULE_STATE_CHANGED, [instance, this](PC_Package&& package) mutable {
        const bool peerEnabled = package->GetValue<bool>();
        m_peerModuleEnabled.store(peerEnabled);
        if (!peerEnabled) {
            Disable(true);
        }
    });
}

void NetworkCameraModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_CAMERA_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::NETWORK_CAMERA_MODULE_STATE_CHANGED);
}

void NetworkCameraModule::OnInitialize() {
    RequestCamerasSpecificationRefresh();
}

asio::awaitable<void> NetworkCameraModule::OnEnable() {
    const std::shared_ptr<BaseModule> instance = shared_from_this();
    m_peerModuleEnabled.store(false);
    ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_ENABLE);

    CameraSettings settings;
    {
        std::lock_guard<std::mutex> lock(m_cameraSettingsMutex);
        settings = m_cameraSettings;
    }

    Debug::Log(
        "NetworkCameraModule: Enabling, cameraId={}, {}x{}@{}",
        settings.id,
        settings.width,
        settings.height,
        settings.framerate
    );

    m_localKey = SRTP::Stream::GenerateKey();

    {
        const std::optional<PC_Package> response = co_await ConnectionManager::SendRequest(
            PC_PackageType::NETWORK_CAMERA_MODULE_REQUEST_REMOTE_KEY,
            m_localKey
        );
        if (ShouldAbortEnable()) co_return;

        if (!response.has_value()) {
            Debug::LogError("No response to remote key request");
            ProcessError(ModuleFailReason::Timeout);
            co_return;
        }

        response.value()->GetValue(m_remoteKey);
    }

    const int64_t requestedPixels = static_cast<int64_t>(settings.width) * static_cast<int64_t>(settings.height);
    m_activeCodecId = (requestedPixels > kFullHdPixels) ? CodecID::H265 : CodecID::H264;
    m_videoStream = std::make_shared<SRTP::Stream>(
        m_context,
        m_localKey,
        m_remoteKey,
        settings.framerate,
        ToSrtpVideoCodec(m_activeCodecId)
    );
    const UDPEndpoint endpoint = m_videoStream->Bind();
    Debug::Log("SRTP local bind port: {}", endpoint.port());

    // Start VCam, open decoder, and begin ReceiveFrames() BEFORE telling mobile to start encoding,
    // so we NEVER miss the initial SPS/PPS + first IDR frame!
    if (!co_await PrepareReceiverAndCamera()) {
        if (m_videoStream) {
            m_videoStream->Close();
            m_videoStream.reset();
        }
        co_return;
    }

    ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_PORT_INFO, endpoint.port());

    {
        CameraFormat cameraFormat(settings.width, settings.height, settings.framerate);
        std::string cameraID = settings.id;

        const std::optional<PC_Package> response = co_await ConnectionManager::SendRequest(
            PC_PackageType::NETWORK_CAMERA_MODULE_REQUEST_START_STREAM,
            cameraID,
            cameraFormat
        );
        if (ShouldAbortEnable()) co_return;

        if (!response.has_value()) {
            Debug::LogError("No response to start stream request");
            ProcessError(ModuleFailReason::Timeout);
            co_return;
        }

        const StreamStartFailReason reason = response.value()->GetValue<StreamStartFailReason>();
        if (reason != StreamStartFailReason::None) {
            Debug::LogError("Failed to start stream: {}", magic_enum::enum_name(reason));
            ProcessError(ToModuleFailReason(reason));
            co_return;
        }
    }

    ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_STATE_CHANGED, true);
}

asio::awaitable<void> NetworkCameraModule::OnDisable() {
    const std::shared_ptr<BaseModule> instance = shared_from_this();
    m_peerModuleEnabled.store(false);
    ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_STATE_CHANGED, false);

    m_acceptFrames.store(false);
    m_waitForIdrAfterLoss.store(false);
    m_decoderNeedsFlush.store(false);
    m_waitForIdrStartMs.store(0);
    m_waitForIdrDroppedFrames.store(0);
    m_decodePacketPts.store(0);

    const std::shared_ptr<SRTP::Stream> stream = m_videoStream;
    m_videoStream.reset();
    if (stream) {
        stream->Close();
    }

    asio::steady_timer stopWait(m_context);
    for (int i = 0; i < 100 && m_receiveFramesRunning.load(); ++i) {
        stopWait.expires_after(std::chrono::milliseconds(10));
        co_await stopWait.async_wait(asio::use_awaitable);
    }

    ConnectionManager::Send(PC_PackageType::NETWORK_CAMERA_MODULE_REQUEST_STOP_STREAM);

    {
        std::lock_guard<std::mutex> lock(m_encodedMutex);
        m_encodedQueue.clear();
        m_encodedFreeBuffers.clear();
    }
    m_encodedCv.notify_all();

    if (m_decodeThread.joinable()) {
        m_decodeThread.join();
    }

    m_camera.Stop();
    CleanupDecoderAndBuffers();

    co_return;
}

asio::awaitable<void> NetworkCameraModule::OnShutdown() {
    const std::shared_ptr<BaseModule> instance = shared_from_this();
    m_acceptFrames.store(false);
    if (m_videoStream) {
        m_videoStream->Close();
        m_videoStream.reset();
    }
    {
        std::lock_guard<std::mutex> lock(m_encodedMutex);
        m_encodedQueue.clear();
        m_encodedFreeBuffers.clear();
    }
    m_encodedCv.notify_all();
    if (m_decodeThread.joinable()) {
        m_decodeThread.join();
    }
    m_camera.Stop();
    CleanupDecoderAndBuffers();
    {
        std::scoped_lock lock(m_camerasSpecificationMutex);
        m_camerasSpecification.clear();
    }
    m_lastSpecFetchMs.store(0, std::memory_order_relaxed);
    co_return;
}

const char* NetworkCameraModule::GetModuleName() const {
    return "NetworkCameraModule";
}

ModuleType NetworkCameraModule::GetModuleType() const {
    return ModuleType::NetworkCamera;
}
