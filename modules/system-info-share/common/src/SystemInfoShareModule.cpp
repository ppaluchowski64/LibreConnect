#include <SystemInfoShareModule.h>
#include <SystemInfo.h>

asio::awaitable<void> SystemInfoShareModule::SendBatteryInfo(const uint64_t senderGeneration) const {
    float currentBattery = SystemInfo::GetBatteryLevel();

    // Send initial reading immediately on enable (if a battery exists)
    if (currentBattery >= 0.0f && ConnectionManager::GetConnectionState() == ConnectionState::CONNECTED) {
        ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_NEW_BATTERY_LEVEL, currentBattery);
    }

#ifdef Q_OS_ANDROID
    // On Android, battery changes are delivered event-driven via ACTION_BATTERY_CHANGED BroadcastReceiver
    // in MainService -> SystemInfo::OnAndroidBatteryLevelChanged -> callback registered in OnEnable().
    // Zero polling, zero JNI attach/detach churn!
    (void)senderGeneration;
    co_return;
#else
    // Desktop PC without a battery: stop immediately instead of polling forever
    if (currentBattery < 0.0f) {
        co_return;
    }

    // Laptop battery changes slowly: 30s interval instead of 100ms (300x fewer wakeups!)
    asio::steady_timer timer(m_context.get_executor());
    while (m_batterySenderGeneration.load() == senderGeneration && !ShouldAbortEnable()) {
        timer.expires_after(std::chrono::seconds(30));
        asio::error_code ec;
        co_await timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec || m_batterySenderGeneration.load() != senderGeneration || ShouldAbortEnable()) {
            co_return;
        }

        const float result = SystemInfo::GetBatteryLevel();
        if (result < 0.0f) {
            co_return;
        }
        if (result != currentBattery && ConnectionManager::GetConnectionState() == ConnectionState::CONNECTED) {
            currentBattery = result;
            ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_NEW_BATTERY_LEVEL, currentBattery);
        }
    }
#endif
}

void SystemInfoShareModule::EnableResponseCallbacks() {
    const std::shared_ptr<SystemInfoShareModule> instance = std::static_pointer_cast<SystemInfoShareModule>(shared_from_this());

    ConnectionManager::AddResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_ENABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("SystemInfoShareModule: Received enable request");
        if (instance->GetModuleState() == ModuleState::Enabled) {
            Debug::Log("SystemInfoShareModule: Already enabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_STATE_CHANGED, true);
            return;
        }
        instance->Enable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_DISABLE, [instance](PC_Package&& package) mutable {
        Debug::Log("SystemInfoShareModule: Received disable request");
        if (instance->GetModuleState() == ModuleState::Disabled) {
            Debug::Log("SystemInfoShareModule: Already disabled, sending state confirmation");
            ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_STATE_CHANGED, false);
            return;
        }
        instance->Disable(true);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_STATE_CHANGED, [instance](PC_Package&& package) mutable {
        const bool peerEnabled = package->GetValue<bool>();
        Debug::Log("SystemInfoShareModule: Peer module state changed: {}", peerEnabled);
        instance->m_peerModuleEnabled.store(peerEnabled);
    });
    ConnectionManager::AddResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_NEW_BATTERY_LEVEL, [instance](PC_Package&& package) mutable {
        const float batteryLevel = package->GetValue<float>();
        const std::unique_ptr<QEvent> event = std::make_unique<PeerBatteryLevelUpdateEvent>(batteryLevel);
        ConnectionManager::SendEvent(event);
    });
}

void SystemInfoShareModule::DisableResponseCallbacks() {
    ConnectionManager::RemoveResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_ENABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_DISABLE);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_STATE_CHANGED);
    ConnectionManager::RemoveResponseHandler(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_NEW_BATTERY_LEVEL);
}

void SystemInfoShareModule::OnInitialize() {}

asio::awaitable<void> SystemInfoShareModule::OnEnable() {
    const uint64_t senderGeneration = m_batterySenderGeneration.fetch_add(1) + 1;
    m_peerModuleEnabled.store(false);
    ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_ENABLE);
    ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_STATE_CHANGED, true);

#ifdef Q_OS_ANDROID
    std::weak_ptr<SystemInfoShareModule> weakSelf = std::static_pointer_cast<SystemInfoShareModule>(shared_from_this());
    SystemInfo::SetBatteryLevelChangedCallback([weakSelf, senderGeneration](const float level) {
        const auto self = weakSelf.lock();
        if (!self || self->m_batterySenderGeneration.load() != senderGeneration) {
            return;
        }
        if (level >= 0.0f && ConnectionManager::GetConnectionState() == ConnectionState::CONNECTED) {
            ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_NEW_BATTERY_LEVEL, level);
        }
    });
#endif

    asio::co_spawn(m_context, SendBatteryInfo(senderGeneration), asio::detached);
    co_return;
}

asio::awaitable<void> SystemInfoShareModule::OnDisable() {
    m_batterySenderGeneration.fetch_add(1);
#ifdef Q_OS_ANDROID
    SystemInfo::SetBatteryLevelChangedCallback({});
#endif
    m_peerModuleEnabled.store(false);
    ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_DISABLE);
    ConnectionManager::Send(PC_PackageType::SYSTEM_INFO_SHARE_MODULE_STATE_CHANGED, false);
    co_return;
}

asio::awaitable<void> SystemInfoShareModule::OnShutdown() {
    m_batterySenderGeneration.fetch_add(1);
#ifdef Q_OS_ANDROID
    SystemInfo::SetBatteryLevelChangedCallback({});
#endif
    co_return;
}

const char* SystemInfoShareModule::GetModuleName() const {
    return "SystemInfoShareModule";
}

ModuleType SystemInfoShareModule::GetModuleType() const {
    return ModuleType::SystemInfoShare;
}
