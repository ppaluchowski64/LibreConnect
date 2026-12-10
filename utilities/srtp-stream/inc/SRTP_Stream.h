#ifndef SRTP_STREAM_H
#define SRTP_STREAM_H

#include <array>
#include <atomic>
#include <cstdint>
#include <asio.hpp>
#include <asio/awaitable.hpp>
#include <coroutine>
#include <srtp2/srtp.h>
#include <AsioCommon.h>

namespace SRTP {
    enum class VideoCodec : uint8_t {
        H264 = 0,
        H265 = 1
    };

    struct Header {
        uint8_t v_p_x_cc;
        uint8_t m_pt;
        uint16_t seq;
        uint32_t timestamp;
        uint32_t ssrc;
    };

    class Stream final {
    public:
        static constexpr size_t MAX_PAYLOAD_SIZE = 1180;
        static constexpr size_t RECV_PACKET_CAPACITY = 1600;
        static constexpr size_t REORDER_RING_SIZE = 256; // Power of 2

        Stream() = delete;
        Stream(const Stream&) = delete;
        Stream& operator=(const Stream&) = delete;

        Stream(
            IOContext& context,
            const std::vector<uint8_t>& localKey,
            const std::vector<uint8_t>& remoteKey,
            uint32_t framerate,
            VideoCodec codec = VideoCodec::H264
        );
        ~Stream();

        void Bind(const UDPEndpoint& endpoint);
        void Bind(UDPEndpoint&& endpoint);
        UDPEndpoint Bind();
        void Close();

        void Receive(std::vector<uint8_t>& payload);
        void Send(const std::vector<uint8_t>& payloadData);
        void Send(const uint8_t* payload, size_t size);

        asio::awaitable<void> AsyncReceive(std::vector<uint8_t>& payload);
        asio::awaitable<void> AsyncSend(const std::vector<uint8_t>& payloadData);
        asio::awaitable<void> AsyncSend(const uint8_t* payload, size_t size);
        asio::awaitable<void> AsyncSendNal(const uint8_t* payload, size_t size, uint32_t timestamp, bool marker);
        void SendRaw(const uint8_t* payload, size_t size);
        asio::awaitable<void> AsyncReceiveRaw(std::vector<uint8_t>& payload);
        asio::awaitable<bool> AsyncReceiveRawPacket(std::vector<uint8_t>& payload, uint16_t& outSeq, uint32_t& outTimestamp);

        bool ConsumeReceiveLossSignal();
        uint32_t ConsumeReceiveLossCount();

        uint32_t NextTimestamp();

        static std::vector<uint8_t> GenerateKey();

    private:
        struct ReorderSlot {
            bool occupied{false};
            bool marker{false};
            bool isStart{false};
            uint16_t seq{0};
            uint32_t timestamp{0};
            uint16_t length{0};
            std::array<uint8_t, RECV_PACKET_CAPACITY> data{};
        };

        void BuildRtpHeader(void* dst, uint32_t timestamp, uint16_t sequence, bool marker) const;
        void ConfigureSocketBuffers();
        void ResetReassemblyState();
        bool ProcessVideoPacket(const uint8_t* packetData, int length, std::vector<uint8_t>& outPayload);
        static srtp_t CreateSrtpSession(const std::vector<uint8_t>& key, uint32_t ssrc, srtp_ssrc_type_t type);

        UDPSocket m_socket;
        IOContext& m_context;

        srtp_t m_sendSession{nullptr};
        srtp_t m_recvSession{nullptr};

        uint32_t m_localSSRC{0};
        uint32_t m_remoteSSRC{0};
        uint32_t m_timestampInc{3000};

        std::array<uint8_t, RECV_PACKET_CAPACITY> m_recvBuffer{};
        std::array<uint8_t, sizeof(Header) + 3 + MAX_PAYLOAD_SIZE + 32> m_sendBuffer{};

        // Pre-allocated zero-allocation video reassembly state
        std::unique_ptr<std::array<ReorderSlot, REORDER_RING_SIZE>> m_reorderRing;
        bool m_frameActive{false};
        bool m_markerSeen{false};
        bool m_startSeen{false};
        uint16_t m_expectedSeq{0};
        uint16_t m_markerSeq{0};
        uint32_t m_frameTimestamp{0};
        size_t m_bufferedCount{0};

        std::atomic<uint16_t> m_sequence{0};
        std::atomic<uint32_t> m_timestamp{0};
        std::atomic<uint32_t> m_receiveLossSignal{0};

        std::atomic<bool> m_isReceiving{false};
        std::atomic<bool> m_stopReceiving{false};
        VideoCodec m_videoCodec{VideoCodec::H264};
    };
}

#endif //SRTP_STREAM_H
