#ifndef CLIPBOARDSYNCMODULE_H
#define CLIPBOARDSYNCMODULE_H

#include <BaseModule.h>
#include <AwaitableFlag.h>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

class ClipboardSyncModule : public BaseModule {
public:
    void RequestSyncWithPeer() const;
    void RequestSyncWithPeer(std::string localClipboardText) const;

    void SendLocalClipboard() const;
    void SendLocalClipboard(std::string localClipboardText) const;

protected:
    void EnableResponseCallbacks() override;
    void DisableResponseCallbacks() override;

    void OnInitialize() override;
    asio::awaitable<void> OnEnable() override;
    asio::awaitable<void> OnDisable() override;
    asio::awaitable<void> OnShutdown() override;

    const char* GetModuleName() const override;
    ModuleType GetModuleType() const override;

private:
    struct TextFingerprint {
        uint64_t hash{0};
        size_t normalizedLen{0};
        bool valid{false};

        bool Matches(const TextFingerprint& other) const {
            return valid && other.valid && hash == other.hash && normalizedLen == other.normalizedLen;
        }
    };

    static TextFingerprint FingerprintNormalized(std::string_view text);
    void SendClipboardText(std::string text) const;
    void SendLocalClipboardSnapshot() const;

    asio::awaitable<void> SendClipboardTextAwaitable(std::string text) const;

    mutable std::mutex m_clipboardStateMutex;
    mutable TextFingerprint m_lastLocalSent{};
    mutable TextFingerprint m_lastRemoteApplied{};
    mutable std::chrono::steady_clock::time_point m_lastRemoteClipboardAppliedAt{};

    std::mutex m_fragmentMutex;
    std::string m_buffer{};
    size_t m_leftFragments{0};
    bool m_fragmentedUpdateActive{false};
    std::shared_ptr<AwaitableFlag> m_fragmentsDoneFlag;
    IOContextStrand m_clipboardModificationStrand{ThreadPool::GetContext().get_executor()};
};

#endif // CLIPBOARDSYNCMODULE_H
