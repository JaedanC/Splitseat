#include "gamepads.h"

#include <windows.h>
#include <cfgmgr32.h>
#include <setupapi.h>

#include <multiseat/strings.h>

namespace gamepads {
namespace {

// GUID_DEVINTERFACE_XUSB: the interface XInput opens (xusb22, or xinputhid for HID controllers).
const GUID kXusb = { 0xEC87F1E3, 0xC13B, 0x4100, { 0xB5, 0xF7, 0x8B, 0x84, 0xD5, 0x42, 0x60, 0xCB } };
constexpr DWORD kGetLedState = 0x8000E008; // in: u16 version 0x0101, u8 index; out: u16 version, u8 LED
constexpr DWORD kSetState = 0x8000A010;    // in: u8 index, u8 LED, u8 rumble L, u8 rumble R, u8 flags (1 = LED)
constexpr DWORD kPowerOff = 0x8000A01C;    // in: u16 version 0x0101, u8 index (xinput1_4 PowerOffController)
constexpr BYTE kLedOff = 0;

std::string DeviceId(DEVINST d)
{
    wchar_t b[MAX_DEVICE_ID_LEN + 1] = {};
    if (CM_Get_Device_IDW(d, b, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) return {};
    std::string s = Utf8(std::wstring(b));
    for (auto& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

HANDLE Open(const std::wstring& path, std::string* error)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE && error) *error = "cannot open the controller: error " + std::to_string(GetLastError());
    return h;
}

} // namespace

std::vector<Pad> Enumerate()
{
    std::vector<Pad> out;
    HDEVINFO set = SetupDiGetClassDevsW(&kXusb, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return out;
    SP_DEVICE_INTERFACE_DATA iface{ sizeof(iface) };
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &kXusb, i, &iface); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        SP_DEVINFO_DATA dev{ sizeof(dev) };
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, &dev)) continue;
        Pad p;
        p.path = detail->DevicePath;
        p.hidInstance = DeviceId(dev.DevInst);
        for (DEVINST cur = dev.DevInst, parent = 0; CM_Get_Parent(&parent, cur, 0) == CR_SUCCESS; cur = parent) {
            const std::string id = DeviceId(parent);
            if (id.empty() || id.rfind("HTREE\\", 0) == 0) break;
            p.ancestors.push_back(id);
        }
        out.push_back(std::move(p));
    }
    SetupDiDestroyDeviceInfoList(set);
    return out;
}

int ReadPlayer(const std::wstring& path, std::string* error)
{
    HANDLE h = Open(path, error);
    if (h == INVALID_HANDLE_VALUE) return -1;
    BYTE in[3] = { 0x01, 0x01, 0 }, out[3] = {};
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, kGetLedState, in, sizeof(in), out, sizeof(out), &got, nullptr);
    const DWORD e = GetLastError();
    CloseHandle(h);
    if (!ok) {
        if (error) *error = "cannot read its player light: error " + std::to_string(e);
        return -1;
    }
    // XUSB LED states: 2-5 = player 1-4 flashing (being assigned), 6-9 = player 1-4 on.
    const BYTE led = out[2];
    if (led >= 6 && led <= 9) return led - 5;
    if (led >= 2 && led <= 5) return led - 1;
    return 0;
}

bool PowerOff(const std::wstring& path, std::string* error)
{
    HANDLE h = Open(path, error);
    if (h == INVALID_HANDLE_VALUE) return false;
    BYTE in[3] = { 0x01, 0x01, 0 }; // version 0x0101, device index
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, kPowerOff, in, sizeof(in), nullptr, 0, &got, nullptr);
    const DWORD e = GetLastError();
    CloseHandle(h);
    if (!ok && error) *error = "cannot switch it off: error " + std::to_string(e);
    return ok != FALSE;
}

bool ClearPlayer(const std::wstring& path, std::string* error)
{
    HANDLE h = Open(path, error);
    if (h == INVALID_HANDLE_VALUE) return false;
    BYTE state[5] = { 0, kLedOff, 0, 0, 1 }; // LED only: the rumble bytes are ignored
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, kSetState, state, sizeof(state), nullptr, 0, &got, nullptr);
    const DWORD e = GetLastError();
    CloseHandle(h);
    if (!ok && error) *error = "cannot clear its player light: error " + std::to_string(e);
    return ok != FALSE;
}

} // namespace gamepads
