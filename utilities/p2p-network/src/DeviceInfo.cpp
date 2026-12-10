#include <DeviceInfo.h>
#include <asio.hpp>
#include <ConnectionManager.h>
#include <DeviceData.h>
#include <CryptographicIdentityManager.h>
#include <QCoreApplication>
#include <fmt/format.h>
#include <mutex>

#ifdef ANDROID_DEVICE
#include <sys/system_properties.h>
#include <QJniObject>
#include <AndroidContextProvider.h>
#endif

namespace {
struct CachedStaticDeviceInfo {
    std::string deviceName;
    std::string osName;
    std::string osVersion;
    std::string appVersion;
    uuid deviceID{};
    DeviceType deviceType{DeviceType::Unknown};
    bool initialized{false};
};

std::mutex g_staticDeviceInfoMutex;
CachedStaticDeviceInfo g_staticDeviceInfo;

void EnsureStaticDeviceInfoLocked() {
    if (g_staticDeviceInfo.initialized) {
        return;
    }

#ifdef DESKTOP_DEVICE
    g_staticDeviceInfo.deviceName = asio::ip::host_name();
    g_staticDeviceInfo.osName = "Desktop";
    g_staticDeviceInfo.osVersion.clear();
    g_staticDeviceInfo.appVersion = QCoreApplication::applicationVersion().toStdString();
#elif defined(ANDROID_DEVICE)
    char model[PROP_VALUE_MAX]{};
    char manufacturer[PROP_VALUE_MAX]{};
    char osVersion[PROP_VALUE_MAX]{};

    __system_property_get("ro.product.model", model);
    __system_property_get("ro.product.manufacturer", manufacturer);
    __system_property_get("ro.build.version.release", osVersion);
    g_staticDeviceInfo.deviceName = fmt::format("{} {}", manufacturer, model);
    g_staticDeviceInfo.osName = "Android";
    g_staticDeviceInfo.osVersion = osVersion;
    g_staticDeviceInfo.appVersion.clear();

    const QJniObject context = AndroidContextProvider::GetAndroidContext();
    if (context.isValid()) {
        const QJniObject packageManager = context.callObjectMethod(
            "getPackageManager",
            "()Landroid/content/pm/PackageManager;"
        );
        const QJniObject packageName = context.callObjectMethod(
            "getPackageName",
            "()Ljava/lang/String;"
        );
        if (packageManager.isValid() && packageName.isValid()) {
            const QJniObject packageInfo = packageManager.callObjectMethod(
                "getPackageInfo",
                "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;",
                packageName.object<jstring>(),
                0
            );
            if (packageInfo.isValid()) {
                const QJniObject versionName = packageInfo.getObjectField(
                    "versionName",
                    "Ljava/lang/String;"
                );
                if (versionName.isValid()) {
                    g_staticDeviceInfo.appVersion = versionName.toString().toStdString();
                }
            }
        }
    }
#endif

    g_staticDeviceInfo.deviceID = DeviceData::GetDeviceUUID();
    g_staticDeviceInfo.deviceType = DeviceTypeDetector::GetDeviceType();
    g_staticDeviceInfo.initialized = true;
}
}

DeviceInfo DeviceInfo::GetThisDeviceInfo() {
    constexpr std::string_view privateKeyPath{"certs/local/pkey.key"};
    constexpr std::string_view certificatePath{"certs/local/cert.key"};

    if (!CryptographicIdentityManager::IsCertificateValid(certificatePath)) {
        CryptographicIdentityManager::GenerateCertificate(privateKeyPath, certificatePath);
    }

    DeviceInfo device{};
    {
        std::lock_guard<std::mutex> lock(g_staticDeviceInfoMutex);
        EnsureStaticDeviceInfoLocked();
        device.deviceName = g_staticDeviceInfo.deviceName;
        device.osName = g_staticDeviceInfo.osName;
        device.osVersion = g_staticDeviceInfo.osVersion;
        device.appVersion = g_staticDeviceInfo.appVersion;
        device.deviceID = g_staticDeviceInfo.deviceID;
        device.deviceType = g_staticDeviceInfo.deviceType;
    }

    const TCPEndpoint endpoint = ConnectionManager::GetSeekEndpoint();
    device.deviceAddressPort = endpoint.port();
    device.certificateFingerprint = CryptographicIdentityManager::GetCertificateFingerprint(certificatePath);

    return device;
}
