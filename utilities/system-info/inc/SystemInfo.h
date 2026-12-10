#ifndef SYSTEMINFO_H
#define SYSTEMINFO_H

#include <QString>
#include <QtGlobal>
#include <functional>

#ifdef Q_OS_ANDROID
#include <jni.h>
#endif

class SystemInfo {
public:
    static float GetBatteryLevel();
    static bool IsVirtualCameraSupported();
    static QString VirtualCameraUnavailableReason();
    static void SetBatteryLevelChangedCallback(std::function<void(float)> callback);
#ifdef Q_OS_ANDROID
    static void SetAndroidContext(JNIEnv* env, jobject context);
    static void ClearAndroidContext(JNIEnv* env);
    static void OnAndroidBatteryLevelChanged(float level);
#endif
};

#endif // SYSTEMINFO_H
