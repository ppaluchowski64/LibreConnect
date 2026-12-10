#include <ClipboardSyncModule.h>
#include <TextClipboard.h>
#include <xxhash.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace {
constexpr auto REMOTE_ECHO_SUPPRESSION_WINDOW = std::chrono::milliseconds(1500);
constexpr auto FRAGMENT_WAIT_TIMEOUT = std::chrono::seconds(10);
constexpr size_t MAX_CLIPBOARD_BYTES = 16 * 1024 * 1024; // 16 MB safety bound
}

ClipboardSyncModule::TextFingerprint ClipboardSyncModule::FingerprintNormalized(const std::string_view text) {
    // SIMD XXH3_64bits hash ignoring '\r' so we never pin multi-megabyte clipboard strings permanently in RAM
    if (text.find('\r') == std::string_view::npos) {
        return TextFingerprint{
            static_cast<uint64_t>(XXH3_64bits(text.data(), text.size())),
            text.size(),
            true
        };
    }

    std::unique_ptr<XXH3_state_t, decltype(&XXH3_freeState)> state(XXH3_createState(), XXH3_freeState);
    if (!state) {
        return TextFingerprint{static_cast<uint64_t>(XXH3_64bits(text.data(), text.size())), text.size(), true};
    }
    XXH3_64bits_reset(state.get());
    size_t len = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t cr = text.find('\r', pos);
        const size_t end = (cr == std::string_view::npos) ? text.size() : cr;
        if (end > pos) {
            XXH3_64bits_update(state.get(), text.data() + pos, end - pos);
            len += (end - pos);
        }
        if (cr == std::string_view::npos) {
            break;
        }
        pos = cr + 1;
    }
    return TextFingerprint{static_cast<uint64_t>(XXH3_64bits_digest(state.get())), len, true};
}

void ClipboardSyncModule::SendClipboardText(std::string text) const {
    asio::co_spawn(m_clipboardModificationStrand, SendClipboardTextAwaitable(std::move(text)), asio::detached);
}

void ClipboardSyncModule::SendLocalClipboardSnapshot() const {
    SendClipboardText(TextClipboard::Get());
}

asio::awaitable<void> ClipboardSyncModule::SendClipboardTextAwaitable(std::string text) const {
    if (text.empty()) {
        co_return;
    }

    const TextFingerprint fp = FingerprintNormalized(text);
    const auto now = std::chrono::steady_clock::now();

    {
        std::lock_guard lock(m_clipboardStateMutex);
        if (fp.Matches(m_lastLocalSent)) {
            co_return;
        }

        if (fp.Matches(m_lastRemoteApplied) &&
            (now - m_lastRemoteClipboardAppliedAt) <= REMOTE_ECHO_SUPPRESSION_WINDOW) {
            m_lastLocalSent = fp;
            co_return;
        }

        m_lastLocalSent = fp;
    }

    Debug::Log("ClipboardSyncModule: Sending local clipboard update ({} chars)", text.size());

    constexpr size_t MAX_FRAG_SIZE = MAX_PACKAGE_SIZE - 128;

    if (GetObjectSerializedSize(text) > MAX_PACKAGE_SIZE) {
        const size_t fragmentCount = (text.size() + MAX_FRAG_SIZE - 1) / MAX_FRAG_SIZE;

        Debug::Log("ClipboardSyncModule: Package too large, fragmentation is required (frag: {})", fragmentCount);
        const auto infoResp = co_await ConnectionManager::SendRequest(
            PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_INFO_REQUEST,
            text.size(),
            fragmentCount
        );
        if (!infoResp.has_value()) {
            Debug::LogWarning("ClipboardSyncModule: Fragmented clipboard info request timed out");
            co_return;
        }

        size_t offset{0};
        while (offset < text.size()) {
            const size_t fragmentSize = std::min(text.size() - offset, MAX_FRAG_SIZE);
            std::string fragment = text.substr(offset, fragmentSize);
            ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_FRAGMENTED_CLIPBOARD_UPDATE, offset, fragment);
            offset += fragmentSize;
        }

        co_await ConnectionManager::SendRequest(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_FINISHED_REQUEST);
    } else {
        // Non-fragmented update: do NOT send UPDATE_FINISHED_REQUEST (which applies m_buffer)
        ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_CLIPBOARD, text);
    }
}

void ClipboardSyncModule::RequestSyncWithPeer() const {
    SendLocalClipboardSnapshot();
    ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_REQUEST_SYNC);
}

void ClipboardSyncModule::RequestSyncWithPeer(std::string localClipboardText) const {
    SendClipboardText(std::move(localClipboardText));
    ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_REQUEST_SYNC);
}

void ClipboardSyncModule::SendLocalClipboard() const {
    SendLocalClipboardSnapshot();
}

void ClipboardSyncModule::SendLocalClipboard(std::string localClipboardText) const {
    SendClipboardText(std::move(localClipboardText));
}

void ClipboardSyncModule::EnableResponseCallbacks() {
    const std::shared_ptr<ClipboardSyncModule> instance = std::static_pointer_cast<ClipboardSyncModule>(shared_from_this());

    ConnectionManager::AddResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_ENABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("ClipboardSyncModule: Received enable request");
        if (instance->GetModuleState() == ModuleState::Enabled) {
            Debug::Log("ClipboardSyncModule: Already enabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_STATE_CHANGE, true);
            return;
        }
        instance->Enable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_DISABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("ClipboardSyncModule: Received disable request");
        if (instance->GetModuleState() == ModuleState::Disabled) {
            Debug::Log("ClipboardSyncModule: Already disabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_STATE_CHANGE, false);
            return;
        }
        instance->Disable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_STATE_CHANGE, [instance](PC_Package&& package) mutable {
        const bool peerEnabled = package->GetValue<bool>();
        Debug::Log("ClipboardSyncModule: Peer module state changed: {}", peerEnabled);
        instance->m_peerModuleEnabled.store(peerEnabled);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_CLIPBOARD, [instance](PC_Package&& package) mutable {
        std::string text = package->GetValue<std::string>();

        asio::post(instance->m_clipboardModificationStrand, [instance, text = std::move(text)]() {
            const TextFingerprint fp = FingerprintNormalized(text);
            const auto now = std::chrono::steady_clock::now();

            {
                std::lock_guard lock(instance->m_clipboardStateMutex);
                instance->m_lastRemoteApplied = fp;
                instance->m_lastRemoteClipboardAppliedAt = now;
                instance->m_lastLocalSent = fp;
            }

            Debug::Log("ClipboardSyncModule: Received remote clipboard update ({} chars)", text.size());
            TextClipboard::Set(text);
        });
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_REQUEST_SYNC, [instance](PC_Package&& package) mutable {
        (void)package;
        Debug::Log("ClipboardSyncModule: Received manual sync request");
        instance->SendLocalClipboardSnapshot();
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_INFO_REQUEST, [instance](PC_Package&& package) mutable {
        const size_t requestID = package->GetValue<size_t>();
        const size_t size = package->GetValue<size_t>();
        const size_t fragmentCount = package->GetValue<size_t>();

        if (size <= MAX_CLIPBOARD_BYTES) {
            std::lock_guard lock(instance->m_fragmentMutex);
            instance->m_buffer.assign(size, '\0');
            instance->m_leftFragments = fragmentCount;
            instance->m_fragmentedUpdateActive = (fragmentCount > 0);
            instance->m_fragmentsDoneFlag = std::make_shared<AwaitableFlag>(ThreadPool::GetContext().get_executor());
            if (fragmentCount == 0) {
                instance->m_fragmentsDoneFlag->Signal();
            }
        } else {
            Debug::LogWarning("ClipboardSyncModule: Rejected oversized fragmented clipboard update ({} bytes)", size);
        }

        ConnectionManager::SendRequestResponse(requestID, PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_INFO_RESPONSE);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_FRAGMENTED_CLIPBOARD_UPDATE, [instance](PC_Package&& package) mutable {
        const std::size_t offset = package->GetValue<std::size_t>();
        const std::string fragment = package->GetValue<std::string>();

        std::shared_ptr<AwaitableFlag> doneFlag;
        {
            std::lock_guard lock(instance->m_fragmentMutex);
            if (!instance->m_fragmentedUpdateActive) {
                return;
            }
            if (offset <= instance->m_buffer.size() && fragment.size() <= (instance->m_buffer.size() - offset)) {
                std::memcpy(instance->m_buffer.data() + offset, fragment.data(), fragment.size());
            } else {
                Debug::LogWarning("ClipboardSyncModule: Out-of-bounds clipboard fragment ignored (offset={}, size={}, buf={})",
                                  offset, fragment.size(), instance->m_buffer.size());
            }

            if (instance->m_leftFragments > 0) {
                --instance->m_leftFragments;
            }
            if (instance->m_leftFragments == 0) {
                doneFlag = instance->m_fragmentsDoneFlag;
            }
        }

        if (doneFlag) {
            doneFlag->Signal();
        }
    });
    ConnectionManager::AddAwaitableResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_FINISHED_REQUEST, [instance](PC_Package&& package) mutable -> asio::awaitable<void> {
        const std::size_t requestID = package->GetValue<size_t>();

        std::shared_ptr<AwaitableFlag> doneFlag;
        bool active = false;
        size_t remaining = 0;
        {
            std::lock_guard lock(instance->m_fragmentMutex);
            active = instance->m_fragmentedUpdateActive;
            remaining = instance->m_leftFragments;
            doneFlag = instance->m_fragmentsDoneFlag;
        }

        if (!active) {
            // Backward-compatibility: older peers send UPDATE_FINISHED_REQUEST after single-packet updates too.
            // Ignore cleanly without overwriting the clipboard with stale m_buffer!
            ConnectionManager::SendRequestResponse(requestID, PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_FINISHED_RESPONSE);
            co_return;
        }

        if (remaining > 0 && doneFlag) {
            const auto deadline = std::chrono::steady_clock::now() + FRAGMENT_WAIT_TIMEOUT;
            asio::steady_timer timeoutTimer(ThreadPool::GetContext().get_executor());
            timeoutTimer.expires_at(deadline);
            // Wait event-driven until fragments complete or timeout/disconnect
            auto cancelFlag = doneFlag;
            timeoutTimer.async_wait([cancelFlag](const asio::error_code& ec) {
                if (!ec) {
                    cancelFlag->Signal();
                }
            });
            co_await doneFlag->Wait();
            timeoutTimer.cancel();
        }

        std::string completedText;
        bool ready = false;
        {
            std::lock_guard lock(instance->m_fragmentMutex);
            ready = instance->m_fragmentedUpdateActive && instance->m_leftFragments == 0;
            if (ready) {
                completedText = std::move(instance->m_buffer);
            }
            instance->m_buffer.clear();
            instance->m_buffer.shrink_to_fit();
            instance->m_leftFragments = 0;
            instance->m_fragmentedUpdateActive = false;
            instance->m_fragmentsDoneFlag.reset();
        }

        if (ready && !completedText.empty()) {
            asio::post(instance->m_clipboardModificationStrand, [instance, text = std::move(completedText)]() {
                const TextFingerprint fp = FingerprintNormalized(text);
                const auto now = std::chrono::steady_clock::now();

                {
                    std::lock_guard lock(instance->m_clipboardStateMutex);
                    instance->m_lastRemoteApplied = fp;
                    instance->m_lastRemoteClipboardAppliedAt = now;
                    instance->m_lastLocalSent = fp;
                }

                Debug::Log("ClipboardSyncModule: Received remote fragmented clipboard update ({} chars)", text.size());
                TextClipboard::Set(text);
            });
        } else {
            Debug::LogWarning("ClipboardSyncModule: Fragmented clipboard update incomplete or timed out");
        }

        ConnectionManager::SendRequestResponse(requestID, PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_FINISHED_RESPONSE);
    });
}

void ClipboardSyncModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_DISABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_STATE_CHANGE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_CLIPBOARD);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_REQUEST_SYNC);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_INFO_REQUEST);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_FRAGMENTED_CLIPBOARD_UPDATE);
    ConnectionManager::RemoveAwaitableResponseHandler(PC_PackageType::CLIPBOARD_SYNC_MODULE_UPDATE_FINISHED_REQUEST);
}

void ClipboardSyncModule::OnInitialize() {}

asio::awaitable<void> ClipboardSyncModule::OnEnable() {
    m_peerModuleEnabled.store(false);
    {
        std::lock_guard lock(m_clipboardStateMutex);
        m_lastLocalSent = {};
        m_lastRemoteApplied = {};
        m_lastRemoteClipboardAppliedAt = std::chrono::steady_clock::time_point{};
    }

    {
        std::weak_ptr weakPtr = std::dynamic_pointer_cast<ClipboardSyncModule>(shared_from_this());
        TextClipboard::AddClipboardUpdateListener([weakPtr = std::move(weakPtr)](std::string updatedText) mutable {
            if (const auto shared = weakPtr.lock()) {
                if (shared->GetModuleState() != ModuleState::Enabled) {
                    return;
                }

                shared->SendClipboardText(std::move(updatedText));
            }
        });
    }

    ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_ENABLE);
    ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_STATE_CHANGE, true);
    co_return;
}

asio::awaitable<void> ClipboardSyncModule::OnDisable() {
    TextClipboard::RemoveClipboardUpdateListener();
    m_peerModuleEnabled.store(false);
    {
        std::lock_guard lock(m_fragmentMutex);
        if (m_fragmentsDoneFlag) {
            m_fragmentsDoneFlag->Signal();
        }
        m_buffer.clear();
        m_buffer.shrink_to_fit();
        m_leftFragments = 0;
        m_fragmentedUpdateActive = false;
        m_fragmentsDoneFlag.reset();
    }
    ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_DISABLE);
    ConnectionManager::Send(PC_PackageType::CLIPBOARD_SYNC_MODULE_STATE_CHANGE, false);
    co_return;
}

asio::awaitable<void> ClipboardSyncModule::OnShutdown() {
    co_return;
}

const char* ClipboardSyncModule::GetModuleName() const {
    return "ClipboardSyncModule";
}

ModuleType ClipboardSyncModule::GetModuleType() const {
    return ModuleType::ClipboardSync;
}
