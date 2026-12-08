// MultiseatVInputCtl: drives the Multiseat virtual input driver.
//
// Install (elevated, on the test VM; no WDK needed there):
//   MultiseatVInputCtl install <path>\MultiseatVInput.inf
//   MultiseatVInputCtl uninstall
// Use (elevated: the control interface is admin-only):
//   MultiseatVInputCtl create keyboard|mouse [index]   -> prints the device id
//   MultiseatVInputCtl list
//   MultiseatVInputCtl destroy <id>|all
//   MultiseatVInputCtl type <id> "text"                (US layout)
//   MultiseatVInputCtl key <id> ctrl+shift+esc         (modifiers + one key)
//   MultiseatVInputCtl move <id> <dx> <dy>
//   MultiseatVInputCtl click <id> [left|right|middle]
//   MultiseatVInputCtl scroll <id> <notches>
//   MultiseatVInputCtl demo                            (creates, types, draws a square, removes)
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>

#include <multiseat/vinput_ioctl.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// ------------------------------------------------------------ install

int Install(const wchar_t* infPath)
{
    wchar_t fullInf[MAX_PATH];
    if (!GetFullPathNameW(infPath, MAX_PATH, fullInf, nullptr)) { printf("Bad INF path.\n"); return 1; }

    // Create the root-enumerated device node (what devcon "install" does), then
    // let PnP pick our driver for it.
    GUID classGuid;
    wchar_t className[MAX_CLASS_NAME_LEN];
    if (!SetupDiGetINFClassW(fullInf, &classGuid, className, MAX_CLASS_NAME_LEN, nullptr)) {
        printf("Cannot read the INF class (%lu).\n", GetLastError());
        return 1;
    }
    HDEVINFO set = SetupDiCreateDeviceInfoList(&classGuid, nullptr);
    SP_DEVINFO_DATA dev{ sizeof(dev) };
    if (!SetupDiCreateDeviceInfoW(set, className, &classGuid, nullptr, nullptr, DICD_GENERATE_ID, &dev)) {
        printf("SetupDiCreateDeviceInfo failed (%lu).\n", GetLastError());
        SetupDiDestroyDeviceInfoList(set);
        return 1;
    }
    // REG_MULTI_SZ: the hardware ID followed by an empty string.
    const std::wstring hwid = std::wstring(MSVI_HARDWARE_ID) + L'\0' + L'\0';
    if (!SetupDiSetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, (const BYTE*)hwid.c_str(), (DWORD)(hwid.size() * sizeof(wchar_t))) ||
        !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dev)) {
        printf("Registering the device failed (%lu). Run elevated.\n", GetLastError());
        SetupDiDestroyDeviceInfoList(set);
        return 1;
    }
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, MSVI_HARDWARE_ID, fullInf, INSTALLFLAG_FORCE, &reboot)) {
        const DWORD e = GetLastError();
        printf("Driver install failed (%lu).%s\n", e,
               e == ERROR_FILE_NOT_FOUND ? "" : " Is test signing on (bcdedit /set testsigning on, reboot)?");
        SetupDiCallClassInstaller(DIF_REMOVE, set, &dev);
        SetupDiDestroyDeviceInfoList(set);
        return 1;
    }
    SetupDiDestroyDeviceInfoList(set);
    printf("Installed.%s\n", reboot ? " A reboot is required." : "");
    return 0;
}

int Uninstall()
{
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
    SP_DEVINFO_DATA dev{ sizeof(dev) };
    int removed = 0;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
        wchar_t ids[512] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, nullptr, (BYTE*)ids, sizeof(ids) - 4, nullptr)) continue;
        if (_wcsicmp(ids, MSVI_HARDWARE_ID) != 0) continue;
        if (SetupDiCallClassInstaller(DIF_REMOVE, set, &dev)) ++removed;
        else printf("Removing a device failed (%lu). Run elevated.\n", GetLastError());
    }
    SetupDiDestroyDeviceInfoList(set);
    printf("Removed %d device(s). The driver package stays in the store (pnputil /delete-driver to remove).\n", removed);
    return 0;
}

// ------------------------------------------------------------ control

HANDLE OpenControl()
{
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_MULTISEAT_VINPUT, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA iface{ sizeof(iface) };
    HANDLE h = INVALID_HANDLE_VALUE;
    if (SetupDiEnumDeviceInterfaces(set, nullptr, &GUID_DEVINTERFACE_MULTISEAT_VINPUT, 0, &iface)) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        std::vector<BYTE> buf(need);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, nullptr)) {
            h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED)
                printf("Access denied: the virtual input driver only accepts Administrators. Run elevated.\n");
        }
    } else {
        printf("The Multiseat virtual input driver is not installed (or not started).\n");
    }
    SetupDiDestroyDeviceInfoList(set);
    return h;
}

bool Ioctl(HANDLE h, DWORD code, const void* in, DWORD inLen, void* out = nullptr, DWORD outLen = 0)
{
    DWORD got = 0;
    if (DeviceIoControl(h, code, const_cast<void*>(in), inLen, out, outLen, &got, nullptr)) return true;
    const DWORD e = GetLastError();
    if (e == ERROR_ALREADY_EXISTS) printf("A virtual device of that kind with that index already exists.\n");
    else if (e == ERROR_NOT_FOUND) printf("No virtual device with that id.\n");
    else printf("Request failed (%lu).\n", e);
    return false;
}

bool SendReport(HANDLE h, ULONG id, const UCHAR* data, ULONG len)
{
    MSVI_REPORT_IN r{};
    r.Id = id;
    r.Length = len;
    memcpy(r.Data, data, len);
    return Ioctl(h, IOCTL_MSVI_REPORT, &r, sizeof(r));
}

bool KeyReport(HANDLE h, ULONG id, UCHAR modifiers, UCHAR key)
{
    const UCHAR r[MSVI_KEYBOARD_REPORT_LEN] = { MSVI_REPORT_ID_KEYBOARD, modifiers, 0, key, 0, 0, 0, 0, 0 };
    return SendReport(h, id, r, sizeof(r));
}

bool MouseReport(HANDLE h, ULONG id, UCHAR buttons, int dx, int dy, int wheel)
{
    const UCHAR r[MSVI_MOUSE_REPORT_LEN] = { MSVI_REPORT_ID_MOUSE, buttons, (UCHAR)(signed char)dx, (UCHAR)(signed char)dy, (UCHAR)(signed char)wheel };
    return SendReport(h, id, r, sizeof(r));
}

// US-layout ASCII -> (HID usage, needs shift). Returns false for unsupported characters.
bool AsciiToUsage(char c, UCHAR& usage, bool& shift)
{
    static const char* kRow1 = "1234567890";
    static const char* kRow1Shift = "!@#$%^&*()";
    static const char kPunct[] = { '-', '=', '[', ']', '\\', ';', '\'', '`', ',', '.', '/' };
    static const char kPunctShift[] = { '_', '+', '{', '}', '|', ':', '"', '~', '<', '>', '?' };
    static const UCHAR kPunctUsage[] = { 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38 };
    shift = false;
    if (c >= 'a' && c <= 'z') { usage = (UCHAR)(0x04 + c - 'a'); return true; }
    if (c >= 'A' && c <= 'Z') { usage = (UCHAR)(0x04 + c - 'A'); shift = true; return true; }
    if (const char* p = strchr(kRow1, c); p && c) { usage = (UCHAR)(0x1E + (p - kRow1)); return true; }
    if (const char* p = strchr(kRow1Shift, c); p && c) { usage = (UCHAR)(0x1E + (p - kRow1Shift)); shift = true; return true; }
    for (size_t i = 0; i < sizeof(kPunct); ++i) {
        if (c == kPunct[i]) { usage = kPunctUsage[i]; return true; }
        if (c == kPunctShift[i]) { usage = kPunctUsage[i]; shift = true; return true; }
    }
    if (c == ' ') { usage = 0x2C; return true; }
    if (c == '\n') { usage = 0x28; return true; }
    if (c == '\t') { usage = 0x2B; return true; }
    return false;
}

bool TypeText(HANDLE h, ULONG id, const std::string& text)
{
    for (char c : text) {
        UCHAR usage;
        bool shift;
        if (!AsciiToUsage(c, usage, shift)) { printf("Skipping unsupported character 0x%02X\n", (unsigned char)c); continue; }
        if (!KeyReport(h, id, shift ? 0x02 : 0, usage)) return false;
        Sleep(12);
        if (!KeyReport(h, id, 0, 0)) return false;
        Sleep(12);
    }
    return true;
}

// "ctrl+shift+esc", "enter", "f5", "win+r"...
bool PressCombo(HANDLE h, ULONG id, const std::string& combo)
{
    struct Named { const char* name; UCHAR usage; };
    static const Named kKeys[] = {
        { "enter", 0x28 }, { "esc", 0x29 }, { "escape", 0x29 }, { "backspace", 0x2A }, { "tab", 0x2B }, { "space", 0x2C },
        { "delete", 0x4C }, { "del", 0x4C }, { "home", 0x4A }, { "end", 0x4D }, { "pageup", 0x4B }, { "pagedown", 0x4E },
        { "right", 0x4F }, { "left", 0x50 }, { "down", 0x51 }, { "up", 0x52 }, { "printscreen", 0x46 }, { "insert", 0x49 },
    };
    UCHAR mods = 0, key = 0;
    size_t start = 0;
    while (start <= combo.size()) {
        const size_t plus = combo.find('+', start);
        std::string part = combo.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        for (auto& ch : part) ch = (char)tolower((unsigned char)ch);
        if (part == "ctrl") mods |= 0x01;
        else if (part == "shift") mods |= 0x02;
        else if (part == "alt") mods |= 0x04;
        else if (part == "win") mods |= 0x08;
        else if (part.size() >= 2 && part[0] == 'f' && isdigit((unsigned char)part[1])) {
            const int n = atoi(part.c_str() + 1);
            if (n < 1 || n > 12) { printf("Unknown key '%s'\n", part.c_str()); return false; }
            key = (UCHAR)(0x3A + n - 1);
        } else {
            bool found = false;
            for (auto& k : kKeys) if (part == k.name) { key = k.usage; found = true; }
            bool shift = false;
            if (!found && part.size() == 1 && AsciiToUsage(part[0], key, shift)) { found = true; if (shift) mods |= 0x02; }
            if (!found) { printf("Unknown key '%s'\n", part.c_str()); return false; }
        }
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    if (!KeyReport(h, id, mods, key)) return false;
    Sleep(40);
    return KeyReport(h, id, 0, 0);
}

bool Move(HANDLE h, ULONG id, int dx, int dy)
{
    // Reports carry -127..127; split larger moves into steps.
    while (dx || dy) {
        const int sx = dx > 127 ? 127 : dx < -127 ? -127 : dx;
        const int sy = dy > 127 ? 127 : dy < -127 ? -127 : dy;
        if (!MouseReport(h, id, 0, sx, sy, 0)) return false;
        dx -= sx;
        dy -= sy;
        Sleep(8);
    }
    return true;
}

ULONG Create(HANDLE h, ULONG kind, ULONG index)
{
    MSVI_CREATE_IN in{ kind, index };
    ULONG id = 0;
    if (!Ioctl(h, IOCTL_MSVI_CREATE, &in, sizeof(in), &id, sizeof(id))) return 0;
    return id;
}

int Demo(HANDLE h)
{
    // Index 99 so the demo never collides with devices a test already created.
    const ULONG kbd = Create(h, MSVI_KIND_KEYBOARD, 99);
    const ULONG mou = Create(h, MSVI_KIND_MOUSE, 99);
    if (!kbd || !mou) {
        MSVI_DESTROY_IN in{ kbd ? kbd : mou };
        if (in.Id) Ioctl(h, IOCTL_MSVI_DESTROY, &in, sizeof(in));
        return 1;
    }
    printf("Created virtual keyboard %lu and mouse %lu. Focus a text box (Notepad) within 5 seconds...\n", kbd, mou);
    Sleep(5000); // also gives PnP time to start the new HID devices
    // No Enter: harmless if the focus turns out to be a terminal.
    TypeText(h, kbd, "Hello from the Multiseat virtual keyboard!");
    printf("Drawing a square with the virtual mouse...\n");
    for (int side = 0; side < 4; ++side) {
        const int dx = side == 0 ? 300 : side == 2 ? -300 : 0;
        const int dy = side == 1 ? 300 : side == 3 ? -300 : 0;
        for (int i = 0; i < 30; ++i) { Move(h, mou, dx / 30, dy / 30); Sleep(10); }
    }
    // Remove only the demo's own devices.
    MSVI_DESTROY_IN k{ kbd }, m{ mou };
    Ioctl(h, IOCTL_MSVI_DESTROY, &k, sizeof(k));
    Ioctl(h, IOCTL_MSVI_DESTROY, &m, sizeof(m));
    printf("Done; demo devices removed.\n");
    return 0;
}

void Usage()
{
    printf("MultiseatVInputCtl - virtual keyboards and mice for testing (run elevated)\n"
           "  install <inf>                 install the driver (test signing must be on)\n"
           "  uninstall                     remove the driver's device\n"
           "  create keyboard|mouse [index] create a virtual device, prints its id\n"
           "  list                          list virtual devices\n"
           "  destroy <id>|all              remove virtual devices\n"
           "  type <id> \"text\"              type text (US layout)\n"
           "  key <id> <combo>              e.g. enter, f5, ctrl+shift+esc, win+r\n"
           "  move <id> <dx> <dy>           relative mouse move\n"
           "  click <id> [left|right|middle]\n"
           "  scroll <id> <notches>\n"
           "  demo                          create, type, draw a square, remove\n");
}

std::string Narrow(const wchar_t* w)
{
    std::string s;
    for (; *w; ++w) s.push_back(*w < 128 ? (char)*w : '?');
    return s;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { Usage(); return 1; }
    const std::wstring cmd = argv[1];
    if (cmd == L"install") { if (argc < 3) { Usage(); return 1; } return Install(argv[2]); }
    if (cmd == L"uninstall") return Uninstall();
    if (cmd == L"help" || cmd == L"--help") { Usage(); return 0; }

    HANDLE h = OpenControl();
    if (h == INVALID_HANDLE_VALUE) return 1;
    int rc = 0;
    const ULONG id = argc > 2 ? (ULONG)_wtoi(argv[2]) : 0;

    if (cmd == L"create" && argc > 2) {
        const std::wstring kind = argv[2];
        const ULONG k = kind == L"keyboard" ? MSVI_KIND_KEYBOARD : kind == L"mouse" ? MSVI_KIND_MOUSE : 0;
        if (!k) { Usage(); rc = 1; }
        else {
            const ULONG newId = Create(h, k, argc > 3 ? (ULONG)_wtoi(argv[3]) : 1);
            if (newId) printf("%lu\n", newId); else rc = 1;
        }
    } else if (cmd == L"list") {
        MSVI_LIST_OUT out{};
        if (Ioctl(h, IOCTL_MSVI_LIST, nullptr, 0, &out, sizeof(out))) {
            if (!out.Count) printf("No virtual devices.\n");
            for (ULONG i = 0; i < out.Count; ++i)
                printf("id %lu  %s  index %lu\n", out.Devices[i].Id, out.Devices[i].Kind == MSVI_KIND_KEYBOARD ? "keyboard" : "mouse", out.Devices[i].Index);
        } else rc = 1;
    } else if (cmd == L"destroy" && argc > 2) {
        MSVI_DESTROY_IN in{ std::wstring(argv[2]) == L"all" ? 0 : id };
        rc = Ioctl(h, IOCTL_MSVI_DESTROY, &in, sizeof(in)) ? 0 : 1;
    } else if (cmd == L"type" && argc > 3) {
        rc = TypeText(h, id, Narrow(argv[3])) ? 0 : 1;
    } else if (cmd == L"key" && argc > 3) {
        rc = PressCombo(h, id, Narrow(argv[3])) ? 0 : 1;
    } else if (cmd == L"move" && argc > 4) {
        rc = Move(h, id, _wtoi(argv[3]), _wtoi(argv[4])) ? 0 : 1;
    } else if (cmd == L"click" && argc > 2) {
        const std::wstring b = argc > 3 ? argv[3] : L"left";
        const UCHAR mask = b == L"right" ? 0x02 : b == L"middle" ? 0x04 : 0x01;
        rc = MouseReport(h, id, mask, 0, 0, 0) && (Sleep(40), MouseReport(h, id, 0, 0, 0, 0)) ? 0 : 1;
    } else if (cmd == L"scroll" && argc > 3) {
        int n = _wtoi(argv[3]);
        while (n && rc == 0) {
            const int step = n > 0 ? 1 : -1;
            rc = MouseReport(h, id, 0, 0, 0, step) ? 0 : 1;
            n -= step;
            Sleep(30);
        }
    } else if (cmd == L"demo") {
        rc = Demo(h);
    } else {
        Usage();
        rc = 1;
    }
    CloseHandle(h);
    return rc;
}
