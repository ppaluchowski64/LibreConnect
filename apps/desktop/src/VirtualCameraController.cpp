#include "VirtualCameraController.h"
#include <ModulesManager.h>
#include <SystemInfo.h>
#include <regex>

VirtualCameraController::VirtualCameraController(QObject* parent)
    : QObject(parent)
{
    m_available = SystemInfo::IsVirtualCameraSupported();
    if (!m_available) {
        m_unavailableReason = SystemInfo::VirtualCameraUnavailableReason();
        m_statusMessage = m_unavailableReason;
        return;
    }

    m_pollTimer.setInterval(1000);
    connect(&m_pollTimer, &QTimer::timeout, this, &VirtualCameraController::refreshAvailableCameras);
    m_pollTimer.start();

    refreshAvailableCameras();
}

void VirtualCameraController::setSelectedCameraIndex(const int selectedCameraIndex)
{
    if (m_selectedCameraIndex == selectedCameraIndex) {
        return;
    }

    m_selectedCameraIndex = selectedCameraIndex;
    emit selectedCameraIndexChanged();

    rebuildFormatList();
}

void VirtualCameraController::setSelectedFormatIndex(const int selectedFormatIndex)
{
    if (m_selectedFormatIndex == selectedFormatIndex) {
        return;
    }

    m_selectedFormatIndex = selectedFormatIndex;
    emit selectedFormatIndexChanged();
}

void VirtualCameraController::setVirtualCameraEnabled(const bool enabled)
{
    if (!m_available) {
        setEnabledState(false);
        setBusy(false);
        setStatusMessage(m_unavailableReason);
        return;
    }

    auto& module = ModulesManager::GetModuleReference<NetworkCameraModule>();

    if (!enabled) {
        setEnabledState(false);
        setBusy(true);
        setStatusMessage(tr("Stopping virtual camera..."));
        module->Disable(true);
        return;
    }

    if (m_selectedCameraIndex < 0 || m_selectedCameraIndex >= static_cast<int>(m_cameraSpecifications.size())) {
        setStatusMessage(tr("Select a camera before enabling the virtual camera."));
        return;
    }

    const CameraSpecification& camera = m_cameraSpecifications.at(m_selectedCameraIndex);
    if (m_selectedFormatIndex < 0 || m_selectedFormatIndex >= static_cast<int>(camera.formats.size())) {
        setStatusMessage(tr("Select a format before enabling the virtual camera."));
        return;
    }

    const std::string cleanedDescription = std::regex_replace(camera.description, std::regex(R"(\s\(\d+\)$)"), "");
    const std::string cameraName = fmt::format("{}'s {}", ConnectionManager::GetPeerDeviceName(), cleanedDescription);
    const CameraFormat& format = camera.formats.at(m_selectedFormatIndex);

    const CameraSettings settings(
        cameraName,
        true,
        format.width,
        format.height,
        format.framerate,
        VCAM_FORMAT_NV12,
        camera.id
    );

    module->SetCameraSettings(settings);
    setEnabledState(true);
    setBusy(true);
    setStatusMessage(tr("Starting virtual camera..."));
    module->Enable(true);
}

bool VirtualCameraController::cameraFlipped() const
{
    if (!m_available) {
        return false;
    }

    auto& module = ModulesManager::GetModuleReference<NetworkCameraModule>();
    return module->IsCameraFlipped();
}

void VirtualCameraController::flipCamera()
{
    if (!m_available) {
        return;
    }

    auto& module = ModulesManager::GetModuleReference<NetworkCameraModule>();
    module->FlipCamera();
    emit cameraFlippedChanged();
}

void VirtualCameraController::refreshAvailableCameras()
{
    if (!m_available) {
        return;
    }

    auto& module = ModulesManager::GetModuleReference<NetworkCameraModule>();
    m_cameraSpecifications = module->GetCamerasSpecification();
    if (m_cameraSpecifications.empty() && ConnectionManager::GetConnectionState() == ConnectionState::CONNECTED) {
        module->RequestCamerasSpecificationRefresh();
    }

    rebuildCameraDescriptions();
    refreshState();
}

void VirtualCameraController::refreshState()
{
    const auto& module = ModulesManager::GetModuleReference<NetworkCameraModule>();
    const ModuleState state = module->GetModuleState();

    if (state == ModuleState::Disabled) {
        if (!m_cameraDescriptions.isEmpty() && m_pollTimer.interval() != 3000) {
            m_pollTimer.setInterval(3000);
        } else if (m_cameraDescriptions.isEmpty() && m_pollTimer.interval() != 1000) {
            m_pollTimer.setInterval(1000);
        }
    } else if (m_pollTimer.interval() != 1000) {
        m_pollTimer.setInterval(1000);
    }

    if (state == ModuleState::Enabled) {
        setEnabledState(true);
        setBusy(false);
        setStatusMessage(tr("Virtual camera is enabled."));
        return;
    }

    if (state == ModuleState::Enabling) {
        setEnabledState(true);
        setBusy(true);
        setStatusMessage(tr("Starting virtual camera..."));
        return;
    }

    if (state == ModuleState::Disabling) {
        setEnabledState(false);
        setBusy(true);
        setStatusMessage(tr("Stopping virtual camera..."));
        return;
    }

    if (!m_cameraDescriptions.isEmpty()) {
        if (state == ModuleState::Disabled) {
            setEnabledState(false);
            setBusy(false);
            setStatusMessage(tr("Select a camera and format, then enable the virtual camera."));
        }
        return;
    }

    if (state == ModuleState::Disabled) {
        setEnabledState(false);
        setBusy(false);
        setStatusMessage(tr("No cameras have been reported by the connected device yet."));
    }
}

void VirtualCameraController::rebuildCameraDescriptions()
{
    QStringList descriptions;
    descriptions.reserve(static_cast<qsizetype>(m_cameraSpecifications.size()));

    int defaultIndex = -1;
    for (int i = 0; i < static_cast<int>(m_cameraSpecifications.size()); ++i) {
        const CameraSpecification& specification = m_cameraSpecifications.at(i);
        QString description = QString::fromStdString(specification.description);
        if (specification.isDefault) {
            description += QStringLiteral(" (Default)");
            if (defaultIndex < 0) {
                defaultIndex = i;
            }
        }

        descriptions.append(description);
    }

    if (m_cameraDescriptions != descriptions) {
        m_cameraDescriptions = descriptions;
        emit cameraDescriptionsChanged();
    }

    if (m_cameraSpecifications.empty()) {
        if (m_selectedCameraIndex != -1) {
            m_selectedCameraIndex = -1;
            emit selectedCameraIndexChanged();
        }
        rebuildFormatList();
        return;
    }

    if (m_selectedCameraIndex < 0 || m_selectedCameraIndex >= static_cast<int>(m_cameraSpecifications.size())) {
        m_selectedCameraIndex = defaultIndex >= 0 ? defaultIndex : 0;
        emit selectedCameraIndexChanged();
    }

    rebuildFormatList();
}

#include <numeric>

static QString getAspectRatio(int w, int h) {
    if (w == 0 || h == 0) return QStringLiteral("Unknown");
    double r = static_cast<double>(w) / h;
    if (std::abs(r - 16.0 / 9.0) < 0.05) return QStringLiteral("16:9");
    if (std::abs(r - 4.0 / 3.0) < 0.05) return QStringLiteral("4:3");
    if (std::abs(r - 16.0 / 10.0) < 0.05) return QStringLiteral("16:10");
    if (std::abs(r - 1.0) < 0.05) return QStringLiteral("1:1");
    int d = std::gcd(w, h);
    return QStringLiteral("%1:%2").arg(w / d).arg(h / d);
}

void VirtualCameraController::rebuildFormatList()
{
    QVariantList newList;

    if (m_selectedCameraIndex >= 0 && m_selectedCameraIndex < static_cast<int>(m_cameraSpecifications.size())) {
        const std::vector<CameraFormat>& formats = m_cameraSpecifications.at(m_selectedCameraIndex).formats;
        newList.reserve(static_cast<qsizetype>(formats.size()));

        for (int i = 0; i < static_cast<int>(formats.size()); ++i) {
            const CameraFormat& format = formats.at(i);
            QVariantMap map;
            map.insert(QStringLiteral("index"), i);
            map.insert(QStringLiteral("width"), format.width);
            map.insert(QStringLiteral("height"), format.height);
            map.insert(QStringLiteral("fps"), format.framerate);
            map.insert(QStringLiteral("aspectRatio"), getAspectRatio(format.width, format.height));
            map.insert(QStringLiteral("label"), QStringLiteral("%1 \u00D7 %2").arg(format.width).arg(format.height));
            newList.append(map);
        }
    }

    if (m_formatList != newList) {
        m_formatList = newList;
        emit formatListChanged();
    }

    const int newIndex = newList.isEmpty() ? -1 : 0;
    if (m_selectedFormatIndex < 0 || m_selectedFormatIndex >= newList.size()) {
        if (m_selectedFormatIndex != newIndex) {
            m_selectedFormatIndex = newIndex;
            emit selectedFormatIndexChanged();
        }
    }
}

void VirtualCameraController::setEnabledState(const bool enabled)
{
    if (m_enabled == enabled) {
        return;
    }

    m_enabled = enabled;
    emit enabledChanged();
}

void VirtualCameraController::setBusy(const bool busy)
{
    if (m_busy == busy) {
        return;
    }

    m_busy = busy;
    emit busyChanged();
}

void VirtualCameraController::setStatusMessage(const QString& statusMessage)
{
    if (m_statusMessage == statusMessage) {
        return;
    }

    m_statusMessage = statusMessage;
    emit statusMessageChanged();
}
