#include <multiseat/vinput_client.h>

#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace multiseat {

namespace {

std::string Win32Message(const char* what, DWORD e)
{
    char buf[512] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, buf, sizeof(buf), nullptr);
    for (size_t n = strlen(buf); n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'); --n) buf[n - 1] = 0;
    char out[700];
    snprintf(out, sizeof(out), "%s: %s (0x%08lX)", what, buf[0] ? buf : "unknown error", e);
    return out;
}

} // namespace

bool AsciiToHidUsage(char c, UCHAR& usage, bool& shift)
{
    static const char* kRow1 = "1234567890";
    static const char* kRow1Shift = "!@#$%^&*()";
    static const char kPunct[] = { '-', '=', '[', ']', '\\', ';', '\'', '`', ',', '.', '/' };
    static const char kPunctShift[] = { '_', '+', '{', '}', '|', ':', '"', '~', '<', '>', '?' };
    static const UCHAR kPunctUsage[] = { 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38 };
    shift = false;
    if (c >= 'a' && c <= 'z') { usage = (UCHAR)(0x04 + c - 'a'); return true; }
    if (c >= 'A' && c <= 'Z') { usage = (UCHAR)(0x04 + c - 'A'); shift = true; return true; }
    if (c) {
        if (const char* p = strchr(kRow1, c)) { usage = (UCHAR)(0x1E + (p - kRow1)); return true; }
        if (const char* p = strchr(kRow1Shift, c)) { usage = (UCHAR)(0x1E + (p - kRow1Shift)); shift = true; return true; }
    }
    for (size_t i = 0; i < sizeof(kPunct); ++i) {
        if (c == kPunct[i]) { usage = kPunctUsage[i]; return true; }
        if (c == kPunctShift[i]) { usage = kPunctUsage[i]; shift = true; return true; }
    }
    if (c == ' ') { usage = 0x2C; return true; }
    if (c == '\n') { usage = 0x28; return true; }
    if (c == '\t') { usage = 0x2B; return true; }
    return false;
}

VInputClient::~VInputClient() { Close(); }

void VInputClient::Close()
{
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
}

VInputState VInputClient::Open()
{
    Close();
    VInputState state = VInputState::NotInstalled;
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_MULTISEAT_VINPUT, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA iface{ sizeof(iface) };
    if (set != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &GUID_DEVINTERFACE_MULTISEAT_VINPUT, 0, &iface)) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        std::vector<BYTE> buf(need);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, nullptr)) {
            h_ = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h_ != INVALID_HANDLE_VALUE) {
                state = VInputState::Ready;
                error_.clear();
            } else if (GetLastError() == ERROR_ACCESS_DENIED) {
                state = VInputState::AccessDenied;
                error_ = "The virtual input driver only accepts Administrators.";
            } else {
                error_ = Win32Message("Opening the virtual input driver failed", GetLastError());
            }
        }
    } else {
        error_ = "The Splitseat virtual input driver is not installed (or not started).";
    }
    if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set);
    return state;
}

bool VInputClient::Ioctl(DWORD code, const void* in, DWORD inLen, void* out, DWORD outLen)
{
    DWORD got = 0;
    if (h_ != INVALID_HANDLE_VALUE && DeviceIoControl(h_, code, const_cast<void*>(in), inLen, out, outLen, &got, nullptr)) return true;
    const DWORD e = h_ == INVALID_HANDLE_VALUE ? ERROR_INVALID_HANDLE : GetLastError();
    if (e == ERROR_ALREADY_EXISTS) error_ = "A virtual device of that kind with that index already exists.";
    else if (e == ERROR_NOT_FOUND) error_ = "No virtual device with that id.";
    else if (e == ERROR_NO_SYSTEM_RESOURCES || e == ERROR_NOT_ENOUGH_MEMORY) error_ = "All virtual device slots are in use.";
    else error_ = Win32Message("Virtual input request failed", e);
    return false;
}

bool VInputClient::List(std::vector<MSVI_DEVICE_INFO>& out)
{
    MSVI_LIST_OUT list{};
    out.clear();
    if (!Ioctl(IOCTL_MSVI_LIST, nullptr, 0, &list, sizeof(list))) return false;
    out.assign(list.Devices, list.Devices + list.Count);
    return true;
}

ULONG VInputClient::Create(ULONG kind, ULONG index)
{
    MSVI_CREATE_IN in{ kind, index };
    ULONG id = 0;
    return Ioctl(IOCTL_MSVI_CREATE, &in, sizeof(in), &id, sizeof(id)) ? id : 0;
}

bool VInputClient::Destroy(ULONG id)
{
    MSVI_DESTROY_IN in{ id };
    return Ioctl(IOCTL_MSVI_DESTROY, &in, sizeof(in));
}

bool VInputClient::SendReport(ULONG id, const UCHAR* data, ULONG len)
{
    MSVI_REPORT_IN r{};
    r.Id = id;
    r.Length = len;
    memcpy(r.Data, data, len);
    return Ioctl(IOCTL_MSVI_REPORT, &r, sizeof(r));
}

bool VInputClient::KeyReport(ULONG id, UCHAR modifiers, UCHAR key)
{
    const UCHAR r[MSVI_KEYBOARD_REPORT_LEN] = { MSVI_REPORT_ID_KEYBOARD, modifiers, 0, key, 0, 0, 0, 0, 0 };
    return SendReport(id, r, sizeof(r));
}

bool VInputClient::MouseReport(ULONG id, UCHAR buttons, int dx, int dy, int wheel)
{
    const UCHAR r[MSVI_MOUSE_REPORT_LEN] = { MSVI_REPORT_ID_MOUSE, buttons, (UCHAR)(signed char)dx, (UCHAR)(signed char)dy, (UCHAR)(signed char)wheel };
    return SendReport(id, r, sizeof(r));
}

bool VInputClient::TypeText(ULONG id, const std::string& text, const std::atomic<bool>* cancel)
{
    for (char c : text) {
        if (cancel && *cancel) return true;
        UCHAR usage;
        bool shift;
        if (!AsciiToHidUsage(c, usage, shift)) continue; // unsupported characters are skipped
        if (!KeyReport(id, shift ? 0x02 : 0, usage)) return false;
        Sleep(12);
        if (!KeyReport(id, 0, 0)) return false;
        Sleep(12);
    }
    return true;
}

bool VInputClient::PressCombo(ULONG id, const std::string& combo)
{
    struct Named { const char* name; UCHAR usage; };
    static const Named kKeys[] = {
        { "enter", 0x28 }, { "esc", 0x29 }, { "escape", 0x29 }, { "backspace", 0x2A }, { "tab", 0x2B }, { "space", 0x2C },
        { "delete", 0x4C }, { "del", 0x4C }, { "home", 0x4A }, { "end", 0x4D }, { "pageup", 0x4B }, { "pagedown", 0x4E },
        { "right", 0x4F }, { "left", 0x50 }, { "down", 0x51 }, { "up", 0x52 }, { "printscreen", 0x46 }, { "insert", 0x49 },
    };
    UCHAR mods = 0, key = 0;
    size_t start = 0;
    for (;;) {
        const size_t plus = combo.find('+', start);
        std::string part = combo.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        for (auto& ch : part) ch = (char)tolower((unsigned char)ch);
        if (part == "ctrl") mods |= 0x01;
        else if (part == "shift") mods |= 0x02;
        else if (part == "alt") mods |= 0x04;
        else if (part == "win") mods |= 0x08;
        else if (part.size() >= 2 && part[0] == 'f' && isdigit((unsigned char)part[1])) {
            const int n = atoi(part.c_str() + 1);
            if (n < 1 || n > 12) { error_ = "Unknown key '" + part + "'"; return false; }
            key = (UCHAR)(0x3A + n - 1);
        } else {
            bool found = false, shift = false;
            for (auto& k : kKeys) if (part == k.name) { key = k.usage; found = true; }
            if (!found && part.size() == 1 && AsciiToHidUsage(part[0], key, shift)) { found = true; if (shift) mods |= 0x02; }
            if (!found) { error_ = "Unknown key '" + part + "'"; return false; }
        }
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    if (!KeyReport(id, mods, key)) return false;
    Sleep(40);
    return KeyReport(id, 0, 0);
}

bool VInputClient::Move(ULONG id, int dx, int dy)
{
    while (dx || dy) {
        const int sx = dx > 127 ? 127 : dx < -127 ? -127 : dx;
        const int sy = dy > 127 ? 127 : dy < -127 ? -127 : dy;
        if (!MouseReport(id, 0, sx, sy, 0)) return false;
        dx -= sx;
        dy -= sy;
        if (dx || dy) Sleep(8);
    }
    return true;
}

bool VInputClient::Click(ULONG id, UCHAR buttonMask)
{
    if (!MouseReport(id, buttonMask, 0, 0, 0)) return false;
    Sleep(40);
    return MouseReport(id, 0, 0, 0, 0);
}

bool VInputClient::Scroll(ULONG id, int notches)
{
    while (notches) {
        const int step = notches > 0 ? 1 : -1;
        if (!MouseReport(id, 0, 0, 0, step)) return false;
        notches -= step;
        if (notches) Sleep(30);
    }
    return true;
}

bool VInputClient::InstallDriver(const std::wstring& infPath, bool& rebootNeeded, std::string& error)
{
    rebootNeeded = false;
    wchar_t fullInf[MAX_PATH];
    if (!GetFullPathNameW(infPath.c_str(), MAX_PATH, fullInf, nullptr)) { error = "Bad INF path."; return false; }
    GUID classGuid;
    wchar_t className[MAX_CLASS_NAME_LEN];
    if (!SetupDiGetINFClassW(fullInf, &classGuid, className, MAX_CLASS_NAME_LEN, nullptr)) {
        error = Win32Message("Cannot read the INF class", GetLastError());
        return false;
    }
    // Create the root-enumerated device node (what devcon "install" does), then
    // let PnP pick our driver for it.
    HDEVINFO set = SetupDiCreateDeviceInfoList(&classGuid, nullptr);
    SP_DEVINFO_DATA dev{ sizeof(dev) };
    if (!SetupDiCreateDeviceInfoW(set, className, &classGuid, nullptr, nullptr, DICD_GENERATE_ID, &dev)) {
        error = Win32Message("SetupDiCreateDeviceInfo failed", GetLastError());
        SetupDiDestroyDeviceInfoList(set);
        return false;
    }
    const std::wstring hwid = std::wstring(MSVI_HARDWARE_ID) + L'\0' + L'\0'; // REG_MULTI_SZ
    if (!SetupDiSetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, (const BYTE*)hwid.c_str(), (DWORD)(hwid.size() * sizeof(wchar_t))) ||
        !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dev)) {
        error = Win32Message("Registering the device failed (run elevated)", GetLastError());
        SetupDiDestroyDeviceInfoList(set);
        return false;
    }
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, MSVI_HARDWARE_ID, fullInf, INSTALLFLAG_FORCE, &reboot)) {
        // The usual causes on a test machine: test signing off, or the WDK test
        // certificate not trusted (certutil -addstore Root / TrustedPublisher).
        error = Win32Message("Driver install failed", GetLastError()) +
                ". Check that test signing is on and the test certificate is trusted.";
        SetupDiCallClassInstaller(DIF_REMOVE, set, &dev);
        SetupDiDestroyDeviceInfoList(set);
        return false;
    }
    SetupDiDestroyDeviceInfoList(set);
    rebootNeeded = reboot != FALSE;
    return true;
}

int VInputClient::UninstallDriver(std::string& error)
{
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    SP_DEVINFO_DATA dev{ sizeof(dev) };
    int removed = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
        wchar_t ids[512] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, nullptr, (BYTE*)ids, sizeof(ids) - 4, nullptr)) continue;
        if (_wcsicmp(ids, MSVI_HARDWARE_ID) != 0) continue;
        if (SetupDiCallClassInstaller(DIF_REMOVE, set, &dev)) ++removed;
        else { error = Win32Message("Removing a device failed (run elevated)", GetLastError()); removed = -1; break; }
    }
    SetupDiDestroyDeviceInfoList(set);
    return removed;
}

} // namespace multiseat
