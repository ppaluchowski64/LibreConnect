#include <CryptographicIdentityManager.h>
#include <nlohmann/json.hpp>

#include <ThreadPool.h>
#include <ConnectionManager.h>
#include <Events.h>
#include <PrimaryConnection.h>
#include <asio/buffer.hpp>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

static constexpr int64_t HEARTBEAT_IDLE_INTERVAL_MS = 8000;
static constexpr int64_t HEARTBEAT_CHECK_INTERVAL_MS = 5000;
static constexpr int64_t HEARTBEAT_TIMEOUT_MS = 30000;
static constexpr size_t COALESCE_TLS_RECORD_MAX = 16384;

class ConnectionManager;

namespace {
bool VerifyPairingPeerFingerprint(SSLSocket* socket, const InitialConnectionData& data) {
    if (data.initialConnectionMode != InitialConnectionMode::PAIR_AND_CONNECT) {
        return true;
    }

    if (socket == nullptr) {
        Debug::LogError("PrimaryConnection: Pairing fingerprint verification failed because TLS socket is null");
        return false;
    }

    const std::string expectedFingerprint = data.deviceInfo.certificateFingerprint;
    if (expectedFingerprint.empty()) {
        Debug::LogError("PrimaryConnection: Pairing fingerprint verification failed because expected fingerprint is empty");
        return false;
    }

    const std::string peerFingerprint = CryptographicIdentityManager::GetPeerCertificateFingerprint(socket);
    if (peerFingerprint.empty()) {
        Debug::LogError("PrimaryConnection: Pairing fingerprint verification failed because peer certificate is missing");
        return false;
    }

    if (peerFingerprint != expectedFingerprint) {
        Debug::LogError(
            "PrimaryConnection: Pairing fingerprint mismatch. Expected {}, got {}",
            expectedFingerprint,
            peerFingerprint
        );
        return false;
    }

    Debug::Log("PrimaryConnection: Pairing fingerprint verification succeeded");
    return true;
}
}

int64_t PrimaryConnection::MonotonicNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()
    ).count();
}

PrimaryConnection::PrimaryConnection()
    : m_context(ThreadPool::GetContext()), m_strand(asio::make_strand(m_context)), m_sslContext(nullptr), m_socket(nullptr),
      m_sendFlag(m_context.get_executor()), m_receiveFlag(std::make_shared<AwaitableFlag>(m_context.get_executor())) {
}

std::shared_ptr<PrimaryConnection> PrimaryConnection::Create() {
    return std::make_shared<PrimaryConnection>();
}

void PrimaryConnection::EnqueueOutbound(std::unique_ptr<Package<PC_PackageType>> package, const PC_PackageType type) {
    if (!package) {
        return;
    }

    const size_t frameSize = package->GetFrameSize();
    if (package->GetHeaderCopy().size > MAX_PACKAGE_SIZE) {
        Debug::LogError(
            "PrimaryConnection: Refusing to send oversized package type {} ({} bytes > {} max)",
            static_cast<int>(type),
            package->GetHeaderCopy().size,
            MAX_PACKAGE_SIZE
        );
        return;
    }

    const uint64_t queued = m_outboundQueuedBytes.fetch_add(frameSize, std::memory_order_acq_rel) + frameSize;
    if (queued > MAX_OUTBOUND_QUEUED_BYTES && type != PC_PackageType::HEARTBEAT) {
        m_outboundQueuedBytes.fetch_sub(frameSize, std::memory_order_acq_rel);
        Debug::LogWarning(
            "PrimaryConnection: Outbound queue full ({} bytes), dropping package type {}",
            queued,
            static_cast<int>(type)
        );
        return;
    }

    m_packageOut.enqueue(std::move(package));
    m_sendFlag.Signal();
}

void PrimaryConnection::Connect(const std::shared_ptr<SSLContext_>& sslContext, const InitialConnectionData& data) {
    asio::co_spawn(m_strand, CoConnect(sslContext, data), asio::detached);
}

void PrimaryConnection::Seek(const std::shared_ptr<SSLContext_>& sslContext, const InitialConnectionData& data, std::function<void(TCPEndpoint)>&& callback) {
    asio::co_spawn(m_strand, CoSeek(sslContext, data, std::move(callback)), asio::detached);
}

void PrimaryConnection::Disconnect(const std::error_code errorCode, const bool callConnectionManagerDisconnect) {
    asio::co_spawn(m_strand, CoDisconnect(errorCode, callConnectionManagerDisconnect), asio::detached);
}

std::optional<std::unique_ptr<Package<PC_PackageType>>> PrimaryConnection::GetPackage() {
    if (std::unique_ptr<Package<PC_PackageType>> package; m_packageIn.try_dequeue(package)) {
        m_inboundQueuedBytes.fetch_sub(package->GetHeaderCopy().size, std::memory_order_relaxed);
        return std::move(package);
    }

    return std::nullopt;
}

std::shared_ptr<AwaitableFlag> PrimaryConnection::GetReceiveFlag() const {
    return m_receiveFlag;
}

IPAddress PrimaryConnection::GetPeerAddress() const {
    std::lock_guard<std::mutex> lock(m_peerDataMutex);
    return m_peerAddress;
}

uuid PrimaryConnection::GetPeerUUID() {
    std::lock_guard<std::mutex> lock(m_peerDataMutex);
    if (!m_peerData.has_value()) {
        return {};
    }

    return m_peerData.value().deviceID;
}

bool PrimaryConnection::HasPendingPackages() const {
    return m_packageIn.size_approx() > 0;
}

void PrimaryConnection::MarkHeartbeatReceived() {
    m_lastReceiveMs.store(MonotonicNowMs(), std::memory_order_relaxed);
}

ConnectionState PrimaryConnection::GetConnectionState() const {
    return m_connectionState.load(std::memory_order_acquire);
}

std::string PrimaryConnection::GetPeerDeviceName() {
    std::lock_guard<std::mutex> lock(m_peerDataMutex);
    if (!m_peerData.has_value()) {
        return {};
    }

    return m_peerData.value().deviceName;
}

asio::awaitable<void> PrimaryConnection::CoConnect(const std::shared_ptr<SSLContext_> sslContext, const InitialConnectionData data) {
    const std::shared_ptr<PrimaryConnection> self = shared_from_this();
    const uint64_t generation = ++m_connectionGeneration;
    m_sslContext = sslContext;
    m_disconnectedEventSent.store(false);
    m_connectionState.store(ConnectionState::CONNECTING, std::memory_order_release);

    try {
        TCPEndpoint endpoint(asio::ip::make_address_v4(data.deviceInfo.deviceAddress), data.deviceInfo.deviceAddressPort);

        Debug::Log("PrimaryConnection: Attempting to connect to {}:{}", endpoint.address().to_string(), endpoint.port());

        co_await CoCleanupConnection();
        if (generation != m_connectionGeneration.load()) co_return;
        const std::shared_ptr<SSLSocket> socket = std::make_shared<SSLSocket>(m_context, *m_sslContext);
        m_socket = socket;

        co_await asio::async_connect(socket->lowest_layer(), std::initializer_list<TCPEndpoint>{endpoint}, asio::use_awaitable);
        ConfigureLowLatencyTcpSocket(socket->lowest_layer());

        Debug::Log("PrimaryConnection: TCP Connection established. Starting SSL handshake...");
        co_await socket->async_handshake(SSLStreamBase::client, asio::use_awaitable);
        if (generation != m_connectionGeneration.load()) co_return;

        if (!VerifyPairingPeerFingerprint(socket.get(), data)) {
            throw std::system_error(
                std::make_error_code(std::errc::permission_denied),
                "PAIR_AND_CONNECT peer fingerprint verification failed"
            );
        }

        const TCPEndpoint remoteEndpoint = socket->lowest_layer().remote_endpoint();
        Debug::Log("PrimaryConnection: Accepted TLS primary connection to {}:{}", remoteEndpoint.address().to_string(), remoteEndpoint.port());

        {
            std::lock_guard<std::mutex> lock(m_peerDataMutex);
            m_peerData.emplace(data.deviceInfo);
            m_peerAddress = remoteEndpoint.address();
        }

        const int64_t nowMs = MonotonicNowMs();
        m_lastSendMs.store(nowMs, std::memory_order_relaxed);
        m_lastReceiveMs.store(nowMs, std::memory_order_relaxed);
        m_connectionState.store(ConnectionState::CONNECTED, std::memory_order_release);

#if defined(DESKTOP_DEVICE)
        ConnectionManager::GetDaemonClient(true)->ConnectedSignal(data.deviceInfo.deviceID);
#endif

        asio::co_spawn(m_strand, CoSend(generation, socket), asio::detached);
        asio::co_spawn(m_strand, CoReceive(generation, socket), asio::detached);
        asio::co_spawn(m_strand, CoSendHeartbeat(generation), asio::detached);
        asio::co_spawn(m_strand, CoHeartbeatMonitor(generation), asio::detached);

        const std::unique_ptr<QEvent> event = std::make_unique<ConnectedEvent>(EventResult::SUCCESS);
        ConnectionManager::SendEvent(event);

        if (data.initialConnectionMode != InitialConnectionMode::CONNECTION_WITHOUT_PAIR) {
            SavePairData(data);
        }

        if (data.initialConnectionMode == InitialConnectionMode::PAIR_AND_CONNECT) {
            SaveCertificate(data);
        }

    } catch (std::system_error& error) {
        if (generation != m_connectionGeneration.load()) co_return;
        Debug::Log("PrimaryConnection: Connection failed: {} (code: {})", error.what(), error.code().value());
        HandleAsioError(error.code());
        Disconnect(error.code());
        const std::unique_ptr<QEvent> event = std::make_unique<ConnectedEvent>(EventResult::FAILURE);
        ConnectionManager::SendEvent(event);
    }
}

asio::awaitable<void> PrimaryConnection::CoSeek(const std::shared_ptr<SSLContext_> sslContext, InitialConnectionData data, std::function<void(TCPEndpoint)> callback) {
    const std::shared_ptr<PrimaryConnection> self = shared_from_this();
    const uint64_t generation = ++m_connectionGeneration;
    m_sslContext = sslContext;
    m_disconnectedEventSent.store(false);
    m_connectionState.store(ConnectionState::CONNECTING, std::memory_order_release);

    try {
        co_await CoCleanupConnection();
        if (generation != m_connectionGeneration.load()) co_return;
        const std::shared_ptr<SSLSocket> socket = std::make_shared<SSLSocket>(m_context, *m_sslContext);
        m_socket = socket;

        const std::shared_ptr<TCPAcceptor> acceptor = std::make_shared<TCPAcceptor>(m_context);
        m_acceptor = acceptor;
        TCPEndpoint listenEndpoint(asio::ip::tcp::v4(), 0);
        acceptor->open(listenEndpoint.protocol());
        acceptor->set_option(asio::socket_base::reuse_address(true));
        acceptor->bind(listenEndpoint);
        acceptor->listen();

        listenEndpoint = acceptor->local_endpoint();
        Debug::Log("PrimaryConnection: Seeking connection: Listening on port {}", listenEndpoint.port());

        asio::post(
            m_context,
            [cb = std::move(callback), listenEndpoint]() mutable {
                if (cb) {
                    cb(listenEndpoint);
                }
            }
        );

        co_await acceptor->async_accept(socket->lowest_layer(), asio::use_awaitable);
        ConfigureLowLatencyTcpSocket(socket->lowest_layer());
        Debug::Log("PrimaryConnection: Incoming connection accepted. Starting SSL handshake as server...");

        co_await socket->async_handshake(SSLStreamBase::server, asio::use_awaitable);
        if (generation != m_connectionGeneration.load()) co_return;

        if (!VerifyPairingPeerFingerprint(socket.get(), data)) {
            throw std::system_error(
                std::make_error_code(std::errc::permission_denied),
                "PAIR_AND_CONNECT peer fingerprint verification failed"
            );
        }

        const TCPEndpoint remoteEndpoint = socket->lowest_layer().remote_endpoint();
        Debug::Log("PrimaryConnection: Accepted TLS primary connection to {}:{}", remoteEndpoint.address().to_string(), remoteEndpoint.port());

        {
            std::lock_guard<std::mutex> lock(m_peerDataMutex);
            m_peerData.emplace(data.deviceInfo);
            m_peerAddress = remoteEndpoint.address();
        }

        const int64_t nowMs = MonotonicNowMs();
        m_lastSendMs.store(nowMs, std::memory_order_relaxed);
        m_lastReceiveMs.store(nowMs, std::memory_order_relaxed);
        m_connectionState.store(ConnectionState::CONNECTED, std::memory_order_release);

#if defined(DESKTOP_DEVICE)
        ConnectionManager::GetDaemonClient(true)->ConnectedSignal(data.deviceInfo.deviceID);
#endif
        asio::co_spawn(m_strand, CoSend(generation, socket), asio::detached);
        asio::co_spawn(m_strand, CoReceive(generation, socket), asio::detached);
        asio::co_spawn(m_strand, CoSendHeartbeat(generation), asio::detached);
        asio::co_spawn(m_strand, CoHeartbeatMonitor(generation), asio::detached);

        const std::unique_ptr<QEvent> event = std::make_unique<ConnectedEvent>(EventResult::SUCCESS);
        ConnectionManager::SendEvent(event);

        if (data.initialConnectionMode != InitialConnectionMode::CONNECTION_WITHOUT_PAIR) {
            SavePairData(data);
        }

        if (data.initialConnectionMode == InitialConnectionMode::PAIR_AND_CONNECT) {
            SaveCertificate(data);
        }

    } catch (std::system_error& error) {
        if (generation != m_connectionGeneration.load()) co_return;
        Debug::Log("PrimaryConnection: Seek failed: {} (code: {})", error.what(), error.code().value());
        HandleAsioError(error.code());
        Disconnect(error.code());
        const std::unique_ptr<QEvent> event = std::make_unique<ConnectedEvent>(EventResult::FAILURE);
        ConnectionManager::SendEvent(event);
    }
}

asio::awaitable<void> PrimaryConnection::CoDisconnect(const std::error_code errorCode, const bool callConnectionManagerDisconnect) {
    const std::shared_ptr<PrimaryConnection> self = shared_from_this();

    if (m_connectionState == ConnectionState::DISCONNECTED || m_connectionState == ConnectionState::DISCONNECTING) {
        co_return;
    }

    Debug::Log("PrimaryConnection: Disconnecting primary connection. Reason: {} (code: {})", errorCode.message(), errorCode.value());

    m_connectionState.store(ConnectionState::DISCONNECTING, std::memory_order_release);
    ++m_connectionGeneration;
    m_sendFlag.Signal();
    m_receiveFlag->Signal();
    ConnectionManager::CancelPendingRequests();

    co_await CoCleanupConnection();
    ClearQueuedPackages();
    m_connectionState.store(ConnectionState::DISCONNECTED, std::memory_order_release);

#if defined(DESKTOP_DEVICE)
    const std::shared_ptr<DaemonClient> daemonClient = ConnectionManager::GetDaemonClient(false);
    if (daemonClient) {
        daemonClient->ConnectedSignal(uuid{});
    }
#endif

    {
        std::lock_guard<std::mutex> lock(m_peerDataMutex);
        m_peerData.reset();
        m_peerAddress = IPAddress{};
    }

    Debug::Log("PrimaryConnection: Disconnected TLS primary connection successfully.");

    if (callConnectionManagerDisconnect && !m_disconnectedEventSent.exchange(true)) {
        const std::unique_ptr<QEvent> event = std::make_unique<DisconnectedEvent>(errorCode);
        ConnectionManager::SendEvent(event);
    }
}

asio::awaitable<void> PrimaryConnection::CoCleanupConnection() {
    const std::shared_ptr<PrimaryConnection> self = shared_from_this();
    if (m_acceptor) {
        std::error_code errorCode;
        m_acceptor->close(errorCode);
        m_acceptor.reset();
    }
    co_await CleanupSSLSocket(m_socket.get());
    m_socket.reset();
}

asio::awaitable<void> PrimaryConnection::CoSend(const uint64_t generation, const std::shared_ptr<SSLSocket> socket) {
    try {
        const std::shared_ptr<PrimaryConnection> self = shared_from_this();
        moodycamel::ConsumerToken token(m_packageOut);
        std::vector<uint8_t> coalesceBuffer;
        coalesceBuffer.reserve(COALESCE_TLS_RECORD_MAX);

        Debug::Log("PrimaryConnection: Starting CoSend loop.");

        while (m_connectionState.load(std::memory_order_acquire) == ConnectionState::CONNECTED &&
               generation == m_connectionGeneration.load()) {
            co_await m_sendFlag.Wait();

            while (m_connectionState.load(std::memory_order_acquire) == ConnectionState::CONNECTED &&
                   generation == m_connectionGeneration.load()) {
                std::unique_ptr<Package<PC_PackageType>> firstPkg;
                if (!m_packageOut.try_dequeue(token, firstPkg)) {
                    break;
                }

                const size_t firstSize = firstPkg->GetFrameSize();
                m_outboundQueuedBytes.fetch_sub(firstSize, std::memory_order_relaxed);

                // If another package is waiting and both fit inside a single 16KB TLS record, coalesce into one SSL_write.
                std::unique_ptr<Package<PC_PackageType>> secondPkg;
                if (firstSize < COALESCE_TLS_RECORD_MAX && m_packageOut.try_dequeue(token, secondPkg)) {
                    const size_t secondSize = secondPkg->GetFrameSize();
                    m_outboundQueuedBytes.fetch_sub(secondSize, std::memory_order_relaxed);

                    if (firstSize + secondSize <= COALESCE_TLS_RECORD_MAX) {
                        coalesceBuffer.clear();
                        coalesceBuffer.insert(coalesceBuffer.end(), firstPkg->GetRawFrame(), firstPkg->GetRawFrame() + firstSize);
                        coalesceBuffer.insert(coalesceBuffer.end(), secondPkg->GetRawFrame(), secondPkg->GetRawFrame() + secondSize);

                        std::unique_ptr<Package<PC_PackageType>> overflowPkg;
                        while (coalesceBuffer.size() < COALESCE_TLS_RECORD_MAX) {
                            std::unique_ptr<Package<PC_PackageType>> nextPkg;
                            if (!m_packageOut.try_dequeue(token, nextPkg)) {
                                break;
                            }
                            const size_t nextSize = nextPkg->GetFrameSize();
                            m_outboundQueuedBytes.fetch_sub(nextSize, std::memory_order_relaxed);
                            if (coalesceBuffer.size() + nextSize <= COALESCE_TLS_RECORD_MAX) {
                                coalesceBuffer.insert(coalesceBuffer.end(), nextPkg->GetRawFrame(), nextPkg->GetRawFrame() + nextSize);
                            } else {
                                overflowPkg = std::move(nextPkg);
                                break;
                            }
                        }

                        co_await asio::async_write(*socket, asio::buffer(coalesceBuffer), asio::use_awaitable);
                        m_lastSendMs.store(MonotonicNowMs(), std::memory_order_relaxed);

                        if (overflowPkg) {
                            co_await asio::async_write(
                                *socket,
                                asio::const_buffer(overflowPkg->GetRawFrame(), overflowPkg->GetFrameSize()),
                                asio::use_awaitable
                            );
                            m_lastSendMs.store(MonotonicNowMs(), std::memory_order_relaxed);
                        }
                    } else {
                        co_await asio::async_write(
                            *socket,
                            asio::const_buffer(firstPkg->GetRawFrame(), firstSize),
                            asio::use_awaitable
                        );
                        m_lastSendMs.store(MonotonicNowMs(), std::memory_order_relaxed);

                        co_await asio::async_write(
                            *socket,
                            asio::const_buffer(secondPkg->GetRawFrame(), secondSize),
                            asio::use_awaitable
                        );
                        m_lastSendMs.store(MonotonicNowMs(), std::memory_order_relaxed);
                    }
                } else {
                    // Single contiguous [header][body] write -> 1 TLS record, zero copy.
                    co_await asio::async_write(
                        *socket,
                        asio::const_buffer(firstPkg->GetRawFrame(), firstSize),
                        asio::use_awaitable
                    );
                    m_lastSendMs.store(MonotonicNowMs(), std::memory_order_relaxed);
                }
            }
        }
    } catch (std::system_error& error) {
        if (error.code() != asio::error::operation_aborted) {
            Debug::Log("PrimaryConnection: CoSend error: {}", error.what());
        }
        HandleAsioError(error.code());
        if (generation == m_connectionGeneration.load()) {
            Disconnect(error.code());
        }
    }
}

asio::awaitable<void> PrimaryConnection::CoReceive(const uint64_t generation, const std::shared_ptr<SSLSocket> socket) {
    try {
        const std::shared_ptr<PrimaryConnection> self = shared_from_this();
        moodycamel::ProducerToken token(m_packageIn);
        std::vector<uint8_t> headerBuffer(PackageHeader::GetSerializedSize());
        PackageHeader header{};

        Debug::Log("PrimaryConnection: Starting CoReceive loop.");

        while (m_connectionState.load(std::memory_order_acquire) == ConnectionState::CONNECTED &&
               generation == m_connectionGeneration.load()) {
            asio::mutable_buffer headerMutableBuffer(headerBuffer.data(), headerBuffer.size());
            co_await asio::async_read(*socket, headerMutableBuffer, asio::use_awaitable);

            size_t offset = 0;
            header.Deserialize(headerBuffer, offset);

            if (m_connectionState.load(std::memory_order_acquire) != ConnectionState::CONNECTED ||
                generation != m_connectionGeneration.load()) break;

            m_lastReceiveMs.store(MonotonicNowMs(), std::memory_order_relaxed);

            if (header.size > MAX_PACKAGE_SIZE) {
                Debug::LogError("Package over the limit {} bytes", header.size);
                Disconnect(std::make_error_code(std::errc::message_size));
                co_return;
            }

            if (header.type == static_cast<uint16_t>(PC_PackageType::HEARTBEAT) && header.size == 0) {
                continue;
            }

            std::unique_ptr<Package<PC_PackageType>> package = std::make_unique<Package<PC_PackageType>>(header);
            if (header.size > 0) {
                asio::mutable_buffer packageBuffer(package->GetRawBody(), header.size);
                co_await asio::async_read(*socket, packageBuffer, asio::use_awaitable);
                m_lastReceiveMs.store(MonotonicNowMs(), std::memory_order_relaxed);
            }

            if (m_connectionState.load(std::memory_order_acquire) != ConnectionState::CONNECTED ||
                generation != m_connectionGeneration.load()) break;

            if (header.type == static_cast<uint16_t>(PC_PackageType::HEARTBEAT)) {
                continue;
            }

            const uint64_t queuedBytes = m_inboundQueuedBytes.fetch_add(header.size, std::memory_order_acq_rel) + header.size;
            if (queuedBytes > MAX_INBOUND_QUEUED_BYTES) {
                Debug::LogError("Queued packages size over the limit: {} bytes", queuedBytes);
                Disconnect(std::make_error_code(std::errc::message_size));
                co_return;
            }

            m_packageIn.enqueue(token, std::move(package));
            m_receiveFlag->Signal();
        }
    } catch (std::system_error& error) {
        if (error.code() != asio::error::operation_aborted && error.code() != asio::error::eof) {
            Debug::Log("PrimaryConnection: CoReceive error: {}", error.what());
        }
        HandleAsioError(error.code());
        if (generation == m_connectionGeneration.load()) {
            Disconnect(error.code());
        }
    }
}

asio::awaitable<void> PrimaryConnection::CoSendHeartbeat(const uint64_t generation) {
    try {
        asio::steady_timer timer(m_context.get_executor());

        int64_t nextWaitMs = HEARTBEAT_IDLE_INTERVAL_MS;
        while (m_connectionState.load(std::memory_order_acquire) == ConnectionState::CONNECTED &&
               generation == m_connectionGeneration.load()) {
            timer.expires_after(std::chrono::milliseconds(nextWaitMs));
            co_await timer.async_wait(asio::use_awaitable);

            if (generation != m_connectionGeneration.load() ||
                m_connectionState.load(std::memory_order_acquire) != ConnectionState::CONNECTED) {
                co_return;
            }

            const int64_t idleMs = MonotonicNowMs() - m_lastSendMs.load(std::memory_order_relaxed);
            if (idleMs >= HEARTBEAT_IDLE_INTERVAL_MS - 500) {
                Send(PC_PackageType::HEARTBEAT);
                nextWaitMs = HEARTBEAT_IDLE_INTERVAL_MS;
            } else {
                nextWaitMs = std::max<int64_t>(500, HEARTBEAT_IDLE_INTERVAL_MS - idleMs);
            }
        }

    } catch (std::system_error& error) {
        if (error.code() != asio::error::operation_aborted && error.code() != asio::error::eof) {
            Debug::Log("PrimaryConnection: CoSendHeartbeat error: {}", error.what());
        }
        HandleAsioError(error.code());
        if (generation == m_connectionGeneration.load()) {
            Disconnect(error.code());
        }
    }
}

asio::awaitable<void> PrimaryConnection::CoHeartbeatMonitor(const uint64_t generation) {
    try {
        asio::steady_timer timer(m_context.get_executor());

        while (m_connectionState.load(std::memory_order_acquire) == ConnectionState::CONNECTED &&
               generation == m_connectionGeneration.load()) {
            timer.expires_after(std::chrono::milliseconds(HEARTBEAT_CHECK_INTERVAL_MS));
            co_await timer.async_wait(asio::use_awaitable);

            if (generation != m_connectionGeneration.load() ||
                m_connectionState.load(std::memory_order_acquire) != ConnectionState::CONNECTED) {
                co_return;
            }

            const int64_t silentMs = MonotonicNowMs() - m_lastReceiveMs.load(std::memory_order_relaxed);
            if (silentMs >= HEARTBEAT_TIMEOUT_MS) {
                Debug::LogWarning("PrimaryConnection: Heartbeat timeout (no peer traffic for {} ms)", silentMs);
                Disconnect(std::make_error_code(std::errc::timed_out));
                co_return;
            }
        }

    } catch (std::system_error& error) {
        if (error.code() != asio::error::operation_aborted && error.code() != asio::error::eof) {
            Debug::Log("PrimaryConnection: CoHeartbeatMonitor error: {}", error.what());
        }
        HandleAsioError(error.code());
        if (generation == m_connectionGeneration.load()) {
            Disconnect(error.code());
        }
    }
}

void PrimaryConnection::SavePairData(const InitialConnectionData& data) {
    const std::filesystem::path targetDataPath = std::filesystem::path("certs")
        / boost::uuids::to_string(data.deviceInfo.deviceID)
        / "data.JSON";

    nlohmann::json targetData;
    targetData["name"] = data.deviceInfo.deviceName;
    targetData["type"] = data.deviceInfo.deviceType;

    std::error_code errorCode;
    std::filesystem::create_directories(targetDataPath.parent_path(), errorCode);
    if (errorCode) {
        Debug::LogError("PrimaryConnection: Failed to create pair data directory '{}': {} ({})",
                        std::filesystem::absolute(targetDataPath.parent_path()).string(), errorCode.message(), errorCode.value());
        return;
    }

    std::ofstream file(targetDataPath, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        Debug::LogError("PrimaryConnection: Failed to open pair data file '{}'",
                        std::filesystem::absolute(targetDataPath).string());
        return;
    }

    file << targetData.dump(4);
    file.flush();
    if (!file.good()) {
        Debug::LogError("PrimaryConnection: Failed while writing pair data file '{}'",
                        std::filesystem::absolute(targetDataPath).string());
        return;
    }

    Debug::Log("PrimaryConnection: Saved pair data to '{}'", std::filesystem::absolute(targetDataPath).string());
}

void PrimaryConnection::ClearQueuedPackages() {
    moodycamel::ConsumerToken outboundToken(m_packageOut);
    moodycamel::ConsumerToken inboundToken(m_packageIn);

    std::unique_ptr<Package<PC_PackageType>> package;
    while (m_packageOut.try_dequeue(outboundToken, package)) {
    }

    while (m_packageIn.try_dequeue(inboundToken, package)) {
    }

    m_inboundQueuedBytes.store(0, std::memory_order_relaxed);
    m_outboundQueuedBytes.store(0, std::memory_order_relaxed);
}

void PrimaryConnection::SaveCertificate(const InitialConnectionData& data) const {
    const std::filesystem::path targetCertificatePath = std::filesystem::path("certs")
        / boost::uuids::to_string(data.deviceInfo.deviceID)
        / "cert.key";

    const bool saved = CryptographicIdentityManager::SavePeerCertificate(targetCertificatePath.string(), m_socket.get());
    if (!saved) {
        Debug::LogError("PrimaryConnection: Failed to save peer certificate to '{}'",
                        std::filesystem::absolute(targetCertificatePath).string());
        return;
    }

    Debug::Log("PrimaryConnection: Saved peer certificate to '{}'",
               std::filesystem::absolute(targetCertificatePath).string());
}
