#include <FileShareModule.h>
#include <FileEntry.h>
#include <FileSystemManager.h>
#include <HashHelpers.h>
#include <FileShareEvents.h>
#include <PermissionManager.h>
#include <TransferChannelPool.h>

#include <QDesktopServices>
#include <QString>
#include <QUrl>
#include <magic_enum/magic_enum.hpp>

#ifdef ANDROID_DEVICE
#include <QJniEnvironment>
#include <QJniObject>
#include <AndroidContextProvider.h>
#endif

#include "FileIconDensity.h"

constexpr size_t PROGRESS_EVENT_DELAY_MS = 200;
constexpr auto NOTIFICATION_PROGRESS_MIN_INTERVAL = std::chrono::milliseconds(500);

namespace
{
#ifdef ANDROID_DEVICE
struct FileShareJniCache {
    std::mutex mutex;
    jclass notificationBridgeClass{nullptr};
    jmethodID postProgressMethod{nullptr};
    jmethodID postNotificationMethod{nullptr};
    jclass fileSystemUtilsClass{nullptr};
    jmethodID getFileIconMethod{nullptr};
};

FileShareJniCache& GetJniCache() {
    static FileShareJniCache cache;
    return cache;
}

bool EnsureNotificationBridgeJni(JNIEnv* env, jclass& outClass, jmethodID& outProgress, jmethodID& outResult) {
    auto& cache = GetJniCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (!cache.notificationBridgeClass) {
        jclass local = AndroidContextProvider::FindClass(env, "com/LibreConnect/mobile/NotificationBridge");
        if (!local) return false;
        cache.notificationBridgeClass = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
        if (!cache.notificationBridgeClass) return false;
        cache.postProgressMethod = env->GetStaticMethodID(
            cache.notificationBridgeClass,
            "postTransferProgressNotification",
            "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;JJ)V"
        );
        cache.postNotificationMethod = env->GetStaticMethodID(
            cache.notificationBridgeClass,
            "postTransferNotification",
            "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)V"
        );
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }
    outClass = cache.notificationBridgeClass;
    outProgress = cache.postProgressMethod;
    outResult = cache.postNotificationMethod;
    return outClass != nullptr;
}

bool EnsureFileSystemUtilsJni(JNIEnv* env, jclass& outClass, jmethodID& outGetIcon) {
    auto& cache = GetJniCache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (!cache.fileSystemUtilsClass) {
        jclass local = AndroidContextProvider::FindClass(env, "com/LibreConnect/mobile/FileSystemUtils");
        if (!local) return false;
        cache.fileSystemUtilsClass = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
        if (!cache.fileSystemUtilsClass) return false;
        cache.getFileIconMethod = env->GetStaticMethodID(
            cache.fileSystemUtilsClass,
            "getFileIconAsPngBytes",
            "(Landroid/content/Context;Ljava/lang/String;I)[B"
        );
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }
    outClass = cache.fileSystemUtilsClass;
    outGetIcon = cache.getFileIconMethod;
    return outClass != nullptr && outGetIcon != nullptr;
}
#endif

size_t ComputeDirectoryTotalBytes(const std::filesystem::path& dirPath) {
    size_t total = 0;
    std::error_code ec;
    for (const auto& it : std::filesystem::recursive_directory_iterator(
             dirPath, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        std::error_code statEc;
        if (it.is_regular_file(statEc) && !statEc) {
            const uintmax_t sz = it.file_size(statEc);
            if (!statEc) {
                total += static_cast<size_t>(sz);
            }
        }
    }
    return total;
}

void CleanupTemporarySharedFileIfApplicable(const std::filesystem::path& path) {
    // ShareReceiverActivity stages incoming share URIs into <cacheDir>/shared-files/<file>
    if (path.parent_path().filename() == "shared-files") {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
}

QString DisplayNameForEntry(const FileEntry& entry)
{
    if (entry.GetName().has_value() && !entry.GetName().value().empty()) {
        return QString::fromStdString(entry.GetName().value());
    }

    if (entry.GetPath().has_value() && !entry.GetPath().value().empty()) {
        const std::filesystem::path path(entry.GetPath().value());
        const std::string filename = path.filename().string();
        if (!filename.empty()) {
            return QString::fromStdString(filename);
        }
    }

    return QStringLiteral("file");
}

QString NotificationKeyForEntry(const FileEntry& entry)
{
    if (entry.GetPath().has_value() && !entry.GetPath().value().empty()) {
        return QString::fromStdString(entry.GetPath().value());
    }

    return DisplayNameForEntry(entry);
}

void PostTransferProgressNotification(const FileEntry& entry, const size_t bytesTransferred, const size_t totalBytes)
{
#ifdef ANDROID_DEVICE
    const QJniObject key = QJniObject::fromString(NotificationKeyForEntry(entry));
    const QJniObject title = QJniObject::fromString(QStringLiteral("Sending shared file"));
    const QJniObject content = QJniObject::fromString(DisplayNameForEntry(entry));

    const QJniEnvironment env;
    JNIEnv* jniEnv = env.jniEnv();
    bool posted = false;
    const QJniObject context = AndroidContextProvider::GetAndroidContext();
    if (jniEnv && context.isValid()) {
        jclass bridgeClass = nullptr;
        jmethodID progressMethod = nullptr;
        jmethodID resultMethod = nullptr;
        if (EnsureNotificationBridgeJni(jniEnv, bridgeClass, progressMethod, resultMethod) && progressMethod) {
            jniEnv->CallStaticVoidMethod(
                bridgeClass,
                progressMethod,
                context.object<jobject>(),
                key.object<jstring>(),
                title.object<jstring>(),
                content.object<jstring>(),
                static_cast<jlong>(bytesTransferred),
                static_cast<jlong>(totalBytes)
            );

            if (jniEnv->ExceptionCheck()) {
                jniEnv->ExceptionDescribe();
                jniEnv->ExceptionClear();
            } else {
                posted = true;
            }
        }

        if (!posted) {
            Debug::LogWarning("FileShareModule: Transfer progress notification failed in Android bridge");
        }
    }

    if (!posted) {
        Debug::LogWarning("FileShareModule: Transfer progress notification skipped: no Android context is available");
    }
#else
    (void)entry;
    (void)bytesTransferred;
    (void)totalBytes;
#endif
}

void PostTransferNotification(const FileEntry& entry, const bool success)
{
#ifdef ANDROID_DEVICE
    const QJniObject key = QJniObject::fromString(NotificationKeyForEntry(entry));
    const QJniObject title = QJniObject::fromString(success
        ? QStringLiteral("Transfer finished")
        : QStringLiteral("Transfer failed"));
    const QJniObject content = QJniObject::fromString(DisplayNameForEntry(entry));

    const QJniEnvironment env;
    JNIEnv* jniEnv = env.jniEnv();
    bool posted = false;
    const QJniObject context = AndroidContextProvider::GetAndroidContext();
    if (jniEnv && context.isValid()) {
        jclass bridgeClass = nullptr;
        jmethodID progressMethod = nullptr;
        jmethodID resultMethod = nullptr;
        if (EnsureNotificationBridgeJni(jniEnv, bridgeClass, progressMethod, resultMethod) && resultMethod) {
            jniEnv->CallStaticVoidMethod(
                bridgeClass,
                resultMethod,
                context.object<jobject>(),
                key.object<jstring>(),
                title.object<jstring>(),
                content.object<jstring>(),
                static_cast<jboolean>(success)
            );

            if (jniEnv->ExceptionCheck()) {
                jniEnv->ExceptionDescribe();
                jniEnv->ExceptionClear();
            } else {
                posted = true;
            }
        }

        if (!posted) {
            Debug::LogWarning("FileShareModule: Transfer notification failed in Android bridge");
        }
    }

    if (!posted) {
        Debug::LogWarning("FileShareModule: Transfer notification skipped: no Android context is available");
    }
#else
    (void)entry;
    (void)success;
#endif
}

void SendTransferResult(const FileEntry& entry, const bool success, const bool notifyTransferProgress)
{
    if (notifyTransferProgress) {
        PostTransferNotification(entry, success);
    }
    const std::unique_ptr<QEvent> event = std::make_unique<EntryTransferResultEvent>(entry, success);
    ConnectionManager::SendEvent(event);
}
}

std::shared_future<DirectoryResult> FileShareModule::GetOrCreateDirectoryScanFuture(const std::string& path) {
    std::lock_guard<std::mutex> lock(m_directoryScanMutex);
    const auto it = m_directoryScanFutures.find(path);
    if (it != m_directoryScanFutures.end()) {
        return it->second;
    }

    const std::filesystem::path filesystemPath(path);
    std::future<DirectoryResult> future = ThreadPool::PostFuture([filesystemPath]() {
        return FileSystemManager::GetEntries(filesystemPath);
    });

    std::shared_future<DirectoryResult> sharedFuture = future.share();
    m_directoryScanFutures.insert_or_assign(path, sharedFuture);
    return sharedFuture;
}

void FileShareModule::CleanupDirectoryScanFutureIfReady(const std::string& path) {
    std::lock_guard<std::mutex> lock(m_directoryScanMutex);
    const auto it = m_directoryScanFutures.find(path);
    if (it == m_directoryScanFutures.end()) {
        return;
    }

    if (it->second.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
        m_directoryScanFutures.erase(it);
    }
}

void FileShareModule::ClearDirectoryScanFutures() {
    std::lock_guard<std::mutex> lock(m_directoryScanMutex);
    m_directoryScanFutures.clear();
}

void FileShareModule::PostEntry(const std::filesystem::path& path, const std::filesystem::path& destination, const bool notifyTransferProgress) const {
    asio::co_spawn(m_context, PostEntryAwaitable(path, destination, notifyTransferProgress), asio::detached);
}

asio::awaitable<void> FileShareModule::PostEntryAwaitable(const std::filesystem::path path, const std::filesystem::path destination, const bool notifyTransferProgress) const {
    Debug::Log("FileShareModule: Post entry requested. Source: {}, Destination: {}", path.string(), destination.string());
    if (!std::filesystem::exists(path)) {
        Debug::LogError("FileShareModule: File {} does not exist", path.string());
        ProcessError(ModuleFailReason::IncorrectConfig);
        co_return;
    }

    FileEntry entry(path);

    const bool isDirectory = std::filesystem::is_directory(path);
    size_t totalTransferSize = 0;

    if (isDirectory) {
        totalTransferSize = ComputeDirectoryTotalBytes(path);
    } else {
        std::error_code szEc;
        totalTransferSize = static_cast<size_t>(std::filesystem::file_size(path, szEc));
    }
    Debug::Log("FileShareModule: Post entry prepared. IsDirectory: {}, Size: {}", isDirectory, totalTransferSize);

    const std::optional<PC_Package> response = co_await ConnectionManager::SendRequest(PC_PackageType::FILE_SHARE_TRANSFER_POST_REQUEST, destination.string(), path.filename().string(), size_t{totalTransferSize}, isDirectory);
    if (!response.has_value()) {
        ProcessError(ModuleFailReason::Timeout);
        SendTransferResult(entry, false, notifyTransferProgress);
        co_return;
    }

    const uint8_t channelIndex = response.value()->GetValue<uint8_t>();
    Debug::Log("FileShareModule: Post entry accepted. Channel: {}", channelIndex);

    const auto opt = TransferChannelPool::Get(channelIndex);
    if (!opt.has_value()) {
        Debug::LogError("FileShareModule: Transfer channel index {} is out of range", channelIndex);
        ProcessError(ModuleFailReason::InternalError);
        ConnectionManager::Disconnect();
        co_return;
    }

    const auto& channel = opt.value();
    if (channel->GetConnectionState() != ConnectionState::CONNECTED) {
        Debug::LogError("FileShareModule: Transfer channel {} is not connected", channelIndex);
        ProcessError(ModuleFailReason::InternalError);
        SendTransferResult(entry, false, notifyTransferProgress);
        co_return;
    }

    {
        const auto future = isDirectory ?
            asio::co_spawn(m_context, channel->SendDirectory(path), asio::use_future) :
            asio::co_spawn(m_context, channel->SendFile(path), asio::use_future);

        asio::steady_timer timer(m_context);
        const std::unique_ptr<QEvent> event = std::make_unique<EntryTransferProgressEvent>(entry, totalTransferSize, 0, TransferOperation::Post);
        auto lastNotifAt = std::chrono::steady_clock::now();
        int lastNotifPct = -1;
        if (notifyTransferProgress) {
            PostTransferProgressNotification(entry, 0, totalTransferSize);
            lastNotifPct = 0;
        }

        while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            const size_t progress = channel->FetchTransferProgress();
            reinterpret_cast<EntryTransferProgressEvent*>(event.get())->SetBytesTransferred(progress);
            ConnectionManager::SendEvent(event);
            if (notifyTransferProgress) {
                const auto now = std::chrono::steady_clock::now();
                const int pct = (totalTransferSize > 0)
                    ? static_cast<int>((progress * 100) / totalTransferSize)
                    : 0;
                if (now - lastNotifAt >= NOTIFICATION_PROGRESS_MIN_INTERVAL || (pct - lastNotifPct) >= 2) {
                    PostTransferProgressNotification(entry, progress, totalTransferSize);
                    lastNotifAt = now;
                    lastNotifPct = pct;
                }
            }

            timer.expires_after(std::chrono::milliseconds(PROGRESS_EVENT_DELAY_MS));
            co_await timer.async_wait();
        }
    }

    const size_t transferred = channel->FetchTransferProgress();
    const bool success = totalTransferSize == transferred;
    Debug::Log("FileShareModule: Post entry transfer finished. Success: {}, Bytes: {}/{}", success, transferred, totalTransferSize);
    SendTransferResult(entry, success, notifyTransferProgress);
    if (!isDirectory) {
        CleanupTemporarySharedFileIfApplicable(path);
    }
}

std::vector<uint8_t> FileShareModule::GetEntryIcon(const std::string& file, const FileIconDensity density) {
#ifdef ANDROID_DEVICE
    if (file.empty()) {
        Debug::LogWarning("FileShareModule: GetEntryIcon skipped: empty file path");
        return {};
    }
    Debug::Log("FileShareModule: GetEntryIcon request. Path: {}, Density: {}", file, static_cast<int>(density));

    const QJniObject context = AndroidContextProvider::GetAndroidContext();
    if (!context.isValid()) {
        Debug::LogWarning("FileShareModule: GetEntryIcon failed: Android context is invalid");
        return {};
    }

    const QJniObject filePath = QJniObject::fromString(QString::fromStdString(file));
    const QJniEnvironment env;
    JNIEnv* jniEnv = env.jniEnv();
    if (!jniEnv) {
        Debug::LogWarning("FileShareModule: GetEntryIcon failed: JNI environment is unavailable");
        return {};
    }

    jclass utilsClass = nullptr;
    jmethodID method = nullptr;
    if (!EnsureFileSystemUtilsJni(jniEnv, utilsClass, method)) {
        Debug::LogWarning("FileShareModule: GetEntryIcon failed: FileSystemUtils JNI cache unavailable");
        return {};
    }

    const jbyteArray bytes = static_cast<jbyteArray>(jniEnv->CallStaticObjectMethod(
        utilsClass,
        method,
        context.object<jobject>(),
        filePath.object<jstring>(),
        static_cast<jint>(density)
    ));

    if (jniEnv->ExceptionCheck()) {
        jniEnv->ExceptionDescribe();
        jniEnv->ExceptionClear();
        Debug::LogWarning("FileShareModule: GetEntryIcon failed: JNI call threw an exception");
        return {};
    }

    if (!bytes) {
        Debug::LogWarning("FileShareModule: GetEntryIcon failed: JNI byte array is null");
        return {};
    }

    const jsize length = jniEnv->GetArrayLength(bytes);
    if (length <= 0) {
        jniEnv->DeleteLocalRef(bytes);
        Debug::LogWarning("FileShareModule: GetEntryIcon returned empty icon bytes");
        return {};
    }

    std::vector<uint8_t> buffer(static_cast<size_t>(length));
    jniEnv->GetByteArrayRegion(
        bytes,
        0,
        length,
        reinterpret_cast<jbyte*>(buffer.data())
    );
    jniEnv->DeleteLocalRef(bytes);

    if (jniEnv->ExceptionCheck()) {
        jniEnv->ExceptionDescribe();
        jniEnv->ExceptionClear();
        Debug::LogWarning("FileShareModule: GetEntryIcon failed while reading byte array");
        return {};
    }

    Debug::Log("FileShareModule: GetEntryIcon success. Bytes: {}", buffer.size());
    return buffer;
#else
    (void)file;
    (void)density;
    return {};
#endif
}

void FileShareModule::EnableResponseCallbacks() {
    const std::shared_ptr<BaseModule> instance = shared_from_this();

    ConnectionManager::AddResponseHandler(PC_PackageType::FILE_SHARE_MODULE_ENABLE, [instance, this](PC_Package&& package) mutable {
        (void)package;
        const ModuleState state = GetModuleState();
        if (state == ModuleState::Enabled) {
            // Reconnect flow: peer requested enable while we are already enabled.
            m_peerModuleEnabled.store(true);
            ConnectionManager::Send(PC_PackageType::FILE_SHARE_MODULE_ENABLE);
            ConnectionManager::Send(PC_PackageType::FILE_SHARE_MODULE_STATE_CHANGED, true);
            return;
        }

        Enable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::FILE_SHARE_MODULE_DISABLE, [instance, this](PC_Package&& package) mutable {
        (void)package;
        m_peerModuleEnabled.store(false);
        if (GetModuleState() == ModuleState::Disabled) {
            ConnectionManager::Send(PC_PackageType::FILE_SHARE_MODULE_STATE_CHANGED, false);
            return;
        }

        Disable(true);
    });
    ConnectionManager::AddAwaitableResponseHandler(PC_PackageType::FILE_SHARE_DIRECTORY_ENTRIES_REQUEST, [instance, this](PC_Package&& package) mutable -> asio::awaitable<void> {
        const size_t requestID    = package->GetValue<size_t>();
        const std::string pathStr = package->GetValue<std::string>();
        Debug::Log("FileShareModule: Received directory entries request. RequestID: {}, Path: {}", requestID, pathStr);

        const std::shared_future<DirectoryResult> scanFuture = GetOrCreateDirectoryScanFuture(pathStr);

        if (scanFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            auto scanReadyFlag = std::make_shared<AwaitableFlag>(m_context.get_executor());
            ThreadPool::Post([scanFuture, scanReadyFlag]() {
                scanFuture.wait();
                scanReadyFlag->Signal();
            });
            co_await scanReadyFlag->Wait();
        }

        DirectoryResult result;
        try {
            result = scanFuture.get();
        } catch (const std::exception& exc) {
            Debug::LogError(
                "FileShareModule: Directory scan failed with exception. RequestID: {}, Path: {}, Error: {}",
                requestID,
                pathStr,
                exc.what()
            );
            ProcessError(ModuleFailReason::InternalError);
            ConnectionManager::SendRequestResponse(
                requestID,
                PC_PackageType::FILE_SHARE_DIRECTORY_ENTRIES_RESPONSE,
                std::vector<FileEntry>{}
            );
            CleanupDirectoryScanFutureIfReady(pathStr);
            co_return;
        }

        CleanupDirectoryScanFutureIfReady(pathStr);

	    const BorrowedTransferChannel acquiredChannel = co_await TransferChannelPool::BorrowTransferChannel();
        const size_t transferChannelIndex = acquiredChannel.index;
        const std::shared_ptr<TransferChannel> channel = acquiredChannel.channel;

        ConnectionManager::SendRequestResponse(
            requestID,
            PC_PackageType::FILE_SHARE_DIRECTORY_ENTRIES_RESPONSE,
            transferChannelIndex
        );

	    co_await channel->SendDirectoryEntries(std::move(result.entries));
	});
    ConnectionManager::AddAwaitableResponseHandler(PC_PackageType::FILE_SHARE_TRANSFER_FETCH_REQUEST, [instance, this](PC_Package&& package) mutable -> asio::awaitable<void> {
        const size_t requestID = package->GetValue<size_t>();
        const FileEntry entry  = package->GetValue<FileEntry>();
        Debug::Log("FileShareModule: Received transfer fetch request. RequestID: {}", requestID);

        if (!entry.GetPath().has_value() || !entry.GetName().has_value()) {
            Debug::LogError("FileShareModule: Missing file path");
            ProcessError(ModuleFailReason::IncorrectConfig);
            ConnectionManager::Disconnect();
            co_return;
        }

        const std::filesystem::path path = std::filesystem::path(entry.GetPath().value()) / entry.GetName().value();
        const bool isDirectory = std::filesystem::is_directory(path);
        size_t totalSize = 0;

        if (isDirectory) {
            auto sizeReadyFlag = std::make_shared<AwaitableFlag>(m_context.get_executor());
            auto computedSize = std::make_shared<size_t>(0);
            ThreadPool::Post([path, computedSize, sizeReadyFlag]() {
                *computedSize = ComputeDirectoryTotalBytes(path);
                sizeReadyFlag->Signal();
            });
            co_await sizeReadyFlag->Wait();
            totalSize = *computedSize;
        } else {
            std::error_code szEc;
            totalSize = static_cast<size_t>(std::filesystem::file_size(path, szEc));
        }
        Debug::Log("FileShareModule: Prepared fetch transfer. RequestID: {}, Path: {}, IsDirectory: {}, Size: {}", requestID, path.string(), isDirectory, totalSize);

        const BorrowedTransferChannel acquiredChannel = co_await TransferChannelPool::BorrowTransferChannel();
        const size_t transferChannelIndex = acquiredChannel.index;
        const std::shared_ptr<TransferChannel> channel = acquiredChannel.channel;
        asio::steady_timer timer(m_context);
        Debug::Log("FileShareModule: Selected transfer channel {} for incoming fetch request {}", transferChannelIndex, requestID);

        const auto future = isDirectory ?
            asio::co_spawn(m_context, channel->SendDirectory(path), asio::use_future) :
            asio::co_spawn(m_context, channel->SendFile(path), asio::use_future);

        ConnectionManager::SendRequestResponse(
            requestID,
            PC_PackageType::FILE_SHARE_TRANSFER_FETCH_RESPONSE,
            static_cast<uint8_t>(transferChannelIndex),
            totalSize
        );

        {
            const std::unique_ptr<QEvent> event = std::make_unique<EntryTransferProgressEvent>(entry, totalSize, 0, TransferOperation::Fetch);

            while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
                const size_t progress = channel->FetchTransferProgress();
                reinterpret_cast<EntryTransferProgressEvent*>(event.get())->SetBytesTransferred(progress);
                ConnectionManager::SendEvent(event);

                timer.expires_after(std::chrono::milliseconds(PROGRESS_EVENT_DELAY_MS));
                co_await timer.async_wait();
            }
        }

        const size_t transferred = channel->FetchTransferProgress();
        const bool success = totalSize == transferred;
        Debug::Log("FileShareModule: Incoming fetch transfer finished. RequestID: {}, Success: {}, Bytes: {}/{}", requestID, success, transferred, totalSize);
        SendTransferResult(entry, success, false);
    });
    ConnectionManager::AddAwaitableResponseHandler(PC_PackageType::FILE_SHARE_TRANSFER_POST_REQUEST, [instance, this](PC_Package&& package) mutable -> asio::awaitable<void> {
        const size_t requestID         = package->GetValue<size_t>();
        const std::string destination  = package->GetValue<std::string>();
        const std::string fileName     = package->GetValue<std::string>();
        const size_t totalTransferSize = package->GetValue<size_t>();
        const bool isDirectory         = package->GetValue<bool>();
        Debug::Log("FileShareModule: Received transfer post request. RequestID: {}, Destination: {}, Name: {}, IsDirectory: {}, Size: {}",
            requestID, destination, fileName, isDirectory, totalTransferSize);

        const std::filesystem::path destinationPath = std::filesystem::path(destination) / fileName;

        const BorrowedTransferChannel acquiredChannel = co_await TransferChannelPool::BorrowTransferChannel(true);
        const size_t transferChannelIndex = acquiredChannel.index;
        const std::shared_ptr<TransferChannel> channel = acquiredChannel.channel;
        asio::steady_timer timer(m_context);
        Debug::Log("FileShareModule: Selected transfer channel {} for incoming post request {}", transferChannelIndex, requestID);

        const auto future = isDirectory ?
            asio::co_spawn(m_context, channel->ReceiveDirectory(destinationPath), asio::use_future) :
            asio::co_spawn(m_context, channel->ReceiveFile(destinationPath), asio::use_future);

        ConnectionManager::SendRequestResponse(
            requestID,
            PC_PackageType::FILE_SHARE_TRANSFER_POST_RESPONSE,
            static_cast<uint8_t>(transferChannelIndex)
        );
        FileEntry entry(destinationPath);

        {
            const std::unique_ptr<QEvent> event = std::make_unique<EntryTransferProgressEvent>(entry, totalTransferSize, 0, TransferOperation::Post);

            while (future.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
                const size_t progress = channel->FetchTransferProgress();
                reinterpret_cast<EntryTransferProgressEvent*>(event.get())->SetBytesTransferred(progress);
                ConnectionManager::SendEvent(event);

                timer.expires_after(std::chrono::milliseconds(PROGRESS_EVENT_DELAY_MS));
                co_await timer.async_wait();
            }
        }

        const size_t transferred = channel->FetchTransferProgress();
        const bool success = totalTransferSize == transferred;
        Debug::Log("FileShareModule: Incoming post transfer finished. RequestID: {}, Success: {}, Bytes: {}/{}", requestID, success, transferred, totalTransferSize);
        SendTransferResult(entry, success, false);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::FILE_SHARE_MODULE_STATE_CHANGED, [instance, this](PC_Package&& package) mutable {
        const bool newState = package->GetValue<bool>();
        m_peerModuleEnabled.store(newState);
    });
    ConnectionManager::AddAwaitableResponseHandler(PC_PackageType::FILE_SHARE_FETCH_ENTRY_ICON_REQUEST, [instance, this](PC_Package&& package) mutable -> asio::awaitable<void> {
        const size_t requestID        = package->GetValue<size_t>();
        const FileEntry entry         = package->GetValue<FileEntry>();
        const FileIconDensity density = package->GetValue<FileIconDensity>();

        const std::optional<std::string> name = entry.GetName();
        const std::optional<std::string> path = entry.GetPath();

        if (!path || !name) {
            Debug::LogError("FileShareModule: Missing file path/name for icon request. RequestID: {}", requestID);
            ProcessError(ModuleFailReason::IncorrectConfig);
            co_return;
        }

        const std::filesystem::path filePath = std::filesystem::path(path.value()) / name.value();
        Debug::Log(
            "FileShareModule: Processing entry icon request. RequestID: {}, Path: {}, Density: {}",
            requestID,
            filePath.string(),
            static_cast<int>(density)
        );
        std::vector<uint8_t> icon = GetEntryIcon(filePath.string(), density);
        const size_t iconSize = icon.size();

        ConnectionManager::SendRequestResponse(
            requestID,
            PC_PackageType::FILE_SHARE_FETCH_ENTRY_ICON_RESPONSE,
            std::move(icon)
        );
        Debug::Log("FileShareModule: Sent entry icon response. RequestID: {}, Bytes: {}", requestID, iconSize);

        co_return;
    });
    ConnectionManager::AddAwaitableResponseHandler(PC_PackageType::FILE_SHARE_DELETE_ENTRIES_REQUEST, [instance, this](PC_Package&& package) mutable -> asio::awaitable<void> {
        const size_t requestID = package->GetValue<size_t>();
        const std::vector<FileEntry> entries = package->GetValue<std::vector<FileEntry>>();
        Debug::Log("FileShareModule: Received delete entries request. RequestID: {}, Count: {}", requestID, entries.size());

        bool allSuccess = true;
        for (const auto& entry : entries) {
            if (!entry.GetPath().has_value() || !entry.GetName().has_value()) {
                allSuccess = false;
                continue;
            }

            const std::filesystem::path path = std::filesystem::path(entry.GetPath().value()) / entry.GetName().value();
            std::error_code ec;
            if (std::filesystem::exists(path, ec)) {
                std::filesystem::remove_all(path, ec);
                if (ec) {
                    Debug::LogError("FileShareModule: Failed to delete {}: {}", path.string(), ec.message());
                    allSuccess = false;
                }
            } else if (ec) {
                Debug::LogError("FileShareModule: Failed to check existence of {}: {}", path.string(), ec.message());
                allSuccess = false;
            }
        }

        ConnectionManager::SendRequestResponse(
            requestID,
            PC_PackageType::FILE_SHARE_DELETE_ENTRIES_RESPONSE,
            allSuccess
        );
        co_return;
    });
}

void FileShareModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveAwaitableResponseHandler(PC_PackageType::FILE_SHARE_DIRECTORY_ENTRIES_REQUEST);
    ConnectionManager::RemoveAwaitableResponseHandler(PC_PackageType::FILE_SHARE_TRANSFER_FETCH_REQUEST);
    ConnectionManager::RemoveAwaitableResponseHandler(PC_PackageType::FILE_SHARE_TRANSFER_POST_REQUEST);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::FILE_SHARE_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::FILE_SHARE_MODULE_DISABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::FILE_SHARE_MODULE_STATE_CHANGED);
    ConnectionManager::RemoveAwaitableResponseHandler(PC_PackageType::FILE_SHARE_FETCH_ENTRY_ICON_REQUEST);
    ConnectionManager::RemoveAwaitableResponseHandler(PC_PackageType::FILE_SHARE_DELETE_ENTRIES_REQUEST);
}

void FileShareModule::OnInitialize() {
    ClearDirectoryScanFutures();
}

asio::awaitable<void> FileShareModule::OnEnable() {
    m_peerModuleEnabled.store(false);

    ConnectionManager::Send(PC_PackageType::PERMISSION_REQUESTED, PermissionType::FileSystem);
    if (!co_await PermissionManager::RequestManagingExternalStoragePermission()) {
        ConnectionManager::Send(PC_PackageType::PERMISSION_REJECTED, PermissionType::FileSystem);
        Debug::LogWarning("FileShareModule: External storage permission denied; disabling module");
        Disable();
        co_return;
    }
    ConnectionManager::Send(PC_PackageType::PERMISSION_GRANTED, PermissionType::FileSystem);

    if (ShouldAbortEnable()) {
        co_return;
    }

    ConnectionManager::Send(PC_PackageType::FILE_SHARE_MODULE_ENABLE);

    asio::steady_timer timer(m_context);
    while (!m_peerModuleEnabled.load()) {
        if (ShouldAbortEnable()) {
            co_return;
        }

        timer.expires_after(std::chrono::milliseconds(10));
        co_await timer.async_wait();
    }

    ConnectionManager::Send(PC_PackageType::FILE_SHARE_MODULE_STATE_CHANGED, true);
}

asio::awaitable<void> FileShareModule::OnDisable() {
    m_peerModuleEnabled.store(false);
    ConnectionManager::Send(PC_PackageType::FILE_SHARE_MODULE_DISABLE);
    ConnectionManager::Send(PC_PackageType::FILE_SHARE_MODULE_STATE_CHANGED, false);
    ClearDirectoryScanFutures();
    co_return;
}

asio::awaitable<void> FileShareModule::OnShutdown() {
    m_peerModuleEnabled.store(false);
    ClearDirectoryScanFutures();
    co_return;
}

const char* FileShareModule::GetModuleName() const {
    return "FileShareModule";
}

ModuleType FileShareModule::GetModuleType() const {
    return ModuleType::NetworkFileSystem;
}
