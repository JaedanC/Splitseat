// MultiseatInputCtl: installs and drives the Multiseat input filter
// (drivers/input). Run elevated; for test machines only.
//
//   MultiseatInputCtl install <path>\MultiseatInput.sys   copy, register, add below kbdclass/mouclass
//   MultiseatInputCtl uninstall                           remove the class filter and the service
//   MultiseatInputCtl status                              attached devices, packet counters, routes
//   MultiseatInputCtl route <device> pass|drop            e.g. route KBD02 drop
//   MultiseatInputCtl route <device> to <device>          e.g. route KBD02 to KBD01
//   MultiseatInputCtl clear                               remove all routes
//
// <device> is a full device instance ID, or a Multiseat virtual device tag
// (KBD01, MOU02...) meaning that virtual device's keyboard/mouse collection.
#include "../common/driver_tools.h"

#include <multiseat/input_ioctl.h>

#include <cstdlib>

using namespace drvtools;

namespace {

HANDLE OpenControl()
{
    HANDLE h = CreateFileW(MSIN_USER_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) printf("The input filter is not attached to any device (not installed, or no matching device has started).\n");
        else if (e == ERROR_ACCESS_DENIED) printf("Access denied: run elevated.\n");
        else printf("%s\n", ErrorText("Opening the input filter failed", e).c_str());
    }
    return h;
}

const char* ModeName(ULONG m) { return m == MSIN_MODE_DROP ? "drop" : m == MSIN_MODE_REDIRECT ? "redirect" : m == MSIN_MODE_COPY ? "also" : "pass"; }
const char* KindName(ULONG k) { return k == MSIN_KIND_KEYBOARD ? "keyboard" : k == MSIN_KIND_MOUSE ? "mouse" : "(not connected)"; }

std::wstring Label(const std::wstring& instance)
{
    const std::wstring tag = TagOf(instance);
    return tag.empty() ? instance : tag;
}

int Status(HANDLE h)
{
    auto* st = (MSIN_STATUS*)calloc(1, sizeof(MSIN_STATUS));
    DWORD got = 0;
    if (!DeviceIoControl(h, IOCTL_MSIN_QUERY, nullptr, 0, st, sizeof(*st), &got, nullptr)) {
        printf("%s\n", ErrorText("Query failed").c_str());
        free(st);
        return 1;
    }
    printf("Attached devices: %lu\n", st->DeviceCount);
    for (ULONG i = 0; i < st->DeviceCount; ++i) {
        const auto& d = st->Devices[i];
        printf("  %-6ls %-9s %ls\n", TagOf(d.InstanceId).c_str(), KindName(d.Kind), d.InstanceId);
        printf("         route: %s", ModeName(d.Mode));
        if (d.Mode == MSIN_MODE_REDIRECT) printf(" -> %ls", Label(d.TargetInstanceId).c_str());
        printf("   packets %lu: passed %lu, dropped %lu, redirected %lu, redirect failed %lu\n",
               d.Packets, d.Passed, d.Dropped, d.Redirected, d.RedirectFailed);
    }
    MSIN_HOTKEY_STATUS hk{};
    if (DeviceIoControl(h, IOCTL_MSIN_HOTKEY_STATUS, nullptr, 0, &hk, sizeof(hk), &got, nullptr)) {
        const char* names[MSIN_MAX_HOTKEYS] = { "next seat", "show/hide screens", "slot 2", "slot 3" };
        for (int i = 0; i < 2; ++i)
            printf("Hotkey %s: completed %lu time(s)%s%ls\n", names[i], hk.Count[i], hk.Count[i] ? ", last on " : "",
                   hk.Count[i] ? Label(hk.LastInstanceId[i]).c_str() : L"");
    }
    printf("Routes: %lu\n", st->RouteCount);
    for (ULONG i = 0; i < st->RouteCount; ++i) {
        const auto& r = st->Routes[i];
        printf("  %ls -> %s%s%ls\n", Label(r.InstanceId).c_str(), ModeName(r.Mode), r.Mode == MSIN_MODE_REDIRECT || r.Mode == MSIN_MODE_COPY ? " " : "",
               r.Mode == MSIN_MODE_REDIRECT || r.Mode == MSIN_MODE_COPY ? Label(r.TargetInstanceId).c_str() : L"");
    }
    free(st);
    return 0;
}

void Usage()
{
    printf("MultiseatInputCtl - input filter and router (run elevated, test machines only)\n"
           "  install <MultiseatInput.sys>   register and add below kbdclass/mouclass\n"
           "  uninstall                      remove the class filter and the service\n"
           "  status                         attached devices, packet counters, routes\n"
           "  route <device> pass|drop       deliver normally / deliver to nobody\n"
           "  route <device> to <device>     redirect into another device's input stream\n"
           "  clear                          remove all routes\n"
           "  <device>: instance ID, or a virtual device tag such as KBD01 / MOU01\n");
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { Usage(); return 1; }
    const std::wstring cmd = argv[1];
    if (cmd == L"install") {
        if (argc < 3) { Usage(); return 1; }
        if (!InstallKernelService(argv[2], MSIN_SERVICE_NAME, L"Multiseat Input Filter")) return 1;
        bool ok = EditClassUpperFilters(kKeyboardClass, L"Keyboard", MSIN_SERVICE_NAME, true, true);
        ok &= EditClassUpperFilters(kMouseClass, L"Mouse", MSIN_SERVICE_NAME, true, true);
        printf("Keyboards and mice that start from now on get the filter (it attaches only to %ls devices).\n"
               "Recreate virtual devices, or restart existing ones, to apply it.\n", MSIN_ATTACH_MATCH);
        return ok ? 0 : 1;
    }
    if (cmd == L"uninstall") {
        EditClassUpperFilters(kKeyboardClass, L"Keyboard", MSIN_SERVICE_NAME, false, true);
        EditClassUpperFilters(kMouseClass, L"Mouse", MSIN_SERVICE_NAME, false, true);
        DeleteKernelService(MSIN_SERVICE_NAME);
        printf("Filter removed and service marked for deletion; filtered devices keep it until they restart (reboot to unload).\n");
        return 0;
    }
    if (cmd != L"status" && cmd != L"route" && cmd != L"clear") { Usage(); return cmd == L"help" ? 0 : 1; }

    HANDLE h = OpenControl();
    if (h == INVALID_HANDLE_VALUE) return 1;
    int rc = 0;
    DWORD got = 0;
    MSIN_ROUTE r{};
    if (cmd == L"status") {
        rc = Status(h);
    } else if (cmd == L"clear") {
        rc = DeviceIoControl(h, IOCTL_MSIN_CLEAR_ROUTE, &r, sizeof(r), nullptr, 0, &got, nullptr) ? 0 : 1;
        printf(rc ? "Clear failed.\n" : "All routes removed (everything passes).\n");
    } else if (argc >= 4) {
        const std::wstring src = ResolveDevice(argv[2]);
        const std::wstring how = argv[3];
        if (src.empty()) { CloseHandle(h); return 1; }
        wcsncpy_s(r.InstanceId, src.c_str(), _TRUNCATE);
        if (how == L"pass") {
            rc = DeviceIoControl(h, IOCTL_MSIN_CLEAR_ROUTE, &r, sizeof(r), nullptr, 0, &got, nullptr) ? 0 : 1;
            if (!rc) printf("%ls: pass (no route).\n", Label(src).c_str());
        } else if (how == L"drop" || (how == L"to" && argc >= 5)) {
            r.Mode = how == L"drop" ? MSIN_MODE_DROP : MSIN_MODE_REDIRECT;
            if (r.Mode == MSIN_MODE_REDIRECT) {
                const std::wstring dst = ResolveDevice(argv[4]);
                if (dst.empty()) { CloseHandle(h); return 1; }
                wcsncpy_s(r.TargetInstanceId, dst.c_str(), _TRUNCATE);
            }
            rc = DeviceIoControl(h, IOCTL_MSIN_SET_ROUTE, &r, sizeof(r), nullptr, 0, &got, nullptr) ? 0 : 1;
            if (rc) printf("%s\n", ErrorText("Setting the route failed").c_str());
            else if (r.Mode == MSIN_MODE_DROP) printf("%ls: drop.\n", Label(src).c_str());
            else printf("%ls: redirect -> %ls.\n", Label(src).c_str(), Label(r.TargetInstanceId).c_str());
        } else {
            Usage();
            rc = 1;
        }
    } else {
        Usage();
        rc = 1;
    }
    CloseHandle(h);
    return rc;
}
