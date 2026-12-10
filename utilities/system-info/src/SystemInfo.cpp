#include <QCoreApplication>
#include <QtGlobal>
#include <atomic>
#include <mutex>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

#ifdef Q_OS_LINUX
#include <QDir>
#include <QFile>
#include <QStringList>
#include <QTextStream>
#endif

#ifdef Q_OS_MAC
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/ps/IOPSKeys.h>
#endif

#ifdef Q_OS_ANDROID
#include <QGuiApplication>
#include <QJniObject>
#include <AndroidContextProvider.h>
#endif

#include <SystemInfo.h>

#ifdef Q_OS_WIN
namespace
{
using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);

bool IsWindows11OrGreater()
{
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
        return false;
    }

    const auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtlGetVersion == nullptr) {
        return false;
    }

    OSVERSIONINFOW versionInfo{};
    versionInfo.dwOSVersionInfoSize = sizeof(versionInfo);
    if (rtlGetVersion(&versionInfo) != 0) {
        return false;
    }

    return versionInfo.dwMajorVersion > 10
        || (versionInfo.dwMajorVersion == 10 && versionInfo.dwBuildNumber >= 22000);
}
}
#endif

namespace {
std::mutex g_batteryCallbackMutex;
std::function<void(float)> g_batteryChangedCallback;
#ifdef Q_OS_ANDROID
std::atomic<float> g_cachedAndroidBatteryLevel{-1.0f};
#endif
}

#ifdef Q_OS_ANDROID
namespace
{
std::mutex g_androidContextMutex;
JavaVM* g_androidContextVm = nullptr;
jobject g_androidContextGlobal = nullptr;

float TryGetBatteryLevelFromCachedContext()
{
    JavaVM* vm = nullptr;
    jobject contextGlobal = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_androidContextMutex);
        vm = g_androidContextVm;
        contextGlobal = g_androidContextGlobal;
    }

    if (!vm || !contextGlobal) {
        return -1;
    }

    JNIEnv* env = nullptr;
    bool attachedHere = false;
    const jint envStatus = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envStatus == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
            return -1;
        }
        attachedHere = true;
    } else if (envStatus != JNI_OK || !env) {
        return -1;
    }

    float batteryLevel = -1;
    const jobject localContext = env->NewLocalRef(contextGlobal);
    if (localContext) {
        jclass contextClass = env->FindClass("android/content/Context");
        if (contextClass) {
            const jfieldID batteryServiceField = env->GetStaticFieldID(
                contextClass,
                "BATTERY_SERVICE",
                "Ljava/lang/String;"
            );
            const jmethodID getSystemServiceMethod = env->GetMethodID(
                contextClass,
                "getSystemService",
                "(Ljava/lang/String;)Ljava/lang/Object;"
            );

            if (batteryServiceField && getSystemServiceMethod) {
                const auto batteryServiceString = static_cast<jstring>(env->GetStaticObjectField(contextClass, batteryServiceField));
                const jobject batteryManager = env->CallObjectMethod(localContext, getSystemServiceMethod, batteryServiceString);

                if (batteryServiceString) {
                    env->DeleteLocalRef(batteryServiceString);
                }

                if (batteryManager) {
                    jclass batteryManagerClass = env->FindClass("android/os/BatteryManager");
                    if (batteryManagerClass) {
                        const jfieldID capacityField = env->GetStaticFieldID(batteryManagerClass, "BATTERY_PROPERTY_CAPACITY", "I");
                        const jmethodID getIntPropertyMethod = env->GetMethodID(batteryManagerClass, "getIntProperty", "(I)I");

                        if (capacityField && getIntPropertyMethod) {
                            const jint capacityProperty = env->GetStaticIntField(batteryManagerClass, capacityField);
                            const jint level = env->CallIntMethod(batteryManager, getIntPropertyMethod, capacityProperty);
                            batteryLevel = static_cast<float>(level);
                        }

                        env->DeleteLocalRef(batteryManagerClass);
                    }

                    env->DeleteLocalRef(batteryManager);
                }
            }

            env->DeleteLocalRef(contextClass);
        }

        env->DeleteLocalRef(localContext);
    }

    if (attachedHere) {
        vm->DetachCurrentThread();
    }

    return batteryLevel;
}
}
#endif

float SystemInfo::GetBatteryLevel() {
#if defined(Q_OS_WIN)
    SYSTEM_POWER_STATUS status;
    if (GetSystemPowerStatus(&status)) {
        if (status.BatteryLifePercent != 255) {
            return status.BatteryLifePercent;
        }
    }
#elif defined(Q_OS_ANDROID)
    const float pushedLevel = g_cachedAndroidBatteryLevel.load(std::memory_order_acquire);
    if (pushedLevel >= 0.0f) {
        return pushedLevel;
    }

    const float cachedContextResult = TryGetBatteryLevelFromCachedContext();
    if (cachedContextResult >= 0) {
        g_cachedAndroidBatteryLevel.store(cachedContextResult, std::memory_order_release);
        return cachedContextResult;
    }

    const QJniObject context = AndroidContextProvider::GetAndroidContext();
    if (!context.isValid()) return -1;

    const QJniObject batteryServiceString = QJniObject::getStaticObjectField<jstring>(
        "android/content/Context", "BATTERY_SERVICE"
    );

    const QJniObject batteryManager = context.callObjectMethod(
        "getSystemService",
        "(Ljava/lang/String;)Ljava/lang/Object;",
        batteryServiceString.object<jstring>()
    );

    if (batteryManager.isValid()) {
        const jint level = batteryManager.callMethod<jint>("getIntProperty", "(I)I", 4);
        const float fLevel = static_cast<float>(level);
        if (fLevel >= 0.0f) {
            g_cachedAndroidBatteryLevel.store(fLevel, std::memory_order_release);
        }
        return fLevel;
    }
#elif defined(Q_OS_LINUX)
    QDir dir("/sys/class/power_supply");
    QStringList batteries = dir.entryList(QStringList() << "BAT*", QDir::Dirs);

    if (!batteries.isEmpty()) {
        QFile file("/sys/class/power_supply/" + batteries.first() + "/capacity");
        if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
            QTextStream in(&file);
            QString line = in.readLine();
            file.close();
            return line.toInt();
        }
    }

#elif defined(Q_OS_MAC)
    int capacity = -1;
    CFTypeRef blob = IOPSCopyPowerSourcesInfo();
    if (!blob) {
        return -1;
    }
    CFArrayRef sources = IOPSCopyPowerSourcesList(blob);
    if (sources) {
        if (CFArrayGetCount(sources) > 0) {
            CFDictionaryRef pSource = IOPSGetPowerSourceDescription(blob, CFArrayGetValueAtIndex(sources, 0));
            if (pSource) {
                CFNumberRef currentCapacity = (CFNumberRef)CFDictionaryGetValue(pSource, CFSTR(kIOPSCurrentCapacityKey));
                CFNumberRef maxCapacity = (CFNumberRef)CFDictionaryGetValue(pSource, CFSTR(kIOPSMaxCapacityKey));

                if (currentCapacity && maxCapacity) {
                    int cur = 0, max = 0;
                    CFNumberGetValue(currentCapacity, kCFNumberIntType, &cur);
                    CFNumberGetValue(maxCapacity, kCFNumberIntType, &max);
                    if (max > 0) capacity = (cur * 100) / max;
                }
            }
        }
        CFRelease(sources);
    }

    CFRelease(blob);
    return capacity;
#endif

    return -1;
}

bool SystemInfo::IsVirtualCameraSupported()
{
#if defined(Q_OS_WIN)
    return IsWindows11OrGreater();
#elif defined(Q_OS_MAC) || defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
    return false;
#else
    return true;
#endif
}

QString SystemInfo::VirtualCameraUnavailableReason()
{
#if defined(Q_OS_WIN)
    return QCoreApplication::translate("SystemInfo", "Virtual cameras are only supported on Windows 11 or newer.");
#elif defined(Q_OS_MAC)
    return QCoreApplication::translate("SystemInfo", "Virtual Camera is not supported on macOS.");
#elif defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
    return QCoreApplication::translate("SystemInfo", "Virtual Camera is only available in the desktop app.");
#else
    return QString();
#endif
}

void SystemInfo::SetBatteryLevelChangedCallback(std::function<void(float)> callback)
{
    std::lock_guard<std::mutex> lock(g_batteryCallbackMutex);
    g_batteryChangedCallback = std::move(callback);
}

#ifdef Q_OS_ANDROID
void SystemInfo::OnAndroidBatteryLevelChanged(const float level)
{
    if (level < 0.0f) {
        return;
    }

    const float prev = g_cachedAndroidBatteryLevel.exchange(level, std::memory_order_acq_rel);
    if (prev == level) {
        return;
    }

    std::function<void(float)> cb;
    {
        std::lock_guard<std::mutex> lock(g_batteryCallbackMutex);
        cb = g_batteryChangedCallback;
    }
    if (cb) {
        cb(level);
    }
}

void SystemInfo::SetAndroidContext(JNIEnv* env, jobject context)
{
    if (!env || !context) {
        return;
    }

    env->GetJavaVM(&g_androidContextVm);

    jobject applicationContext = nullptr;
    jclass contextClass = env->GetObjectClass(context);
    if (contextClass) {
        const jmethodID getApplicationContextMethod = env->GetMethodID(
            contextClass,
            "getApplicationContext",
            "()Landroid/content/Context;"
        );
        if (getApplicationContextMethod) {
            applicationContext = env->CallObjectMethod(context, getApplicationContextMethod);
        }
        env->DeleteLocalRef(contextClass);
    }

    std::lock_guard<std::mutex> lock(g_androidContextMutex);
    if (g_androidContextGlobal) {
        env->DeleteGlobalRef(g_androidContextGlobal);
        g_androidContextGlobal = nullptr;
    }

    jobject contextToStore = applicationContext ? applicationContext : context;
    g_androidContextGlobal = env->NewGlobalRef(contextToStore);

    if (applicationContext) {
        env->DeleteLocalRef(applicationContext);
    }
}

void SystemInfo::ClearAndroidContext(JNIEnv* env)
{
    std::lock_guard<std::mutex> lock(g_androidContextMutex);
    if (env && g_androidContextGlobal) {
        env->DeleteGlobalRef(g_androidContextGlobal);
    }

    g_androidContextGlobal = nullptr;
    g_androidContextVm = nullptr;
}
#endif
