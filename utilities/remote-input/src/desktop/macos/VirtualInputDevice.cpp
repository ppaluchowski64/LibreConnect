#include "VirtualInputDevice.h"

#include <ApplicationServices/ApplicationServices.h>

VirtualInputDevice::VirtualInputDevice(const char* /*deviceName*/) {
    m_source = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    if (m_source) {
        CGEventSourceSetLocalEventsSuppressionInterval(m_source, 0.0);
    }
}

VirtualInputDevice::~VirtualInputDevice() {
    std::lock_guard<std::mutex> lock(m_sourceMutex);
    if (m_source) {
        CFRelease(m_source);
        m_source = nullptr;
    }
}

void VirtualInputDevice::EmitNativeKeyPress(const int nativeKeyCode) {
    std::lock_guard<std::mutex> lock(m_sourceMutex);
    if (!m_source) {
        return;
    }

    CGEventRef event = CGEventCreateKeyboardEvent(
        m_source,
        static_cast<CGKeyCode>(nativeKeyCode),
        true
    );
    if (event) {
        CGEventPost(kCGHIDEventTap, event);
        CFRelease(event);
    }
}

void VirtualInputDevice::EmitNativeKeyRelease(const int nativeKeyCode) {
    std::lock_guard<std::mutex> lock(m_sourceMutex);
    if (!m_source) {
        return;
    }

    CGEventRef event = CGEventCreateKeyboardEvent(
        m_source,
        static_cast<CGKeyCode>(nativeKeyCode),
        false
    );
    if (event) {
        CGEventPost(kCGHIDEventTap, event);
        CFRelease(event);
    }
}
