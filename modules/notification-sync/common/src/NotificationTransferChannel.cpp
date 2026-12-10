#include <NotificationTransferChannel.h>
#include <Package.h>

static constexpr size_t MAX_NOTIFICATION_PACKET_SIZE = 32 * 1024 * 1024;
static constexpr size_t NORMAL_BUFFER_SIZE = 1024 * 128;
static constexpr size_t SHRINK_THRESHOLD_BYTES = 1024 * 256;

NotificationTransferChannel::NotificationTransferChannel(const std::shared_ptr<SSLContext_>& sslContext, IOContext& context)
    : m_context(context)
    , m_socket(nullptr)
    , m_sslContext(sslContext)
    , m_readSlotReleasedFlag(context.get_executor())
    , m_writeSlotReleasedFlag(context.get_executor()) {}

void NotificationTransferChannel::ShrinkBufferIfOversized() {
    if (m_buffer.capacity() > SHRINK_THRESHOLD_BYTES) {
        std::vector<uint8_t> fresh;
        fresh.reserve(NORMAL_BUFFER_SIZE);
        m_buffer.swap(fresh);
    }
}

asio::awaitable<void> NotificationTransferChannel::WaitForIoSlot(std::atomic<bool>& flag, AwaitableFlag& releasedFlag) const {
    while (m_connectionState.load() == ConnectionState::CONNECTED) {
        bool expected = false;
        if (flag.compare_exchange_weak(expected, true, std::memory_order_acq_rel)) {
            co_return;
        }
        co_await releasedFlag.WaitFor(std::chrono::milliseconds(250));
    }
}

bool NotificationTransferChannel::IsUsed() const {
    return m_used.load();
}

ConnectionState NotificationTransferChannel::GetConnectionState() const {
    return m_connectionState.load();
}

asio::awaitable<void> NotificationTransferChannel::Connect(TCPEndpoint endpoint) {
    const std::shared_ptr<NotificationTransferChannel> self = shared_from_this();

    try {
        m_connectionState.store(ConnectionState::CONNECTING);
        Debug::Log("Notification transfer channel connecting to {}:{}", endpoint.address().to_string(), endpoint.port());

        co_await CleanupConnection();
        auto socket = std::make_unique<SSLSocket>(m_context, *m_sslContext);

        co_await asio::async_connect(socket->lowest_layer(), std::initializer_list<TCPEndpoint>{endpoint}, asio::use_awaitable);
        ConfigureLowLatencyTcpSocket(socket->lowest_layer());
        co_await socket->async_handshake(SSLStreamBase::client, asio::use_awaitable);

        if (m_connectionState.load() != ConnectionState::CONNECTING) {
            co_await CleanupSSLSocket(socket.get());
            co_return;
        }

        m_socket = std::move(socket);
        m_connectionState.store(ConnectionState::CONNECTED);
        Debug::Log("Notification transfer channel connected");

    } catch (const std::exception& error) {
        Debug::LogError("Notification transfer channel connect failed: {}", error.what());
        asio::co_spawn(m_context, Disconnect(), asio::detached);
    }
}

asio::awaitable<void> NotificationTransferChannel::Seek(AwaitableFlag& flag, uint16_t& port) {
    const std::shared_ptr<NotificationTransferChannel> self = shared_from_this();

    try {
        m_connectionState.store(ConnectionState::CONNECTING);
        co_await CleanupConnection();
        auto socket = std::make_unique<SSLSocket>(m_context, *m_sslContext);
        const std::shared_ptr<TCPAcceptor> acceptor = std::make_shared<TCPAcceptor>(m_context);
        asio::ip::tcp::endpoint endpoint(asio::ip::tcp::v4(), 0);

        {
            std::lock_guard lock(m_acceptorMutex);
            m_acceptor = acceptor;
        }

        acceptor->open(endpoint.protocol());
        acceptor->set_option(asio::socket_base::reuse_address(true));
        acceptor->bind(endpoint);
        acceptor->listen();

        port = acceptor->local_endpoint().port();
        flag.Signal();
        Debug::Log("Notification transfer channel listening on port {}", port);

        co_await acceptor->async_accept(socket->lowest_layer(), asio::use_awaitable);
        ConfigureLowLatencyTcpSocket(socket->lowest_layer());
        co_await socket->async_handshake(SSLStreamBase::server, asio::use_awaitable);

        {
            std::lock_guard lock(m_acceptorMutex);
            if (m_acceptor == acceptor) {
                m_acceptor.reset();
            }
        }

        if (m_connectionState.load() != ConnectionState::CONNECTING) {
            co_await CleanupSSLSocket(socket.get());
            co_return;
        }

        m_socket = std::move(socket);
        m_connectionState.store(ConnectionState::CONNECTED);
        Debug::Log("Notification transfer channel connected");

    } catch (const std::exception& error) {
        std::lock_guard lock(m_acceptorMutex);
        m_acceptor.reset();
        Debug::LogError("Notification transfer channel seek failed: {}", error.what());
        asio::co_spawn(m_context, Disconnect(), asio::detached);
    }
}

asio::awaitable<void> NotificationTransferChannel::Disconnect() {
    const std::shared_ptr<NotificationTransferChannel> self = shared_from_this();

    if (m_connectionState.load() == ConnectionState::DISCONNECTED || m_connectionState.load() == ConnectionState::DISCONNECTING) {
        co_return;
    }

    m_connectionState.store(ConnectionState::DISCONNECTING);
    m_readSlotReleasedFlag.Signal();
    m_writeSlotReleasedFlag.Signal();

    std::shared_ptr<TCPAcceptor> acceptor;
    {
        std::lock_guard lock(m_acceptorMutex);
        acceptor = std::move(m_acceptor);
    }

    if (acceptor) {
        std::error_code ec;
        acceptor->cancel(ec);
        ec.clear();
        acceptor->close(ec);
    }

    co_await CleanupConnection();
    m_connectionState.store(ConnectionState::DISCONNECTED);
    m_readSlotReleasedFlag.Signal();
    m_writeSlotReleasedFlag.Signal();
    Debug::Log("Notification transfer channel disconnected");
}

asio::awaitable<void> NotificationTransferChannel::CleanupConnection() {
    const std::shared_ptr<NotificationTransferChannel> self = shared_from_this();
    co_await CleanupSSLSocket(m_socket.get());
    m_socket.reset();
    m_buffer.clear();
    m_buffer.shrink_to_fit();
}

asio::awaitable<bool> NotificationTransferChannel::Send(const NotificationPacket& data) {
    const std::shared_ptr<NotificationTransferChannel> self = shared_from_this();
    bool slotAcquired = false;
    try {
        if (!m_socket || m_connectionState.load() != ConnectionState::CONNECTED) {
            Debug::LogWarning("Notification transfer channel send requested while disconnected");
            co_return false;
        }

        co_await WaitForIoSlot(m_writeInProgress, m_writeSlotReleasedFlag);
        if (m_connectionState.load() != ConnectionState::CONNECTED) {
            m_writeInProgress.store(false, std::memory_order_release);
            m_writeSlotReleasedFlag.Signal();
            co_return false;
        }
        slotAcquired = true;

        // Single contiguous [size_t length][payload] write halves TLS records
        const size_t payloadSize = data.GetSerializedSize();
        const size_t totalSize = sizeof(size_t) + payloadSize;
        if (m_buffer.size() < totalSize) {
            m_buffer.resize(totalSize);
        }

        size_t offset = 0;
        SerializeObject(payloadSize, m_buffer, offset);
        data.Serialize(m_buffer, offset);

        const asio::const_buffer buffer(m_buffer.data(), totalSize);
        co_await asio::async_write(*m_socket, buffer, asio::use_awaitable);

        ShrinkBufferIfOversized();
        m_writeInProgress.store(false, std::memory_order_release);
        m_writeSlotReleasedFlag.Signal();

    } catch (const std::exception& error) {
        Debug::LogError("Notification transfer channel send failed: {}", error.what());
        if (slotAcquired) {
            m_writeInProgress.store(false, std::memory_order_release);
            m_writeSlotReleasedFlag.Signal();
        }
        asio::co_spawn(m_context, Disconnect(), asio::detached);
        co_return false;
    }

    co_return true;
}

asio::awaitable<std::optional<NotificationPacket>> NotificationTransferChannel::Receive() {
    const std::shared_ptr<NotificationTransferChannel> self = shared_from_this();
    NotificationPacket data;
    bool slotAcquired = false;

    try {
        if (!m_socket || m_connectionState.load() != ConnectionState::CONNECTED) {
            Debug::LogWarning("Notification transfer channel receive requested while disconnected");
            co_return std::nullopt;
        }

        co_await WaitForIoSlot(m_readInProgress, m_readSlotReleasedFlag);
        if (m_connectionState.load() != ConnectionState::CONNECTED) {
            m_readInProgress.store(false, std::memory_order_release);
            m_readSlotReleasedFlag.Signal();
            co_return std::nullopt;
        }
        slotAcquired = true;

        size_t payloadSize = 0;
        std::vector<uint8_t> headerBuffer(sizeof(size_t));

        {
            const asio::mutable_buffer buffer(headerBuffer.data(), headerBuffer.size());
            co_await asio::async_read(*m_socket, buffer, asio::use_awaitable);
        }

        size_t offset = 0;
        DeserializeObject(payloadSize, headerBuffer, offset);

        if (payloadSize > MAX_NOTIFICATION_PACKET_SIZE) {
            Debug::LogError("Notification packet too large: {} bytes", payloadSize);
            m_readInProgress.store(false, std::memory_order_release);
            m_readSlotReleasedFlag.Signal();
            asio::co_spawn(m_context, Disconnect(), asio::detached);
            co_return std::nullopt;
        }

        if (m_buffer.size() < payloadSize) {
            m_buffer.resize(payloadSize);
        }

        if (payloadSize > 0) {
            const asio::mutable_buffer buffer(m_buffer.data(), payloadSize);
            co_await asio::async_read(*m_socket, buffer, asio::use_awaitable);
        }

        offset = 0;
        data.Deserialize(m_buffer, offset);
        ShrinkBufferIfOversized();
        m_readInProgress.store(false, std::memory_order_release);
        m_readSlotReleasedFlag.Signal();

    } catch (const std::exception& error) {
        Debug::LogError("Notification transfer channel receive failed: {}", error.what());
        if (slotAcquired) {
            m_readInProgress.store(false, std::memory_order_release);
            m_readSlotReleasedFlag.Signal();
        }
        asio::co_spawn(m_context, Disconnect(), asio::detached);
        co_return std::nullopt;
    }

    co_return data;
}
