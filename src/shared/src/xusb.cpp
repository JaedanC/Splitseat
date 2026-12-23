#include <multiseat/xusb.h>

#include <setupapi.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>

#include <cctype>
#include <cstdio>

namespace multiseat::xusb {

namespace {
const GUID kXusbInterface = { 0xec87f1e3, 0xc13b, 0x4100, { 0xb5, 0xf7, 0x8b, 0x84, 0xd5, 0x42, 0x60, 0xcb } };
constexpr DWORD kGetState = 0x8000E00C; // in: u16 version 0x0101, u8 index; out: 29 bytes (xusb.h)

std::string UpperNarrow(const wchar_t* w)
{
    std::string s;
    for (; *w; ++w) s.push_back((char)toupper(*w < 128 ? (char)*w : '?'));
    return s;
}
} // namespace

std::vector<Device> Enumerate()
{
    std::vector<Device> out;
    HDEVINFO set = SetupDiGetClassDevsW(&kXusbInterface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return out;
    SP_DEVICE_INTERFACE_DATA iface{ sizeof(iface) };
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &kXusbInterface, i, &iface); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        std::vector<BYTE> buf(need);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(*detail);
        SP_DEVINFO_DATA dev{ sizeof(dev) };
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, &dev)) continue;
        Device d;
        d.path = detail->DevicePath;
        wchar_t inst[512] = {};
        if (SetupDiGetDeviceInstanceIdW(set, &dev, inst, 511, nullptr)) d.instanceId = UpperNarrow(inst);
        GUID g{};
        DEVPROPTYPE type = 0;
        if (SetupDiGetDevicePropertyW(set, &dev, &DEVPKEY_Device_ContainerId, &type, (BYTE*)&g, sizeof(g), nullptr, 0) && type == DEVPROP_TYPE_GUID) {
            char s[40];
            snprintf(s, sizeof(s), "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1],
                     g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
            d.containerId = s;
        }
        out.push_back(std::move(d));
    }
    SetupDiDestroyDeviceInfoList(set);
    return out;
}

HANDLE Open(const std::wstring& path)
{
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
}

bool ReadState(HANDLE h, State& out)
{
    BYTE in[3] = { 0x01, 0x01, 0 }, r[29] = {};
    DWORD got = 0;
    out = State{};
    if (!DeviceIoControl(h, kGetState, in, sizeof(in), r, sizeof(r), &got, nullptr) || got < 23) return false;
    auto u16 = [&](int o) { return (WORD)(r[o] | (r[o + 1] << 8)); };
    out.connected = r[2] == 1;
    out.packet = (DWORD)r[4] | ((DWORD)r[5] << 8) | ((DWORD)r[6] << 16) | ((DWORD)r[7] << 24);
    out.buttons = u16(11);
    out.leftTrigger = r[13];
    out.rightTrigger = r[14];
    out.lx = (SHORT)u16(15);
    out.ly = (SHORT)u16(17);
    out.rx = (SHORT)u16(19);
    out.ry = (SHORT)u16(21);
    return true;
}

bool ReadStateOnce(const std::wstring& path, State& out)
{
    const HANDLE h = Open(path);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = ReadState(h, out);
    CloseHandle(h);
    return ok;
}

bool InUse(const State& s, const State* b)
{
    auto pushed = [](SHORT v) { return v > 9000 || v < -9000; };
    if (s.buttons || s.leftTrigger > 30 || s.rightTrigger > 30 || pushed(s.lx) || pushed(s.ly) || pushed(s.rx) || pushed(s.ry)) return true;
    if (!b) return false;
    auto moved = [](int a, int c, int by) { return a - c > by || c - a > by; };
    return s.buttons != b->buttons || moved(s.leftTrigger, b->leftTrigger, 12) || moved(s.rightTrigger, b->rightTrigger, 12) ||
           moved(s.lx, b->lx, 3000) || moved(s.ly, b->ly, 3000) || moved(s.rx, b->rx, 3000) || moved(s.ry, b->ry, 3000);
}

} // namespace multiseat::xusb
