#include "rawinput.h"
#include "probes.h"

#include <cstdio>

RawInputMonitor g_rawInput;

bool RawInputMonitor::Register(HWND hwnd)
{
    // INPUTSINK: receive input even when the frontend is not focused, so the
    // live stream and the pairing flow work while you type in another window.
    RAWINPUTDEVICE rid[4] = {
        { 0x01, 0x06, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd }, // keyboard
        { 0x01, 0x02, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd }, // mouse
        { 0x01, 0x05, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd }, // gamepad
        { 0x01, 0x04, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd }, // joystick
    };
    return RegisterRawInputDevices(rid, 4, sizeof(RAWINPUTDEVICE)) == TRUE;
}

static std::string DeviceInstanceFromHandle(HANDLE h)
{
    UINT len = 0;
    GetRawInputDeviceInfoW(h, RIDI_DEVICENAME, nullptr, &len);
    if (len == 0) return {};
    std::wstring name(len, L'\0');
    if (GetRawInputDeviceInfoW(h, RIDI_DEVICENAME, name.data(), &len) == (UINT)-1) return {};
    name.resize(wcslen(name.c_str()));
    return InterfacePathToInstanceId(name);
}

void RawInputMonitor::OnInput(HRAWINPUT h, double now)
{
    UINT size = 0;
    GetRawInputData(h, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
    if (size == 0 || size > 4096) return;
    alignas(8) BYTE buf[4096];
    if (GetRawInputData(h, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) != size) return;
    const RAWINPUT* ri = (const RAWINPUT*)buf;

    HANDLE dev = ri->header.hDevice;
    auto& st = devices[dev];
    if (st.instanceId.empty() && dev) st.instanceId = DeviceInstanceFromHandle(dev);
    if (st.instanceId.empty()) st.instanceId = dev ? "(unknown)" : "(injected / no device)";

    char line[160];
    bool press = false;
    switch (ri->header.dwType) {
    case RIM_TYPEKEYBOARD: {
        st.type = "Keyboard";
        const RAWKEYBOARD& k = ri->data.keyboard;
        const bool down = !(k.Flags & RI_KEY_BREAK);
        press = down;
        char keyName[64] = "?";
        LONG lparam = (LONG)(k.MakeCode << 16) | ((k.Flags & RI_KEY_E0) ? (1 << 24) : 0);
        GetKeyNameTextA(lparam, keyName, sizeof(keyName));
        snprintf(line, sizeof(line), "%s %s (vk 0x%02X)", keyName, down ? "down" : "up", k.VKey);
        break;
    }
    case RIM_TYPEMOUSE: {
        st.type = "Mouse";
        const RAWMOUSE& m = ri->data.mouse;
        const USHORT b = m.usButtonFlags;
        press = (b & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN)) != 0;
        if (b) snprintf(line, sizeof(line), "buttons 0x%04X", b);
        else   snprintf(line, sizeof(line), "move %ld,%ld", m.lLastX, m.lLastY);
        break;
    }
    default:
        st.type = "HID";
        snprintf(line, sizeof(line), "%lu report(s) x %lu bytes", ri->data.hid.dwCount, ri->data.hid.dwSizeHid);
        break;
    }
    st.events++;
    st.lastEventTime = now;
    st.last = line;

    if (press) {
        lastPressInstanceId = st.instanceId;
        pressPending = true;
    }
    // Mouse moves are too chatty for the log; keep everything else.
    if (ri->header.dwType != RIM_TYPEMOUSE || ri->data.mouse.usButtonFlags) {
        Log(st.type + "  " + line + "  <- " + st.instanceId);
    }
}

void RawInputMonitor::Log(std::string line)
{
    log.push_back(std::move(line));
    while (log.size() > kLogLines) log.pop_front();
}

void RawInputMonitor::OnDeviceChange(WPARAM arrival, HANDLE h)
{
    if (arrival == GIDC_REMOVAL) {
        auto it = devices.find(h);
        if (it != devices.end()) {
            Log("Removed: " + it->second.instanceId);
            devices.erase(it);
        }
    } else {
        Log("Arrived: " + DeviceInstanceFromHandle(h));
    }
}
