#ifndef VIRTUAL_INPUT_DEVICE_H
#define VIRTUAL_INPUT_DEVICE_H

#ifdef __linux__

    #include <sys/types.h>

#elif __APPLE__

    #include <CoreGraphics/CoreGraphics.h>
    #include <mutex>

#endif

class VirtualInputDevice {
    protected:
        explicit VirtualInputDevice(const char* deviceName);
        virtual ~VirtualInputDevice();

        void EmitNativeKeyPress(int nativeKeyCode);
        void EmitNativeKeyRelease(int nativeKeyCode);

    private:
    #ifdef __linux__

        int m_uinput_fd = -1;

        [[nodiscard]] ssize_t SendKeyEvent(int keyCode, int value) const;

    #elif __APPLE__

        std::mutex m_sourceMutex;
        CGEventSourceRef m_source = nullptr;

    #endif
};

#endif // VIRTUAL_INPUT_DEVICE_H
