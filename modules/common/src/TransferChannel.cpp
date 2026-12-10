#include <TransferChannel.h>
#include <fstream>
#include <Packable.h>
#include <fmt/os.h>
#include <ConnectionManager.h>
#include <ThreadPool.h>
#include <algorithm>
#include <optional>

static constexpr size_t TRANSFER_BUFFER_SIZE = 1024 * 256;

namespace {

bool IsSubpath(const std::filesystem::path& basePath, const std::filesystem::path& candidatePath) {
    const auto mismatch = std::mismatch(basePath.begin(), basePath.end(), candidatePath.begin(), candidatePath.end());
    return mismatch.first == basePath.end();
}

std::optional<std::filesystem::path> BuildSafeReceivePath(const std::filesystem::path& canonicalBasePath, const std::string& relativePathRaw) {
    std::filesystem::path relativePath(relativePathRaw);
    if (relativePath.empty() || relativePath.is_absolute() || relativePath.has_root_name() || relativePath.has_root_directory()) {
        return std::nullopt;
    }

    relativePath = relativePath.lexically_normal();
    if (relativePath.empty()) {
        return std::nullopt;
    }

    for (const auto& part : relativePath) {
        if (part == "..") {
            return std::nullopt;
        }
    }

    std::error_code errorCode;
    std::filesystem::path candidatePath = std::filesystem::weakly_canonical(canonicalBasePath / relativePath, errorCode);
    if (errorCode) {
        return std::nullopt;
    }

    if (!IsSubpath(canonicalBasePath, candidatePath)) {
        return std::nullopt;
    }

    return candidatePath;
}

asio::awaitable<void> DrainSocketBytes(SSLSocket& socket, std::vector<uint8_t>& buffer, const size_t bytesToDrain) {
    size_t drainedBytes = 0;
    while (drainedBytes < bytesToDrain) {
        const size_t chunkSize = std::min(buffer.size(), bytesToDrain - drainedBytes);
        co_await asio::async_read(socket, asio::mutable_buffer(buffer.data(), chunkSize), asio::use_awaitable);
        drainedBytes += chunkSize;
    }
}
}

TransferChannel::TransferChannel()
    : m_strand(asio::make_strand(ThreadPool::GetContext()))
    , m_socket(nullptr) {}

void TransferChannel::SetEventCallback(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_eventCallback = std::move(callback);
}

void TransferChannel::NotifyEvent() const {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(m_callbackMutex);
        cb = m_eventCallback;
    }
    if (cb) {
        cb();
    }
}

void TransferChannel::EnsureInBuffer() {
    if (m_bufferIn.size() < TRANSFER_BUFFER_SIZE) {
        m_bufferIn.resize(TRANSFER_BUFFER_SIZE);
    }
}

void TransferChannel::EnsureOutBuffer() {
    if (m_bufferOut.size() < TRANSFER_BUFFER_SIZE) {
        m_bufferOut.resize(TRANSFER_BUFFER_SIZE);
    }
}

asio::awaitable<void> TransferChannel::Connect(TCPEndpoint endpoint) {
    return asio::co_spawn(m_strand, CoConnect(endpoint), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::Seek(AwaitableFlag& flag, uint16_t& port) {
    return asio::co_spawn(m_strand, CoSeek(flag, port), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::Disconnect() {
    return asio::co_spawn(m_strand, CoDisconnect(), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::ReceiveDirectory(std::filesystem::path path) {
    return asio::co_spawn(m_strand, CoReceiveDirectory(std::move(path)), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::SendDirectory(std::filesystem::path path) {
    return asio::co_spawn(m_strand, CoSendDirectory(std::move(path)), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::ReceiveFile(std::filesystem::path path) {
    return asio::co_spawn(m_strand, CoReceiveFile(std::move(path)), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::SendFile(std::filesystem::path path) {
    return asio::co_spawn(m_strand, CoSendFile(std::move(path)), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::SendDirectoryEntries(std::vector<FileEntry> entries) {
    return asio::co_spawn(m_strand, CoSendDirectoryEntries(std::move(entries)), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::ReceiveDirectoryEntries(std::vector<FileEntry>& entries) {
    return asio::co_spawn(m_strand, CoReceiveDirectoryEntries(entries), asio::use_awaitable);
}

asio::awaitable<void> TransferChannel::ReceiveFileData(size_t expectedSize, FileSink sink) {
    return asio::co_spawn(m_strand, CoReceiveFileData(expectedSize, std::move(sink)), asio::use_awaitable);
}

size_t TransferChannel::FetchTransferProgress() const {
    return m_progress.load();
}

size_t TransferChannel::FetchCurrentFileProgress() const {
    return m_currentFileProgress.load();
}

size_t TransferChannel::FetchCurrentFileSize() const {
    return m_currentFileSize.load();
}

bool TransferChannel::IsUsed(const bool outTransfer) const {
    return outTransfer ? m_send.load() : m_receive.load();
}

ConnectionState TransferChannel::GetConnectionState() const {
    return m_connectionState.load();
}

asio::awaitable<void> TransferChannel::CoConnect(TCPEndpoint endpoint) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    IOContext& context = ThreadPool::GetContext();
    m_sslContext = ConnectionManager::GetSSLContextClient();

    try {
        m_connectionState.store(ConnectionState::CONNECTING);

        co_await CleanupConnection();
        const std::shared_ptr<SSLSocket> socket = std::make_shared<SSLSocket>(m_strand, *m_sslContext);
        m_socket = socket;

        co_await asio::async_connect(socket->lowest_layer(), std::initializer_list<TCPEndpoint>{endpoint}, asio::use_awaitable);
        ConfigureLowLatencyTcpSocket(socket->lowest_layer());
        co_await socket->async_handshake(SSLStreamBase::client, asio::use_awaitable);

        Debug::Log("Accepted TLS connection to {}:{}", socket->lowest_layer().remote_endpoint().address().to_string(), socket->lowest_layer().remote_endpoint().port());
        m_connectionState.store(ConnectionState::CONNECTED);
        NotifyEvent();

    } catch (std::system_error& error) {
        HandleAsioError(error.code());
        asio::co_spawn(context, [self]() -> asio::awaitable<void> { co_await self->Disconnect(); }, asio::detached);
    }
}

asio::awaitable<void> TransferChannel::CoSeek(AwaitableFlag& flag, uint16_t& port) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    IOContext& context = ThreadPool::GetContext();
    m_sslContext = ConnectionManager::GetSSLContextServer();

    try {
        m_connectionState.store(ConnectionState::CONNECTING);

        co_await CleanupConnection();
        const std::shared_ptr<SSLSocket> socket = std::make_shared<SSLSocket>(m_strand, *m_sslContext);
        m_socket = socket;

        const std::shared_ptr<TCPAcceptor> acceptor = std::make_shared<TCPAcceptor>(m_strand);
        m_acceptor = acceptor;
        asio::ip::tcp::endpoint endpoint(asio::ip::tcp::v4(), 0);

        acceptor->open(endpoint.protocol());
        acceptor->set_option(asio::socket_base::reuse_address(true));
        acceptor->bind(endpoint);
        acceptor->listen();

        port = acceptor->local_endpoint().port();
        flag.Signal();

        co_await acceptor->async_accept(socket->lowest_layer(), asio::use_awaitable);
        ConfigureLowLatencyTcpSocket(socket->lowest_layer());
        co_await socket->async_handshake(SSLStreamBase::server, asio::use_awaitable);

        Debug::Log("Accepted TLS connection to {}:{}", socket->lowest_layer().remote_endpoint().address().to_string(), socket->lowest_layer().remote_endpoint().port());
        m_connectionState.store(ConnectionState::CONNECTED);
        NotifyEvent();

    } catch (std::system_error& error) {
        if (port == 0) {
            flag.Signal();
        }
        HandleAsioError(error.code());
        asio::co_spawn(context, [self]() -> asio::awaitable<void> { co_await self->Disconnect(); }, asio::detached);
    }
}

asio::awaitable<void> TransferChannel::CoReceiveDirectory(std::filesystem::path path) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;
    if (!socket || m_connectionState.load() != ConnectionState::CONNECTED || m_receive.load()) {
        throw std::runtime_error("Transfer channel is unavailable for receiving");
    }

    EnsureInBuffer();
    m_receive.store(true);
    struct ResetFlag {
        const TransferChannel* ch;
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); ch->NotifyEvent(); }
    } reset{this, m_receive};
    m_progress.store(0);
    m_currentFileSize.store(0);
    m_currentFileProgress.store(0);

    try {
        std::filesystem::create_directories(path);
        std::error_code errorCode;
        const std::filesystem::path canonicalBasePath = std::filesystem::weakly_canonical(path, errorCode);
        if (errorCode) {
            Debug::LogError("Failed to canonicalize destination directory '{}' ({})", path.string(), errorCode.message());
            throw std::system_error(errorCode);
        }

        FileHeader fileHeader{};
        std::vector<uint8_t> buffer(4096);
        std::vector<uint8_t> headerBuffer(sizeof(size_t));

        do {
            size_t fileHeaderSize = 0;
            co_await asio::async_read(*socket, asio::mutable_buffer(headerBuffer.data(), headerBuffer.size()), asio::use_awaitable);

            size_t offset = 0;
            DeserializeObject(fileHeaderSize, headerBuffer, offset);

            if (fileHeaderSize > 65536) {
                Debug::LogError("The header size ({}) is exceeding the max limit", fileHeaderSize);
                throw std::runtime_error("Invalid directory transfer header");
            }
            if (fileHeaderSize > buffer.size()) {
                buffer.resize(fileHeaderSize);
            }

            asio::mutable_buffer mutableBuffer(buffer.data(), fileHeaderSize);
            co_await asio::async_read(*socket, mutableBuffer, asio::use_awaitable);

            offset = 0;
            fileHeader.Deserialize(buffer, offset);

            if (fileHeader.last && fileHeader.fileSize == 0 && fileHeader.relativePath.empty()) {
                break;
            }

            const std::optional<std::filesystem::path> filePath = BuildSafeReceivePath(canonicalBasePath, fileHeader.relativePath);
            if (!filePath.has_value()) {
                Debug::LogError(
                    "Rejected incoming file path '{}' outside destination '{}'",
                    fileHeader.relativePath,
                    canonicalBasePath.string()
                );
                co_await DrainSocketBytes(*socket, m_bufferIn, fileHeader.fileSize);
                continue;
            }

            const bool received = co_await Receive(filePath.value(), fileHeader.fileSize);
            if (!received) {
                throw std::runtime_error("Failed to receive directory file");
            }

        } while (!fileHeader.last);

    } catch (std::system_error& error) {
        HandleAsioError(error.code());
        asio::co_spawn(ThreadPool::GetContext(), [self]() -> asio::awaitable<void> { co_await self->Disconnect(); }, asio::detached);
        throw;
    }

}

asio::awaitable<void> TransferChannel::CoSendDirectory(const std::filesystem::path path) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;

    if (!socket || m_connectionState.load() != ConnectionState::CONNECTED || m_send.load()) {
        throw std::runtime_error("Transfer channel is unavailable for sending");
    }

    EnsureOutBuffer();
    m_send.store(true);
    struct ResetFlag {
        const TransferChannel* ch;
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); ch->NotifyEvent(); }
    } reset{this, m_send};
    m_progress.store(0);
    m_currentFileSize.store(0);
    m_currentFileProgress.store(0);

    try {
        struct DirFileItem {
            std::filesystem::path fullPath;
            size_t fileSize;
        };
        std::vector<DirFileItem> fileList;
        std::error_code iterEc;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 path, std::filesystem::directory_options::skip_permission_denied, iterEc)) {
            if (iterEc) {
                iterEc.clear();
                continue;
            }
            std::error_code statEc;
            if (entry.is_regular_file(statEc) && !statEc) {
                const uintmax_t sz = entry.file_size(statEc);
                if (!statEc) {
                    fileList.push_back({entry.path(), static_cast<size_t>(sz)});
                }
            }
        }

        std::vector<uint8_t> headerBuf;
        headerBuf.reserve(512);

        if (fileList.empty()) {
            FileHeader fileHeader{};
            fileHeader.relativePath = "";
            fileHeader.fileSize = 0;
            fileHeader.last = true;

            headerBuf.resize(fileHeader.GetSerializedSize() + sizeof(size_t));
            size_t offset = 0;
            SerializeObject(fileHeader.GetSerializedSize(), headerBuf, offset);
            fileHeader.Serialize(headerBuf, offset);

            co_await asio::async_write(*socket, asio::buffer(headerBuf), asio::use_awaitable);
        }

        for (size_t i = 0; i < fileList.size(); ++i) {
            const auto& item = fileList[i];
            const bool isLast = (i == fileList.size() - 1);

            FileHeader fileHeader{};
            fileHeader.fileSize = item.fileSize;
            fileHeader.relativePath = item.fullPath.lexically_relative(path).generic_string();
            fileHeader.last = isLast;

            const size_t serializedSize = fileHeader.GetSerializedSize();
            headerBuf.resize(serializedSize + sizeof(size_t));
            size_t offset = 0;
            SerializeObject(serializedSize, headerBuf, offset);
            fileHeader.Serialize(headerBuf, offset);

            co_await asio::async_write(*socket, asio::buffer(headerBuf), asio::use_awaitable);
            const bool sent = co_await Send(item.fullPath, item.fileSize, true);
            if (!sent) {
                throw std::runtime_error("Failed to send directory file");
            }
        }

    } catch (const std::exception& e) {
        Debug::LogError("Directory transfer failed: {}", e.what());
        asio::co_spawn(ThreadPool::GetContext(), [self]() -> asio::awaitable<void> { co_await self->Disconnect(); }, asio::detached);
        throw;
    }

}

asio::awaitable<void> TransferChannel::CoReceiveFile(std::filesystem::path path) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;
    if (!socket || m_connectionState.load() != ConnectionState::CONNECTED || m_receive.load()) {
        throw std::runtime_error("Transfer channel is unavailable for receiving");
    }

    EnsureInBuffer();
    m_receive.store(true);
    struct ResetFlag {
        const TransferChannel* ch;
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); ch->NotifyEvent(); }
    } reset{this, m_receive};
    m_progress.store(0);
    m_currentFileSize.store(0);
    m_currentFileProgress.store(0);

    FileHeader fileHeader{};
    size_t offset = 0;

    std::vector<uint8_t> buffer(fileHeader.GetSerializedSize());
    const asio::mutable_buffer mutableBuffer(buffer.data(), buffer.size());

    co_await asio::async_read(*socket, mutableBuffer, asio::use_awaitable);
    fileHeader.Deserialize(buffer, offset);

    const bool received = co_await Receive(path, fileHeader.fileSize);
    if (!received) {
        throw std::runtime_error("Failed to receive file");
    }

}

asio::awaitable<void> TransferChannel::CoSendFile(std::filesystem::path path) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;

    if (!socket || m_connectionState.load() != ConnectionState::CONNECTED || m_send.load()) {
        throw std::runtime_error("Transfer channel is unavailable for sending");
    }

    EnsureOutBuffer();
    m_send.store(true);
    struct ResetFlag {
        const TransferChannel* ch;
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); ch->NotifyEvent(); }
    } reset{this, m_send};
    m_progress.store(0);
    m_currentFileSize.store(0);
    m_currentFileProgress.store(0);

    const size_t fileSize = static_cast<size_t>(std::filesystem::file_size(path));
    const FileHeader fileHeader{
        "",
        fileSize,
        true
    };

    size_t offset = 0;
    std::vector<uint8_t> buffer(fileHeader.GetSerializedSize());

    fileHeader.Serialize(buffer, offset);
    const asio::const_buffer constBuffer(buffer.data(), buffer.size());

    co_await asio::async_write(*socket, constBuffer, asio::use_awaitable);
    const bool sent = co_await Send(path, fileSize, true);
    if (!sent) {
        throw std::runtime_error("Failed to send file");
    }

}

asio::awaitable<void> TransferChannel::CoSendDirectoryEntries(std::vector<FileEntry> entries) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    if (m_connectionState.load() != ConnectionState::CONNECTED || m_send.load()) {
        Debug::LogWarning(
            "TransferChannel: SendDirectoryEntries skipped. State: {}, SendInUse: {}",
            static_cast<int>(m_connectionState.load()),
            m_send.load()
        );
        co_return;
    }

    EnsureOutBuffer();
    m_send.store(true);
    struct ResetFlag {
        const TransferChannel* ch;
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); ch->NotifyEvent(); }
    } reset{this, m_send};
    m_progress.store(0);

    const size_t totalCount = entries.size();
    std::string sharedParentPath;
    if (!entries.empty() && entries.front().GetPath().has_value()) {
        sharedParentPath = entries.front().GetPath().value();
    }

    size_t sentCount = 0;
    size_t chunkCount = 0;
    constexpr size_t frameHeaderSize = sizeof(size_t) * 2;
    Debug::Log("TransferChannel: SendDirectoryEntries started. Entries: {}", totalCount);

    // Send stream header: [totalCount][sharedParentPath]
    {
        const size_t streamHeaderBytes = sizeof(size_t) + GetObjectSerializedSize(sharedParentPath);
        if (streamHeaderBytes > m_bufferOut.size()) {
            m_bufferOut.resize(streamHeaderBytes);
        }
        size_t offset = 0;
        SerializeObject(totalCount, m_bufferOut, offset);
        SerializeObject(sharedParentPath, m_bufferOut, offset);
        if (!co_await SendBuffer(offset)) {
            co_return;
        }
    }

    size_t offset = frameHeaderSize;
    size_t count = 0;
    for (const auto& entry : entries) {
        const size_t entrySize = entry.GetSerializedSizeWithSharedPath(sharedParentPath);
        if (frameHeaderSize + entrySize > m_bufferOut.size()) {
            // Flush current chunk first if non-empty, then grow buffer for oversized entry
            if (count > 0) {
                size_t zeroOffset = 0;
                SerializeObject(offset - frameHeaderSize, m_bufferOut, zeroOffset);
                SerializeObject(count, m_bufferOut, zeroOffset);
                if (!co_await SendBuffer(offset)) {
                    co_return;
                }
                sentCount += count;
                chunkCount++;
                offset = frameHeaderSize;
                count = 0;
            }
            m_bufferOut.resize(frameHeaderSize + entrySize);
        } else if (offset + entrySize > m_bufferOut.size()) {
            {
                size_t zeroOffset = 0;
                SerializeObject(offset - frameHeaderSize, m_bufferOut, zeroOffset);
                SerializeObject(count, m_bufferOut, zeroOffset);
            }

            if (!co_await SendBuffer(offset)) {
                co_return;
            }
            sentCount += count;
            chunkCount++;
            offset = frameHeaderSize;
            count = 0;
        }

        count++;
        entry.SerializeWithSharedPath(m_bufferOut, offset, sharedParentPath);
    }

    {
        size_t zeroOffset = 0;
        SerializeObject(offset - frameHeaderSize, m_bufferOut, zeroOffset);
        SerializeObject(count, m_bufferOut, zeroOffset);
    }

    if (!co_await SendBuffer(offset)) {
        co_return;
    }
    sentCount += count;
    chunkCount++;
    Debug::Log(
        "TransferChannel: SendDirectoryEntries finished. Chunks: {}, EntriesSent: {}/{}",
        chunkCount,
        sentCount,
        totalCount
    );
}

asio::awaitable<void> TransferChannel::CoReceiveDirectoryEntries(std::vector<FileEntry>& entries) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;
    if (!socket || m_connectionState.load() != ConnectionState::CONNECTED || m_receive.load()) {
        Debug::LogWarning(
            "TransferChannel: ReceiveDirectoryEntries skipped. State: {}, ReceiveInUse: {}",
            static_cast<int>(m_connectionState.load()),
            m_receive.load()
        );
        throw std::runtime_error("Directory channel is unavailable");
    }

    EnsureInBuffer();
    m_receive.store(true);
    struct ResetFlag {
        const TransferChannel* ch;
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); ch->NotifyEvent(); }
    } reset{this, m_receive};
    m_progress.store(0);
    constexpr size_t frameHeaderSize = sizeof(size_t) * 2;

    size_t totalCount = 0;
    uint32_t sharedPathLen = 0;
    std::string sharedParentPath;
    size_t offset = 0;

    {
        // Read [totalCount (size_t)][sharedParentPath length (uint32_t)]
        const asio::mutable_buffer headerBuf(m_bufferIn.data(), sizeof(size_t) + sizeof(uint32_t));
        co_await asio::async_read(*socket, headerBuf, asio::use_awaitable);
        DeserializeObject(totalCount, m_bufferIn, offset);
        DeserializeObject(sharedPathLen, m_bufferIn, offset);
        if (sharedPathLen > 65536) {
            throw std::runtime_error("Directory shared path header exceeds limit");
        }
        if (sharedPathLen > 0) {
            sharedParentPath.resize(sharedPathLen);
            co_await asio::async_read(*socket, asio::mutable_buffer(sharedParentPath.data(), sharedPathLen), asio::use_awaitable);
        }
    }
    Debug::Log("TransferChannel: ReceiveDirectoryEntries started. Expected entries: {}", totalCount);

    entries.reserve(entries.size() + totalCount);
    const size_t expectedTotalCount = totalCount;
    size_t receivedCount = 0;
    size_t chunkCount = 0;

    while (true) {
        const asio::mutable_buffer headerBuffer(m_bufferIn.data(), frameHeaderSize);
        co_await asio::async_read(*socket, headerBuffer, asio::use_awaitable);

        size_t payloadSize = 0;
        size_t count = 0;
        offset = 0;
        DeserializeObject(payloadSize, m_bufferIn, offset);
        DeserializeObject(count, m_bufferIn, offset);

        if (payloadSize > 16 * 1024 * 1024) {
            Debug::LogError("TransferChannel: ReceiveDirectoryEntries payload exceeds safety limit: {}", payloadSize);
            throw std::runtime_error("Directory entries chunk exceeds safety limit");
        }
        if (payloadSize > m_bufferIn.size() - frameHeaderSize) {
            m_bufferIn.resize(frameHeaderSize + payloadSize);
        }

        if (payloadSize > 0) {
            const asio::mutable_buffer payloadBuffer(m_bufferIn.data() + frameHeaderSize, payloadSize);
            co_await asio::async_read(*socket, payloadBuffer, asio::use_awaitable);
        }

        offset = frameHeaderSize;
        for (size_t i = 0; i < count; i++) {
            entries.emplace_back();
            entries.back().DeserializeWithSharedPath(m_bufferIn, offset, sharedParentPath);
        }
        receivedCount += count;
        chunkCount++;

        totalCount -= count;
        if (totalCount == 0) {
            break;
        }
    }

    Debug::Log(
        "TransferChannel: ReceiveDirectoryEntries finished. Chunks: {}, EntriesReceived: {}/{}",
        chunkCount,
        receivedCount,
        expectedTotalCount
    );
}

asio::awaitable<bool> TransferChannel::Receive(const std::filesystem::path destination, size_t length) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;
    if (!socket) co_return false;
    EnsureInBuffer();
    m_currentFileProgress.store(0);
    m_currentFileSize.store(length);

    try {
        std::filesystem::create_directories(destination.parent_path());

        std::ofstream fileStream(destination, std::ios::binary);
        if (!fileStream.is_open()) {
            Debug::LogError("Failed to open destination file '{}'", destination.string());
            co_await Disconnect();
            co_return false;
        }

        size_t offset = 0;

        while (offset < length) {
            const size_t bufferSize = std::min(m_bufferIn.size(), length - offset);
            asio::mutable_buffer buffer(m_bufferIn.data(), bufferSize);
            co_await asio::async_read(*socket, buffer, asio::use_awaitable);

            fileStream.write(reinterpret_cast<const char*>(m_bufferIn.data()), static_cast<std::streamsize>(bufferSize));
            if (!fileStream.good()) {
                Debug::LogError("Failed while writing destination file '{}'", destination.string());
                co_await Disconnect();
                co_return false;
            }

            offset += bufferSize;
            m_progress.fetch_add(bufferSize);
            m_currentFileProgress.store(offset);
        }

    } catch (std::system_error& error) {
        HandleAsioError(error.code());
        asio::co_spawn(ThreadPool::GetContext(), [self]() -> asio::awaitable<void> { co_await self->Disconnect(); }, asio::detached);
        co_return false;
    }

    co_return true;
}

asio::awaitable<bool> TransferChannel::SendBuffer(const size_t size) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;
    if (!socket) co_return false;

    try {
        const asio::const_buffer buffer(m_bufferOut.data(), size);
        co_await asio::async_write(*socket, buffer, asio::use_awaitable);
        m_progress.fetch_add(size);
    } catch (std::system_error& error) {
        HandleAsioError(error.code());
        asio::co_spawn(ThreadPool::GetContext(), [self]() -> asio::awaitable<void> { co_await self->Disconnect(); }, asio::detached);
        co_return false;
    }

    co_return true;
}

asio::awaitable<bool> TransferChannel::Send(const std::filesystem::path file, const size_t knownFileSize, const bool hasKnownFileSize) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;
    if (!socket) co_return false;
    EnsureOutBuffer();

    try {
        std::ifstream fileStream(file, std::ios::binary);
        if (!fileStream.is_open()) {
            Debug::LogError("Failed to open file");
            co_return false;
        }

        const size_t length = hasKnownFileSize ? knownFileSize : static_cast<size_t>(std::filesystem::file_size(file));
        size_t offset = 0;
        m_currentFileProgress.store(0);
        m_currentFileSize.store(length);

        while (offset < length) {
            const size_t bufferSize = std::min(m_bufferOut.size(), length - offset);
            offset += bufferSize;

            fileStream.read(reinterpret_cast<char*>(m_bufferOut.data()), static_cast<std::streamsize>(bufferSize));
            if (fileStream.gcount() != static_cast<std::streamsize>(bufferSize)) {
                Debug::LogError("Failed while reading source file '{}'", file.string());
                co_await Disconnect();
                co_return false;
            }
            asio::const_buffer buffer(m_bufferOut.data(), bufferSize);

            co_await asio::async_write(*socket, buffer, asio::use_awaitable);

            m_progress.fetch_add(bufferSize);
            m_currentFileProgress.store(offset);
        }

    } catch (std::system_error& error) {
        HandleAsioError(error.code());
        asio::co_spawn(ThreadPool::GetContext(), [self]() -> asio::awaitable<void> { co_await self->Disconnect(); }, asio::detached);
        co_return false;
    }

    co_return true;
}

asio::awaitable<void> TransferChannel::CoDisconnect() {
    const std::shared_ptr<TransferChannel> self = shared_from_this();

    if (m_connectionState.load() == ConnectionState::DISCONNECTED || m_connectionState.load() == ConnectionState::DISCONNECTING) {
        co_return;
    }

    m_connectionState.store(ConnectionState::DISCONNECTING);
    co_await CleanupConnection();
    m_connectionState.store(ConnectionState::DISCONNECTED);
    NotifyEvent();
}

asio::awaitable<void> TransferChannel::CleanupConnection() {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    std::shared_ptr<TCPAcceptor> acceptor = std::move(m_acceptor);
    if (acceptor) {
        std::error_code errorCode;
        acceptor->close(errorCode);
    }
    std::shared_ptr<SSLSocket> socket = std::move(m_socket);
    co_await CleanupSSLSocket(socket.get());

    // Release 512KB of transfer buffers when idle/disconnected
    m_bufferIn.clear();
    m_bufferIn.shrink_to_fit();
    m_bufferOut.clear();
    m_bufferOut.shrink_to_fit();
}

void TransferChannel::FileHeader::Serialize(std::vector<uint8_t>& buffer, size_t& offset) const {
    SerializeObject(relativePath, buffer, offset);
    SerializeObject(fileSize, buffer, offset);
    SerializeObject(last, buffer, offset);
}

void TransferChannel::FileHeader::Deserialize(const std::vector<uint8_t>& buffer, size_t& offset) {
    DeserializeObject(relativePath, buffer, offset);
    DeserializeObject(fileSize, buffer, offset);
    DeserializeObject(last, buffer, offset);
}

size_t TransferChannel::FileHeader::GetSerializedSize() const {
    return GetObjectSerializedSize(relativePath) + GetObjectSerializedSize(fileSize) + GetObjectSerializedSize(last);
}

asio::awaitable<void> TransferChannel::CoReceiveFileData(const size_t expectedSize, FileSink sink) {
    const std::shared_ptr<TransferChannel> self = shared_from_this();
    const std::shared_ptr<SSLSocket> socket = m_socket;
    if (!socket || m_connectionState.load() != ConnectionState::CONNECTED || m_receive.exchange(true)) {
        throw std::runtime_error("Transfer channel is unavailable for streaming");
    }
    EnsureInBuffer();
    struct ResetFlag {
        const TransferChannel* ch;
        std::atomic<bool>& flag;
        ~ResetFlag() { flag.store(false); ch->NotifyEvent(); }
    } reset{this, m_receive};
    m_progress.store(0);
    m_currentFileProgress.store(0);
    m_currentFileSize.store(expectedSize);
    try {
        FileHeader header{};
        std::vector<uint8_t> bytes(header.GetSerializedSize());
        co_await asio::async_read(*socket, asio::buffer(bytes), asio::use_awaitable);
        size_t offset = 0;
        header.Deserialize(bytes, offset);
        if (header.fileSize != expectedSize || !header.relativePath.empty() || !header.last) {
            throw std::runtime_error("Remote file changed while preparing the transfer");
        }
        size_t received = 0;
        while (received < expectedSize) {
            const size_t count = std::min(m_bufferIn.size(), expectedSize - received);
            co_await asio::async_read(*socket, asio::buffer(m_bufferIn.data(), count), asio::use_awaitable);
            co_await sink(std::span<const uint8_t>(m_bufferIn.data(), count));
            received += count;
            m_progress.store(received);
            m_currentFileProgress.store(received);
        }
    } catch (...) {
        // The stream cannot be reused after a partial frame.
        asio::co_spawn(m_strand, [self]() -> asio::awaitable<void> { co_await self->CoDisconnect(); }, asio::detached);
        throw;
    }
}
