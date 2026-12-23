#include "rawinput.h"
#include "probes.h"

#include <hidsdi.h>
#include <hidpi.h>
#include <hidusage.h>

#include <algorithm>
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

// A controller's HID report: its buttons, sticks, triggers and hat switch, through the device's
// own report descriptor (HidP).
static void DecodeController(HANDLE dev, RawDeviceStats& st, const RAWHID& hid)
{
    if (st.preparsed.empty() && dev) {
        UINT size = 0;
        GetRawInputDeviceInfoW(dev, RIDI_PREPARSEDDATA, nullptr, &size);
        if (size == 0 || size > 64 * 1024) return;
        st.preparsed.resize(size);
        if (GetRawInputDeviceInfoW(dev, RIDI_PREPARSEDDATA, st.preparsed.data(), &size) == (UINT)-1) { st.preparsed.clear(); return; }
    }
    if (st.preparsed.empty() || hid.dwCount == 0) return;
    const PHIDP_PREPARSED_DATA pp = (PHIDP_PREPARSED_DATA)st.preparsed.data();
    HIDP_CAPS caps{};
    if (HidP_GetCaps(pp, &caps) != HIDP_STATUS_SUCCESS) return;
    // The last report of the batch is the current state.
    PCHAR report = (PCHAR)hid.bRawData + (size_t)(hid.dwCount - 1) * hid.dwSizeHid;
    const ULONG reportLen = hid.dwSizeHid;

    USAGE usages[64];
    ULONG n = 64;
    st.padButtons.clear();
    if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, usages, &n, pp, report, reportLen) == HIDP_STATUS_SUCCESS)
        for (ULONG i = 0; i < n; ++i) st.padButtons.push_back(usages[i]);

    USHORT count = caps.NumberInputValueCaps;
    if (count == 0 || count > 64) return;
    HIDP_VALUE_CAPS vc[64];
    if (HidP_GetValueCaps(HidP_Input, vc, &count, pp) != HIDP_STATUS_SUCCESS) return;
    static const USAGE kAxes[6] = { HID_USAGE_GENERIC_X, HID_USAGE_GENERIC_Y, HID_USAGE_GENERIC_Z, HID_USAGE_GENERIC_RX, HID_USAGE_GENERIC_RY, HID_USAGE_GENERIC_RZ };
    st.hat = -1;
    for (USHORT i = 0; i < count; ++i) {
        if (vc[i].UsagePage != HID_USAGE_PAGE_GENERIC) continue;
        const USAGE u = vc[i].IsRange ? vc[i].Range.UsageMin : vc[i].NotRange.Usage;
        ULONG value = 0;
        if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, vc[i].LinkCollection, u, &value, pp, report, reportLen) != HIDP_STATUS_SUCCESS)
            continue;
        const LONG lo = vc[i].LogicalMin, hi = vc[i].LogicalMax;
        if (u == HID_USAGE_GENERIC_HATSWITCH) {
            st.hat = (LONG)value >= lo && (LONG)value <= hi && hi > lo ? (int)(((LONG)value - lo) * 8 / (hi - lo + 1)) : -1;
            continue;
        }
        for (int a = 0; a < 6; ++a)
            if (u == kAxes[a]) {
                // Unsigned ranges (0..65535) and signed ones (-32768..32767) both become -1..1.
                // HidP_GetUsageValue does not sign-extend: a signed field comes back as its raw bits.
                const double span = hi > lo ? (double)hi - lo : 65535.0;
                LONG sv = (LONG)value;
                if (lo < 0 && vc[i].BitSize > 0 && vc[i].BitSize < 32 && (value & (1ul << (vc[i].BitSize - 1))))
                    sv = (LONG)(value | ~((1ul << vc[i].BitSize) - 1));
                const double v = lo < 0 ? (double)sv : (double)value;
                st.axes[a] = (float)std::clamp((v - lo) / span * 2.0 - 1.0, -1.0, 1.0);
                st.hasAxis[a] = true;
            }
    }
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
        // Left and right modifiers apart, for the inspector's keyboard.
        UINT vk = k.VKey;
        if (vk == VK_SHIFT) vk = k.MakeCode == 0x36 ? VK_RSHIFT : VK_LSHIFT;
        else if (vk == VK_CONTROL) vk = (k.Flags & RI_KEY_E0) ? VK_RCONTROL : VK_LCONTROL;
        else if (vk == VK_MENU) vk = (k.Flags & RI_KEY_E0) ? VK_RMENU : VK_LMENU;
        if (vk && vk != 0xFF) {
            if (down) st.keysDown.insert(vk);
            else st.keysDown.erase(vk);
        }
        break;
    }
    case RIM_TYPEMOUSE: {
        st.type = "Mouse";
        const RAWMOUSE& m = ri->data.mouse;
        const USHORT b = m.usButtonFlags;
        press = (b & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN)) != 0;
        if (b) snprintf(line, sizeof(line), "buttons 0x%04X", b);
        else   snprintf(line, sizeof(line), "move %ld,%ld", m.lLastX, m.lLastY);
        static const USHORT kDown[5] = { RI_MOUSE_BUTTON_1_DOWN, RI_MOUSE_BUTTON_2_DOWN, RI_MOUSE_BUTTON_3_DOWN, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_5_DOWN };
        static const USHORT kUp[5] = { RI_MOUSE_BUTTON_1_UP, RI_MOUSE_BUTTON_2_UP, RI_MOUSE_BUTTON_3_UP, RI_MOUSE_BUTTON_4_UP, RI_MOUSE_BUTTON_5_UP };
        for (int i = 0; i < 5; ++i) {
            if (b & kDown[i]) st.buttons |= 1u << i;
            if (b & kUp[i]) st.buttons &= ~(1u << i);
        }
        if (b & (RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) st.wheelTime = now;
        if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE) && (m.lLastX || m.lLastY)) {
            // The path in mouse counts (the inspector zooms to fit its last couple of seconds).
            st.px += (float)m.lLastX;
            st.py += (float)m.lLastY;
            st.trail.push_back({ st.px, st.py, now });
            while (st.trail.size() > 2048) st.trail.pop_front();
        }
        break;
    }
    default:
        st.type = "HID";
        snprintf(line, sizeof(line), "%lu report(s) x %lu bytes", ri->data.hid.dwCount, ri->data.hid.dwSizeHid);
        DecodeController(dev, st, ri->data.hid);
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
