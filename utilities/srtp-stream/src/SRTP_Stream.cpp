#include <SRTP_Stream.h>
#include <DebugLog.h>
#include <boost/endian.hpp>
#include <asio/awaitable.hpp>
#include <asio.hpp>
#include <openssl/rand.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <stdexcept>

namespace SRTP {

    static std::atomic<bool> g_isSrtpInited{false};
    static constexpr size_t SOCKET_BUFFER_SIZE = 4 * 1024 * 1024;
    static constexpr size_t PACING_BURST_PACKETS = 6;
    static constexpr auto PACING_DELAY = std::chrono::microseconds(150);
    static std::atomic<uint32_t> g_unprotectFailCount{0};
    static std::atomic<uint32_t> g_protectFailCount{0};
    static std::atomic<uint64_t> g_rtpReceivedCount{0};

    static bool SendNoThrow(UDPSocket& socket, const void* data, const size_t size) {
        std::error_code ec;
        socket.send(asio::const_buffer(data, size), 0, ec);
        return !ec;
    }

    static uint8_t H264NalType(const uint8_t firstByte) {
        return firstByte & 0x1F;
    }

    static uint8_t H265NalType(const uint8_t firstByte) {
        return static_cast<uint8_t>((firstByte >> 1) & 0x3F);
    }

    static bool SeqBefore(const uint16_t a, const uint16_t b) {
        return static_cast<int16_t>(a - b) < 0;
    }

    static bool AppendRtpPayloadToBuffer(
        const VideoCodec codec,
        const uint8_t* rtpPayload,
        const size_t rtpPayloadLen,
        uint8_t* dst,
        const size_t dstCap,
        uint16_t& outLen,
        bool& outIsStart
    ) {
        static constexpr uint8_t kStartCode[4] = {0x00, 0x00, 0x00, 0x01};
        if (!rtpPayload || rtpPayloadLen == 0) {
            return false;
        }

        const uint8_t firstByte = rtpPayload[0];
        if (codec == VideoCodec::H265) {
            const uint8_t nalType = H265NalType(firstByte);
            if (nalType == 49) { // FU
                if (rtpPayloadLen < 3) {
                    return false;
                }

                const uint8_t fuIndicator0 = rtpPayload[0];
                const uint8_t fuIndicator1 = rtpPayload[1];
                const uint8_t fuHeader = rtpPayload[2];
                const bool isStart = (fuHeader & 0x80) != 0;
                const uint8_t originalNalType = fuHeader & 0x3F;
                outIsStart = isStart;

                size_t written = 0;
                const size_t payloadPartLen = rtpPayloadLen - 3;
                const size_t needed = (isStart ? (sizeof(kStartCode) + 2) : 0) + payloadPartLen;
                if (needed > dstCap) {
                    return false;
                }

                if (isStart) {
                    std::memcpy(dst, kStartCode, sizeof(kStartCode));
                    written += sizeof(kStartCode);
                    dst[written++] = static_cast<uint8_t>((fuIndicator0 & 0x81) | (originalNalType << 1));
                    dst[written++] = fuIndicator1;
                }

                std::memcpy(dst + written, rtpPayload + 3, payloadPartLen);
                written += payloadPartLen;
                outLen = static_cast<uint16_t>(written);
                return true;
            }

            outIsStart = true;
            const size_t needed = sizeof(kStartCode) + rtpPayloadLen;
            if (needed > dstCap) {
                return false;
            }
            std::memcpy(dst, kStartCode, sizeof(kStartCode));
            std::memcpy(dst + sizeof(kStartCode), rtpPayload, rtpPayloadLen);
            outLen = static_cast<uint16_t>(needed);
            return true;
        }

        const uint8_t nalType = H264NalType(firstByte);
        if (nalType == 28) { // FU-A
            if (rtpPayloadLen < 2) {
                return false;
            }

            const uint8_t fuHeader = rtpPayload[1];
            const bool isStart = (fuHeader & 0x80) != 0;
            outIsStart = isStart;

            size_t written = 0;
            const size_t payloadPartLen = rtpPayloadLen - 2;
            const size_t needed = (isStart ? (sizeof(kStartCode) + 1) : 0) + payloadPartLen;
            if (needed > dstCap) {
                return false;
            }

            if (isStart) {
                std::memcpy(dst, kStartCode, sizeof(kStartCode));
                written += sizeof(kStartCode);
                dst[written++] = static_cast<uint8_t>((firstByte & 0xE0) | (fuHeader & 0x1F));
            }

            std::memcpy(dst + written, rtpPayload + 2, payloadPartLen);
            written += payloadPartLen;
            outLen = static_cast<uint16_t>(written);
            return true;
        }

        outIsStart = true;
        const size_t needed = sizeof(kStartCode) + rtpPayloadLen;
        if (needed > dstCap) {
            return false;
        }
        std::memcpy(dst, kStartCode, sizeof(kStartCode));
        std::memcpy(dst + sizeof(kStartCode), rtpPayload, rtpPayloadLen);
        outLen = static_cast<uint16_t>(needed);
        return true;
    }

    static bool AppendRtpPayloadDirect(
        const VideoCodec codec,
        const uint8_t* rtpPayload,
        const size_t rtpPayloadLen,
        std::vector<uint8_t>& outPayload,
        bool& outIsStart
    ) {
        static constexpr uint8_t kStartCode[4] = {0x00, 0x00, 0x00, 0x01};
        if (!rtpPayload || rtpPayloadLen == 0) {
            return false;
        }

        const uint8_t firstByte = rtpPayload[0];
        if (codec == VideoCodec::H265) {
            const uint8_t nalType = H265NalType(firstByte);
            if (nalType == 49) {
                if (rtpPayloadLen < 3) {
                    return false;
                }

                const uint8_t fuIndicator0 = rtpPayload[0];
                const uint8_t fuIndicator1 = rtpPayload[1];
                const uint8_t fuHeader = rtpPayload[2];
                const bool isStart = (fuHeader & 0x80) != 0;
                const uint8_t originalNalType = fuHeader & 0x3F;
                outIsStart = isStart;

                if (outPayload.empty() && !isStart) {
                    return false;
                }

                if (isStart) {
                    outPayload.insert(outPayload.end(), kStartCode, kStartCode + sizeof(kStartCode));
                    outPayload.push_back(static_cast<uint8_t>((fuIndicator0 & 0x81) | (originalNalType << 1)));
                    outPayload.push_back(fuIndicator1);
                }

                outPayload.insert(outPayload.end(), rtpPayload + 3, rtpPayload + rtpPayloadLen);
                return true;
            }

            outIsStart = true;
            outPayload.insert(outPayload.end(), kStartCode, kStartCode + sizeof(kStartCode));
            outPayload.insert(outPayload.end(), rtpPayload, rtpPayload + rtpPayloadLen);
            return true;
        }

        const uint8_t nalType = H264NalType(firstByte);
        if (nalType == 28) {
            if (rtpPayloadLen < 2) {
                return false;
            }

            const uint8_t fuHeader = rtpPayload[1];
            const bool isStart = (fuHeader & 0x80) != 0;
            outIsStart = isStart;

            if (outPayload.empty() && !isStart) {
                return false;
            }

            if (isStart) {
                outPayload.insert(outPayload.end(), kStartCode, kStartCode + sizeof(kStartCode));
                outPayload.push_back(static_cast<uint8_t>((firstByte & 0xE0) | (fuHeader & 0x1F)));
            }

            outPayload.insert(outPayload.end(), rtpPayload + 2, rtpPayload + rtpPayloadLen);
            return true;
        }

        outIsStart = true;
        outPayload.insert(outPayload.end(), kStartCode, kStartCode + sizeof(kStartCode));
        outPayload.insert(outPayload.end(), rtpPayload, rtpPayload + rtpPayloadLen);
        return true;
    }

    Stream::Stream(
        IOContext& context,
        const std::vector<uint8_t>& localKey,
        const std::vector<uint8_t>& remoteKey,
        uint32_t framerate,
        const VideoCodec codec
    ) : m_socket(context),
        m_context(context),
        m_videoCodec(codec) {

        if (framerate == 0) {
            framerate = 30;
        }

        // Audio streams pass sample rate (e.g. 48000 Hz) for 20ms packets (960 samples/frame);
        // video streams pass FPS (e.g. 30/60) on a 90 kHz RTP clock.
        if (framerate >= 1000) {
            m_timestampInc = framerate / 50;
        } else {
            m_timestampInc = 90000 / framerate;
        }

        if (RAND_bytes(reinterpret_cast<unsigned char*>(&m_localSSRC), sizeof(m_localSSRC)) != 1 || m_localSSRC == 0) {
            m_localSSRC = 0x4C435254;
        }

        if (!g_isSrtpInited.exchange(true)) {
            if (srtp_init() != srtp_err_status_ok) {
                Debug::LogError("SRTP init failed");
            }
        }

        m_sendSession = CreateSrtpSession(localKey, m_localSSRC, ssrc_any_outbound);
        m_recvSession = CreateSrtpSession(remoteKey, 0, ssrc_any_inbound);
    }

    Stream::~Stream() {
        Close();
        if (m_sendSession != nullptr) {
            srtp_dealloc(m_sendSession);
            m_sendSession = nullptr;
        }
        if (m_recvSession != nullptr) {
            srtp_dealloc(m_recvSession);
            m_recvSession = nullptr;
        }
    }

    void Stream::Bind(const UDPEndpoint& endpoint) {
        if (!m_socket.is_open()) {
            m_socket.open(endpoint.protocol());
        }
        ConfigureSocketBuffers();
        m_socket.connect(endpoint);
        Debug::Log("SRTP bind: {}:{}", endpoint.address().to_string(), endpoint.port());
    }

    void Stream::Bind(UDPEndpoint&& endpoint) {
        Bind(static_cast<const UDPEndpoint&>(endpoint));
    }

    UDPEndpoint Stream::Bind() {
        if (!m_socket.is_open()) {
            m_socket.open(asio::ip::udp::v4());
        }
        ConfigureSocketBuffers();
        m_socket.bind(UDPEndpoint(asio::ip::udp::v4(), 0));
        return m_socket.local_endpoint();
    }

    void Stream::Close() {
        m_stopReceiving.store(true, std::memory_order_release);
        std::error_code ec;
        if (m_socket.is_open()) {
            m_socket.cancel(ec);
            ec.clear();
            m_socket.close(ec);
        }
    }

    void Stream::ResetReassemblyState() {
        m_frameActive = false;
        m_markerSeen = false;
        m_startSeen = false;
        m_bufferedCount = 0;
        if (m_reorderRing) {
            for (ReorderSlot& slot : *m_reorderRing) {
                slot.occupied = false;
            }
        }
    }

    bool Stream::ProcessVideoPacket(const uint8_t* packetData, int length, std::vector<uint8_t>& outPayload) {
        if (!m_recvSession) {
            return false;
        }

        if (srtp_unprotect(m_recvSession, const_cast<uint8_t*>(packetData), &length) != srtp_err_status_ok) {
            m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
            if ((++g_unprotectFailCount % 100) == 1) {
                Debug::LogWarning("SRTP unprotect failed (count={})", g_unprotectFailCount.load());
            }
            return false;
        }

        if (length <= static_cast<int>(sizeof(Header))) {
            return false;
        }

        const Header* header = reinterpret_cast<const Header*>(packetData);
        const bool frameComplete = (header->m_pt & 0x80) != 0;
        const uint16_t seq = boost::endian::big_to_native(header->seq);
        const uint32_t timestamp = boost::endian::big_to_native(header->timestamp);
        g_rtpReceivedCount.fetch_add(1, std::memory_order_relaxed);

        const uint8_t* rtpPayload = packetData + sizeof(Header);
        const size_t rtpPayloadLen = static_cast<size_t>(length) - sizeof(Header);
        if (rtpPayloadLen == 0) {
            return false;
        }

        // Handle new frame timestamp
        if (!m_frameActive || timestamp != m_frameTimestamp) {
            if (m_frameActive) {
                // Ignore stale packets from an already-completed or older timestamp
                if (static_cast<int32_t>(timestamp - m_frameTimestamp) < 0) {
                    return false;
                }
                m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
            }
            ResetReassemblyState();
            outPayload.clear();
            m_frameActive = true;
            m_frameTimestamp = timestamp;
            m_expectedSeq = seq;
        }

        // Fast path: in-order packet with no buffered out-of-order packets
        if (m_bufferedCount == 0 && seq == m_expectedSeq) {
            bool isStart = false;
            if (outPayload.empty()) {
                // Check if this packet starts a NAL; if not, it could be an out-of-order second fragment
                // arriving before packet 0! Buffer it instead of dropping the whole frame immediately.
                const uint8_t firstByte = rtpPayload[0];
                bool packetIsStart = true;
                if (m_videoCodec == VideoCodec::H265 && H265NalType(firstByte) == 49 && rtpPayloadLen >= 3) {
                    packetIsStart = (rtpPayload[2] & 0x80) != 0;
                } else if (m_videoCodec == VideoCodec::H264 && H264NalType(firstByte) == 28 && rtpPayloadLen >= 2) {
                    packetIsStart = (rtpPayload[1] & 0x80) != 0;
                }

                if (packetIsStart) {
                    if (!AppendRtpPayloadDirect(m_videoCodec, rtpPayload, rtpPayloadLen, outPayload, isStart)) {
                        m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
                        ResetReassemblyState();
                        outPayload.clear();
                        return false;
                    }
                    m_startSeen = true;
                    if (frameComplete) {
                        ResetReassemblyState();
                        return true;
                    }
                    m_expectedSeq = static_cast<uint16_t>(seq + 1);
                    return false;
                }
                // Fall through to reorder ring so an earlier start packet can arrive!
            } else {
                if (!AppendRtpPayloadDirect(m_videoCodec, rtpPayload, rtpPayloadLen, outPayload, isStart)) {
                    m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
                    ResetReassemblyState();
                    outPayload.clear();
                    return false;
                }
                if (frameComplete) {
                    ResetReassemblyState();
                    return true;
                }
                m_expectedSeq = static_cast<uint16_t>(seq + 1);
                return false;
            }
        }

        // Out-of-order path: lazily allocate fixed 256-slot ring once per Stream lifetime (zero per-packet heap allocs)
        if (!m_reorderRing) {
            m_reorderRing = std::make_unique<std::array<ReorderSlot, REORDER_RING_SIZE>>();
        }

        const size_t slotIdx = seq & (REORDER_RING_SIZE - 1);
        ReorderSlot& slot = (*m_reorderRing)[slotIdx];

        if (slot.occupied && slot.seq != seq) {
            // Ring overflow -> loss
            m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
            ResetReassemblyState();
            outPayload.clear();
            return false;
        }

        if (!slot.occupied) {
            uint16_t chunkLen = 0;
            bool isStart = false;
            if (!AppendRtpPayloadToBuffer(m_videoCodec, rtpPayload, rtpPayloadLen, slot.data.data(), slot.data.size(), chunkLen, isStart)) {
                m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
                ResetReassemblyState();
                outPayload.clear();
                return false;
            }
            slot.occupied = true;
            slot.seq = seq;
            slot.timestamp = timestamp;
            slot.marker = frameComplete;
            slot.isStart = isStart;
            slot.length = chunkLen;
            ++m_bufferedCount;

            if (isStart && outPayload.empty() && (!m_startSeen || SeqBefore(seq, m_expectedSeq))) {
                m_expectedSeq = seq;
                m_startSeen = true;
            }
        }

        if (frameComplete) {
            m_markerSeen = true;
            m_markerSeq = seq;
        }

        if (!m_startSeen && outPayload.empty()) {
            // Still waiting for the start-of-NAL packet to arrive out of order
            if (m_bufferedCount > 32) {
                m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
                ResetReassemblyState();
                outPayload.clear();
            }
            return false;
        }

        // Drain contiguous packets from the ring
        while (true) {
            ReorderSlot& nextSlot = (*m_reorderRing)[m_expectedSeq & (REORDER_RING_SIZE - 1)];
            if (!nextSlot.occupied || nextSlot.seq != m_expectedSeq || nextSlot.timestamp != m_frameTimestamp) {
                break;
            }

            if (outPayload.empty() && !nextSlot.isStart) {
                m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
                ResetReassemblyState();
                outPayload.clear();
                return false;
            }

            outPayload.insert(outPayload.end(), nextSlot.data.data(), nextSlot.data.data() + nextSlot.length);
            const bool wasMarker = nextSlot.marker;
            nextSlot.occupied = false;
            --m_bufferedCount;

            if ((m_markerSeen && m_expectedSeq == m_markerSeq) || wasMarker) {
                ResetReassemblyState();
                return true;
            }
            m_expectedSeq = static_cast<uint16_t>(m_expectedSeq + 1);
        }

        return false;
    }

    void Stream::Receive(std::vector<uint8_t>& payload) {
        payload.clear();
        ResetReassemblyState();

        while (true) {
            std::error_code ec;
            const size_t received = m_socket.receive(asio::buffer(m_recvBuffer), 0, ec);
            if (ec) {
                payload.clear();
                return;
            }

            if (ProcessVideoPacket(m_recvBuffer.data(), static_cast<int>(received), payload)) {
                return;
            }
        }
    }

    void Stream::Send(const std::vector<uint8_t>& payloadData) {
        Send(payloadData.data(), payloadData.size());
    }

    void Stream::Send(const uint8_t* payload, const size_t size) {
        if (!payload || size == 0 || !m_sendSession) return;
        const uint32_t currentTimestamp = m_timestamp.fetch_add(m_timestampInc);

        if (size <= MAX_PAYLOAD_SIZE) {
            BuildRtpHeader(m_sendBuffer.data(), currentTimestamp, m_sequence.fetch_add(1), true);
            std::memcpy(m_sendBuffer.data() + sizeof(Header), payload, size);

            int length = static_cast<int>(sizeof(Header) + size);
            if (srtp_protect(m_sendSession, m_sendBuffer.data(), &length) != srtp_err_status_ok) {
                if ((++g_protectFailCount % 100) == 1) {
                    Debug::LogWarning("SRTP protect failed (count={})", g_protectFailCount.load());
                }
                return;
            }
            SendNoThrow(m_socket, m_sendBuffer.data(), static_cast<size_t>(length));
        } else {
            const uint8_t nalHeader = payload[0];
            const uint8_t fuIndicator = static_cast<uint8_t>((nalHeader & 0xE0) | 28);
            const uint8_t nalType = H264NalType(nalHeader);

            const uint8_t* dataPtr = payload + 1;
            size_t remaining = size - 1;

            while (remaining > 0) {
                const size_t fragmentSize = std::min(remaining, MAX_PAYLOAD_SIZE);
                const bool isFirst = (dataPtr == payload + 1);
                const bool isLast = (remaining <= MAX_PAYLOAD_SIZE);

                uint8_t fuHeader = nalType;
                if (isFirst) fuHeader |= 0x80;
                if (isLast)  fuHeader |= 0x40;

                BuildRtpHeader(m_sendBuffer.data(), currentTimestamp, m_sequence.fetch_add(1), isLast);
                m_sendBuffer[sizeof(Header)] = fuIndicator;
                m_sendBuffer[sizeof(Header) + 1] = fuHeader;
                std::memcpy(m_sendBuffer.data() + sizeof(Header) + 2, dataPtr, fragmentSize);

                int length = static_cast<int>(sizeof(Header) + 2 + fragmentSize);
                if (srtp_protect(m_sendSession, m_sendBuffer.data(), &length) != srtp_err_status_ok) {
                    if ((++g_protectFailCount % 100) == 1) {
                        Debug::LogWarning("SRTP protect failed (count={})", g_protectFailCount.load());
                    }
                    return;
                }

                if (!SendNoThrow(m_socket, m_sendBuffer.data(), static_cast<size_t>(length))) {
                    return;
                }

                dataPtr += fragmentSize;
                remaining -= fragmentSize;
            }
        }
    }

    asio::awaitable<void> Stream::AsyncSend(const uint8_t* payload, const size_t size) {
        if (!payload || size == 0) co_return;
        const uint32_t currentTimestamp = m_timestamp.fetch_add(m_timestampInc);
        co_await AsyncSendNal(payload, size, currentTimestamp, true);
    }

    asio::awaitable<void> Stream::AsyncSend(const std::vector<uint8_t>& payloadData) {
        co_await AsyncSend(payloadData.data(), payloadData.size());
    }

    asio::awaitable<void> Stream::AsyncSendNal(const uint8_t* payload, const size_t size, const uint32_t timestamp, const bool marker) {
        if (!payload || size == 0 || !m_sendSession) co_return;

        if (size <= MAX_PAYLOAD_SIZE) {
            BuildRtpHeader(m_sendBuffer.data(), timestamp, m_sequence.fetch_add(1), marker);
            std::memcpy(m_sendBuffer.data() + sizeof(Header), payload, size);

            int length = static_cast<int>(sizeof(Header) + size);
            if (srtp_protect(m_sendSession, m_sendBuffer.data(), &length) != srtp_err_status_ok) {
                if ((++g_protectFailCount % 100) == 1) {
                    Debug::LogWarning("SRTP protect failed (count={})", g_protectFailCount.load());
                }
                co_return;
            }

            SendNoThrow(m_socket, m_sendBuffer.data(), static_cast<size_t>(length));
            co_return;
        }

        // Micro-burst pacer for multi-packet frames (prevents UDP tail drops on budget phone Wi-Fi TX rings)
        asio::steady_timer pacerTimer(m_context.get_executor());
        size_t packetsInBurst = 0;

        if (m_videoCodec == VideoCodec::H265) {
            if (size < 3) {
                co_return;
            }

            const uint8_t nalHeader0 = payload[0];
            const uint8_t nalHeader1 = payload[1];
            const uint8_t nalType = H265NalType(nalHeader0);
            const uint8_t fuIndicator0 = static_cast<uint8_t>((nalHeader0 & 0x81) | (49 << 1));
            const uint8_t fuIndicator1 = nalHeader1;

            const uint8_t* dataPtr = payload + 2;
            size_t remaining = size - 2;

            while (remaining > 0) {
                const size_t fragmentSize = std::min(remaining, MAX_PAYLOAD_SIZE);
                const bool isFirst = (dataPtr == payload + 2);
                const bool isLast = (remaining <= MAX_PAYLOAD_SIZE);

                uint8_t fuHeader = nalType;
                if (isFirst) fuHeader |= 0x80;
                if (isLast)  fuHeader |= 0x40;

                const bool markerBit = marker && isLast;
                BuildRtpHeader(m_sendBuffer.data(), timestamp, m_sequence.fetch_add(1), markerBit);
                m_sendBuffer[sizeof(Header)] = fuIndicator0;
                m_sendBuffer[sizeof(Header) + 1] = fuIndicator1;
                m_sendBuffer[sizeof(Header) + 2] = fuHeader;
                std::memcpy(m_sendBuffer.data() + sizeof(Header) + 3, dataPtr, fragmentSize);

                int length = static_cast<int>(sizeof(Header) + 3 + fragmentSize);
                if (srtp_protect(m_sendSession, m_sendBuffer.data(), &length) != srtp_err_status_ok) {
                    if ((++g_protectFailCount % 100) == 1) {
                        Debug::LogWarning("SRTP protect failed (count={})", g_protectFailCount.load());
                    }
                    co_return;
                }

                if (!SendNoThrow(m_socket, m_sendBuffer.data(), static_cast<size_t>(length))) {
                    co_return;
                }

                dataPtr += fragmentSize;
                remaining -= fragmentSize;

                if (remaining > 0 && ++packetsInBurst >= PACING_BURST_PACKETS) {
                    packetsInBurst = 0;
                    pacerTimer.expires_after(PACING_DELAY);
                    std::error_code ec;
                    co_await pacerTimer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                    if (ec) co_return;
                }
            }
            co_return;
        }

        const uint8_t nalHeader = payload[0];
        const uint8_t fuIndicator = static_cast<uint8_t>((nalHeader & 0xE0) | 28);
        const uint8_t nalType = H264NalType(nalHeader);

        const uint8_t* dataPtr = payload + 1;
        size_t remaining = size - 1;

        while (remaining > 0) {
            const size_t fragmentSize = std::min(remaining, MAX_PAYLOAD_SIZE);
            const bool isFirst = (dataPtr == payload + 1);
            const bool isLast = (remaining <= MAX_PAYLOAD_SIZE);

            uint8_t fuHeader = nalType;
            if (isFirst) fuHeader |= 0x80;
            if (isLast)  fuHeader |= 0x40;

            const bool markerBit = marker && isLast;
            BuildRtpHeader(m_sendBuffer.data(), timestamp, m_sequence.fetch_add(1), markerBit);
            m_sendBuffer[sizeof(Header)] = fuIndicator;
            m_sendBuffer[sizeof(Header) + 1] = fuHeader;
            std::memcpy(m_sendBuffer.data() + sizeof(Header) + 2, dataPtr, fragmentSize);

            int length = static_cast<int>(sizeof(Header) + 2 + fragmentSize);
            if (srtp_protect(m_sendSession, m_sendBuffer.data(), &length) != srtp_err_status_ok) {
                if ((++g_protectFailCount % 100) == 1) {
                    Debug::LogWarning("SRTP protect failed (count={})", g_protectFailCount.load());
                }
                co_return;
            }

            if (!SendNoThrow(m_socket, m_sendBuffer.data(), static_cast<size_t>(length))) {
                co_return;
            }

            dataPtr += fragmentSize;
            remaining -= fragmentSize;

            if (remaining > 0 && ++packetsInBurst >= PACING_BURST_PACKETS) {
                packetsInBurst = 0;
                pacerTimer.expires_after(PACING_DELAY);
                std::error_code ec;
                co_await pacerTimer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                if (ec) co_return;
            }
        }
    }

    uint32_t Stream::NextTimestamp() {
        return m_timestamp.fetch_add(m_timestampInc);
    }

    bool Stream::ConsumeReceiveLossSignal() {
        return m_receiveLossSignal.exchange(0, std::memory_order_acq_rel) != 0;
    }

    uint32_t Stream::ConsumeReceiveLossCount() {
        return m_receiveLossSignal.exchange(0, std::memory_order_acq_rel);
    }

    asio::awaitable<void> Stream::AsyncReceive(std::vector<uint8_t>& payload) {
        if (m_isReceiving.exchange(true)) {
            Close();
            co_return;
        }

        struct ReceiveGuard {
            std::atomic<bool>& isReceiving;
            ~ReceiveGuard() {
                isReceiving.store(false, std::memory_order_release);
            }
        } guard{m_isReceiving};

        m_stopReceiving.store(false, std::memory_order_release);
        payload.clear();

        while (!m_stopReceiving.load(std::memory_order_acquire)) {
            std::error_code ec;
            const size_t received = co_await m_socket.async_receive(
                asio::buffer(m_recvBuffer),
                asio::redirect_error(asio::use_awaitable, ec)
            );

            if (ec || m_stopReceiving.load(std::memory_order_acquire)) {
                payload.clear();
                break;
            }

            if (ProcessVideoPacket(m_recvBuffer.data(), static_cast<int>(received), payload)) {
                co_return;
            }
        }
    }

    void Stream::SendRaw(const uint8_t* payload, const size_t size) {
        if (!payload || size == 0 || !m_sendSession) return;
        const uint32_t currentTimestamp = m_timestamp.fetch_add(m_timestampInc);

        if (size <= MAX_PAYLOAD_SIZE) {
            BuildRtpHeader(m_sendBuffer.data(), currentTimestamp, m_sequence.fetch_add(1), true);
            std::memcpy(m_sendBuffer.data() + sizeof(Header), payload, size);

            int length = static_cast<int>(sizeof(Header) + size);
            if (srtp_protect(m_sendSession, m_sendBuffer.data(), &length) != srtp_err_status_ok) {
                if ((++g_protectFailCount % 100) == 1) {
                    Debug::LogWarning("SRTP protect failed (count={})", g_protectFailCount.load());
                }
                return;
            }
            SendNoThrow(m_socket, m_sendBuffer.data(), static_cast<size_t>(length));
        } else {
            const uint8_t* dataPtr = payload;
            size_t remaining = size;

            while (remaining > 0) {
                const size_t fragmentSize = std::min(remaining, MAX_PAYLOAD_SIZE);
                const bool isLast = (remaining <= MAX_PAYLOAD_SIZE);

                BuildRtpHeader(m_sendBuffer.data(), currentTimestamp, m_sequence.fetch_add(1), isLast);
                std::memcpy(m_sendBuffer.data() + sizeof(Header), dataPtr, fragmentSize);

                int length = static_cast<int>(sizeof(Header) + fragmentSize);
                if (srtp_protect(m_sendSession, m_sendBuffer.data(), &length) != srtp_err_status_ok) {
                    if ((++g_protectFailCount % 100) == 1) {
                        Debug::LogWarning("SRTP protect failed (count={})", g_protectFailCount.load());
                    }
                    return;
                }

                if (!SendNoThrow(m_socket, m_sendBuffer.data(), static_cast<size_t>(length))) {
                    return;
                }

                dataPtr += fragmentSize;
                remaining -= fragmentSize;
            }
        }
    }

    asio::awaitable<bool> Stream::AsyncReceiveRawPacket(std::vector<uint8_t>& payload, uint16_t& outSeq, uint32_t& outTimestamp) {
        if (m_isReceiving.exchange(true)) {
            Close();
            co_return false;
        }

        struct ReceiveGuard {
            std::atomic<bool>& isReceiving;
            ~ReceiveGuard() {
                isReceiving.store(false, std::memory_order_release);
            }
        } guard{m_isReceiving};

        m_stopReceiving.store(false, std::memory_order_release);
        payload.clear();

        while (!m_stopReceiving.load(std::memory_order_acquire)) {
            std::error_code ec;
            const size_t received = co_await m_socket.async_receive(
                asio::buffer(m_recvBuffer),
                asio::redirect_error(asio::use_awaitable, ec)
            );

            if (ec || m_stopReceiving.load(std::memory_order_acquire)) {
                payload.clear();
                co_return false;
            }

            int length = static_cast<int>(received);
            if (!m_recvSession || srtp_unprotect(m_recvSession, m_recvBuffer.data(), &length) != srtp_err_status_ok) {
                m_receiveLossSignal.fetch_add(1, std::memory_order_relaxed);
                if ((++g_unprotectFailCount % 100) == 1) {
                    Debug::LogWarning("SRTP unprotect failed (count={})", g_unprotectFailCount.load());
                }
                continue;
            }

            if (length <= static_cast<int>(sizeof(Header))) {
                continue;
            }

            const Header* header = reinterpret_cast<const Header*>(m_recvBuffer.data());
            outSeq = boost::endian::big_to_native(header->seq);
            outTimestamp = boost::endian::big_to_native(header->timestamp);
            const uint8_t* rtpPayload = m_recvBuffer.data() + sizeof(Header);
            const size_t rtpPayloadLen = static_cast<size_t>(length) - sizeof(Header);
            if (rtpPayloadLen == 0) {
                continue;
            }

            payload.assign(rtpPayload, rtpPayload + rtpPayloadLen);
            g_rtpReceivedCount.fetch_add(1, std::memory_order_relaxed);
            co_return true;
        }

        co_return false;
    }

    asio::awaitable<void> Stream::AsyncReceiveRaw(std::vector<uint8_t>& payload) {
        uint16_t seq = 0;
        uint32_t ts = 0;
        co_await AsyncReceiveRawPacket(payload, seq, ts);
    }

    void Stream::ConfigureSocketBuffers() {
        std::error_code ec;
        m_socket.set_option(asio::socket_base::send_buffer_size(static_cast<int>(SOCKET_BUFFER_SIZE)), ec);
        ec.clear();
        m_socket.set_option(asio::socket_base::receive_buffer_size(static_cast<int>(SOCKET_BUFFER_SIZE)), ec);
    }

    std::vector<uint8_t> Stream::GenerateKey() {
        constexpr size_t KEY_SIZE = 32;
        std::vector<uint8_t> key(KEY_SIZE);

        if (RAND_bytes(key.data(), static_cast<int>(key.size())) != 1) {
            Debug::LogError("OpenSSL RAND_bytes failed");
            throw std::runtime_error("OpenSSL RAND_bytes failed");
        }

        return key;
    }

    srtp_t Stream::CreateSrtpSession(const std::vector<uint8_t>& key, const uint32_t ssrc, const srtp_ssrc_type_t type) {
        srtp_policy_t policy = {};

        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtp);
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&policy.rtcp);

        policy.ssrc.type = type;
        policy.ssrc.value = ssrc;
        policy.key = const_cast<uint8_t*>(key.data());
        policy.next = nullptr;

        srtp_t session = nullptr;
        if (srtp_create(&session, &policy) != srtp_err_status_ok) {
            Debug::LogError("Failed to create SRTP session");
            return nullptr;
        }

        return session;
    }

    void Stream::BuildRtpHeader(void* dst, const uint32_t timestamp, const uint16_t sequence, const bool marker) const {
        constexpr uint8_t PayloadType = 96;

        Header header{};
        header.v_p_x_cc = 0x80;
        header.m_pt = (marker ? 0x80 : 0x00) | (PayloadType & 0x7F);
        header.seq = boost::endian::native_to_big(sequence);
        header.timestamp = boost::endian::native_to_big(timestamp);
        header.ssrc = boost::endian::native_to_big(m_localSSRC);

        std::memcpy(dst, &header, sizeof(header));
    }
}
