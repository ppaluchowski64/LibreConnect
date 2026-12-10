#include "MobileNotificationSyncController.h"

#include <QGuiApplication>
#include <QPointer>

#include <ConnectionManager.h>
#include <Events.h>
#include <ModulesManager.h>
#ifdef ANDROID_DEVICE
#include <PermissionManager.h>
#include "BackendBridge.h"
#endif

MobileNotificationSyncController::MobileNotificationSyncController(QObject* parent)
    : QObject(parent)
    , m_settings(QStringLiteral("LibreConnect"), QStringLiteral("LibreConnectMobile"))
{
    m_requestedEnabled = m_settings.value(QStringLiteral("notificationSync/enabled"), false).toBool();
    m_enableAttemptPending = m_requestedEnabled;
#ifdef ANDROID_DEVICE
    m_permissionsGranted = PermissionManager::IsNotificationEmitPermissionGranted()
        && PermissionManager::IsNotificationAccessPermissionGranted();
#else
    m_permissionsGranted = true;
#endif
#ifndef ANDROID_DEVICE
    ConnectionManager::AddEventListener(QPointer<QObject>(this));
#endif

    m_pollTimer.setInterval(500);
    connect(&m_pollTimer, &QTimer::timeout, this, &MobileNotificationSyncController::refreshState);
    m_pollTimer.start();

    if (auto* guiApp = qobject_cast<QGuiApplication*>(qApp)) {
        connect(guiApp, &QGuiApplication::applicationStateChanged, this, [this](const Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive) {
                if (!m_pollTimer.isActive()) {
                    m_pollTimer.start();
                }
                refreshState();
            } else {
                m_pollTimer.stop();
            }
        });
    }

    refreshState();
}

void MobileNotificationSyncController::setNotificationSyncEnabled(const bool enabled)
{
    setRequestedEnabled(enabled, true);
    m_enableAttemptPending = enabled;
    m_disableAttemptPending = !enabled;
#ifdef ANDROID_DEVICE
    BackendBridge::SendAction(BackendBridge::kActionToggleNotificationSync, BackendBridge::kExtraEnabled, enabled);
#endif
    refreshState();
}

bool MobileNotificationSyncController::event(QEvent* event)
{
    if (event->type() == ConnectedEvent::Type) {
        const auto* connectedEvent = static_cast<ConnectedEvent*>(event);
        m_connected = connectedEvent->GetResult() == EventResult::SUCCESS;
        if (m_desktopPermissionGranted != true) {
            m_desktopPermissionGranted = true;
            emit permissionStateChanged();
        }
#ifdef ANDROID_DEVICE
        m_permissionsGranted = PermissionManager::IsNotificationEmitPermissionGranted()
            && PermissionManager::IsNotificationAccessPermissionGranted();
#else
        m_permissionsGranted = true;
#endif
        if (m_connected && m_requestedEnabled) {
            m_enableAttemptPending = true;
        }
        if (!m_connected) {
            m_disableAttemptPending = false;
        }
        refreshState();
        return true;
    }

    if (event->type() == DisconnectedEvent::Type) {
        m_connected = false;
        if (m_desktopPermissionGranted != true) {
            m_desktopPermissionGranted = true;
            emit permissionStateChanged();
        }
#ifdef ANDROID_DEVICE
        m_permissionsGranted = PermissionManager::IsNotificationEmitPermissionGranted()
            && PermissionManager::IsNotificationAccessPermissionGranted();
#else
        m_permissionsGranted = true;
#endif
        refreshState();
        return true;
    }

    if (event->type() == ModuleRequestedPermissionGranted::Type) {
        const auto* grantedEvent = static_cast<ModuleRequestedPermissionGranted*>(event);
        if (grantedEvent->GetPermissionType() == PermissionType::Notifications) {
            m_permissionsGranted = true;
            if (m_connected && m_requestedEnabled) {
                m_enableAttemptPending = true;
                refreshState();
            }
        } else if (grantedEvent->GetPermissionType() == PermissionType::DesktopNotifications) {
            if (m_desktopPermissionGranted != true) {
                m_desktopPermissionGranted = true;
                emit permissionStateChanged();
            }
            refreshState();
        }
        return true;
    }

    if (event->type() == ModuleRequestedPermissionRejected::Type) {
        const auto* rejectedEvent = static_cast<ModuleRequestedPermissionRejected*>(event);
        if (rejectedEvent->GetPermissionType() == PermissionType::Notifications) {
            m_permissionsGranted = false;
            if (m_connected && m_requestedEnabled) {
                setRequestedEnabled(false, true);
                m_enableAttemptPending = false;
                m_disableAttemptPending = false;
                refreshState();
            }
        } else if (rejectedEvent->GetPermissionType() == PermissionType::DesktopNotifications) {
            if (m_desktopPermissionGranted != false) {
                m_desktopPermissionGranted = false;
                emit permissionStateChanged();
            }
            refreshState();
        }
        return true;
    }

    return QObject::event(event);
}

void MobileNotificationSyncController::refreshState()
{
#ifdef ANDROID_DEVICE
    const QJsonObject snapshot = BackendBridge::ReadStateSnapshot();
    m_connected = snapshot.value(QStringLiteral("connected")).toBool(false);
    const bool backendEnabled = snapshot.value(QStringLiteral("notificationSyncEnabled")).toBool(false);
    setEnabledState(backendEnabled);
    setBusy(false);

    if (m_requestedEnabled != backendEnabled) {
        setRequestedEnabled(backendEnabled, true);
    }

    if (!m_connected) {
        setStatusMessage(tr("Connect to a desktop device to sync notifications."));
    } else {
        setStatusMessage(backendEnabled
            ? tr("Notification sync is enabled for the connected desktop device.")
            : tr("Notification sync is disabled."));
    }
    return;
#endif

    auto& module = ModulesManager::GetModuleReference<NotificationSyncModule>();
    const ModuleState state = module->GetModuleState();

    if (!m_connected) {
        m_confirmedEnabled = false;
        setEnabledState(m_requestedEnabled);
        setBusy(false);
        setStatusMessage(m_requestedEnabled
            ? tr("Notification sync will start after connecting to the desktop device.")
            : tr("Notification sync is disabled."));
        return;
    }

    if (state == ModuleState::Enabling) {
        setEnabledState(true);
        setBusy(true);
        setStatusMessage(tr("Starting notification sync..."));
        return;
    }

    if (state == ModuleState::Disabling) {
        setEnabledState(false);
        setBusy(true);
        setStatusMessage(tr("Stopping notification sync..."));
        return;
    }

    if (state == ModuleState::Enabled) {
        if (!m_permissionsGranted || !m_desktopPermissionGranted) {
            m_confirmedEnabled = false;
            m_enableAttemptPending = false;
            m_disableAttemptPending = false;
            if (m_requestedEnabled) {
                setRequestedEnabled(false, true);
            }

            setEnabledState(false);
            setBusy(true);
            setStatusMessage(!m_permissionsGranted
                ? tr("Notification sync is waiting for notification permissions on this device.")
                : tr("Notification sync is waiting for the connected desktop device to allow LibreConnect notifications."));
            module->Disable(true);
            return;
        }

        m_confirmedEnabled = true;
        m_enableAttemptPending = false;
        if (!m_requestedEnabled) {
            setRequestedEnabled(true, true);
        }

        if (m_disableAttemptPending) {
            setEnabledState(false);
            setBusy(true);
            setStatusMessage(tr("Stopping notification sync..."));
            module->Disable(true);
            return;
        }

        setEnabledState(true);
        setBusy(false);
        setStatusMessage(tr("Notification sync is enabled for the connected desktop device."));
        return;
    }

    if (state == ModuleState::Disabled) {
        if (m_confirmedEnabled && !m_disableAttemptPending) {
            m_confirmedEnabled = false;
            if (m_requestedEnabled) {
                setRequestedEnabled(false, true);
            }
            m_enableAttemptPending = false;
        }

        if (m_disableAttemptPending) {
            m_confirmedEnabled = false;
            m_disableAttemptPending = false;
            if (m_requestedEnabled) {
                setRequestedEnabled(false, true);
            }
        }

        if (m_requestedEnabled && m_enableAttemptPending) {
            if (!m_permissionsGranted) {
                setEnabledState(m_requestedEnabled);
                setBusy(false);
                setStatusMessage(tr("Notification sync is waiting for notification permissions on this device."));
                return;
            }

            setEnabledState(true);
            setBusy(true);
            setStatusMessage(tr("Starting notification sync..."));
            m_enableAttemptPending = false;
            module->Enable(true);
            return;
        }

        setEnabledState(m_requestedEnabled);
        setBusy(false);
        setStatusMessage(!m_permissionsGranted
            ? tr("Notification sync is waiting for notification permissions on this device.")
            : (!m_desktopPermissionGranted
                ? tr("Notification sync is waiting for the connected desktop device to allow LibreConnect notifications.")
                : tr("Notification sync is disabled.")));
        return;
    }

    setEnabledState(m_requestedEnabled);
    setBusy(false);
    setStatusMessage(!m_permissionsGranted
        ? tr("Notification sync is waiting for notification permissions on this device.")
        : (!m_desktopPermissionGranted
            ? tr("Notification sync is waiting for the connected desktop device to allow LibreConnect notifications.")
            : tr("Notification sync is disabled.")));
}

void MobileNotificationSyncController::setEnabledState(const bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }

    m_enabled = enabled;
    emit enabledChanged();
}

void MobileNotificationSyncController::setBusy(const bool busy)
{
    if (m_busy == busy) {
        return;
    }

    m_busy = busy;
    emit busyChanged();
}

void MobileNotificationSyncController::setStatusMessage(const QString& message)
{
    if (m_statusMessage == message) {
        return;
    }

    m_statusMessage = message;
    emit statusMessageChanged();
}

void MobileNotificationSyncController::setRequestedEnabled(const bool enabled, const bool persist)
{
    if (m_requestedEnabled != enabled) {
        m_requestedEnabled = enabled;
    }

    if (persist) {
        m_settings.setValue(QStringLiteral("notificationSync/enabled"), enabled);
    }
}
