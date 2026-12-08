// MultiseatAccessCtl: installs and drives the Multiseat device-access filter
// (drivers/access). Run elevated; for test machines only.
//
//   MultiseatAccessCtl install <path>\MultiseatAccess.sys   copy, register, add as class upper filter
//   MultiseatAccessCtl uninstall                            remove the class filter and the service
//   MultiseatAccessCtl status                               attached devices, counters, policies
//   MultiseatAccessCtl allow <device> <sessions>            e.g. allow KBD01 1   |  allow KBD01 0,2  |  allow KBD01 none
//   MultiseatAccessCtl allow <device> any                   remove the device's policy (unrestricted)
//   MultiseatAccessCtl clear                                remove all policies
//
// <device> is a full device instance ID, or a Multiseat virtual device tag
// (KBD01, MOU02...) meaning that virtual device's HID collection.
#include "../common/driver_tools.h"

#include <multiseat/access_ioctl.h>

#include <cstdlib>

using namespace drvtools;

namespace {

// On top of kbdclass/mouclass (end of UpperFilters) so every open reaches us first.
bool EditFilters(bool add)
{
    bool ok = EditClassUpperFilters(kKeyboardClass, L"Keyboard", MSAC_SERVICE_NAME, add, false);
    ok &= EditClassUpperFilters(kMouseClass, L"Mouse", MSAC_SERVICE_NAME, add, false);
    ok &= EditClassUpperFilters(kHidClass, L"HIDClass", MSAC_SERVICE_NAME, add, false);
    return ok;
}

HANDLE OpenControl()
{
    HANDLE h = CreateFileW(MSAC_USER_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) printf("The access filter is not attached to any device (not installed, or no matching device has started).\n");
        else if (e == ERROR_ACCESS_DENIED) printf("Access denied: run elevated.\n");
        else printf("%s\n", ErrorText("Opening the access filter failed", e).c_str());
    }
    return h;
}

std::string SessionsText(ULONGLONG mask)
{
    if (!mask) return "none";
    std::string s;
    for (int i = 0; i < 64; ++i)
        if ((mask >> i) & 1) s += (s.empty() ? "" : ",") + std::to_string(i);
    return s;
}

int Status(HANDLE h)
{
    auto* st = (MSAC_STATUS*)calloc(1, sizeof(MSAC_STATUS));
    DWORD got = 0;
    if (!DeviceIoControl(h, IOCTL_MSAC_QUERY, nullptr, 0, st, sizeof(*st), &got, nullptr)) {
        printf("%s\n", ErrorText("Query failed").c_str());
        free(st);
        return 1;
    }
    printf("Attached devices: %lu\n", st->DeviceCount);
    for (ULONG i = 0; i < st->DeviceCount; ++i) {
        const auto& d = st->Devices[i];
        printf("  %-6ls %ls\n         policy: %s   user-mode opens allowed %lu, denied %lu", TagOf(d.InstanceId).c_str(), d.InstanceId,
               d.HasPolicy ? ("sessions " + SessionsText(d.AllowedSessions)).c_str() : "none (unrestricted)", d.Allowed, d.Denied);
        if (d.Denied) printf("   (last denied: session %lu, pid %lu)", d.LastDeniedSession, d.LastDeniedProcessId);
        printf("\n");
    }
    printf("Policies: %lu\n", st->PolicyCount);
    for (ULONG i = 0; i < st->PolicyCount; ++i)
        printf("  %ls -> sessions %s\n", st->Policies[i].InstanceId, SessionsText(st->Policies[i].AllowedSessions).c_str());
    free(st);
    return 0;
}

void Usage()
{
    printf("MultiseatAccessCtl - device-access filter (run elevated, test machines only)\n"
           "  install <MultiseatAccess.sys>   register and add as Keyboard/Mouse/HIDClass upper filter\n"
           "  uninstall                       remove the class filter and the service\n"
           "  status                          attached devices, counters, policies\n"
           "  allow <device> <sessions>       sessions: 1 | 0,2 | none | any (= no policy)\n"
           "  clear                           remove all policies\n"
           "  <device>: instance ID, or a virtual device tag such as KBD01 / MOU01\n");
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { Usage(); return 1; }
    const std::wstring cmd = argv[1];
    if (cmd == L"install") {
        if (argc < 3) { Usage(); return 1; }
        if (!InstallKernelService(argv[2], MSAC_SERVICE_NAME, L"Multiseat Device Access Filter") || !EditFilters(true)) return 1;
        printf("Devices of these classes that start from now on get the filter (it attaches only to %ls devices).\n"
               "Recreate virtual devices, or restart existing ones, to apply it.\n", MSAC_ATTACH_MATCH);
        return 0;
    }
    if (cmd == L"uninstall") {
        EditFilters(false);
        DeleteKernelService(MSAC_SERVICE_NAME);
        printf("Filter removed and service marked for deletion; filtered devices keep it until they restart (reboot to unload).\n");
        return 0;
    }
    if (cmd != L"status" && cmd != L"allow" && cmd != L"clear") { Usage(); return cmd == L"help" ? 0 : 1; }

    HANDLE h = OpenControl();
    if (h == INVALID_HANDLE_VALUE) return 1;
    int rc = 0;
    DWORD got = 0;
    if (cmd == L"status") {
        rc = Status(h);
    } else if (cmd == L"clear") {
        MSAC_POLICY p{};
        rc = DeviceIoControl(h, IOCTL_MSAC_CLEAR_POLICY, &p, sizeof(p), nullptr, 0, &got, nullptr) ? 0 : 1;
        printf(rc ? "Clear failed.\n" : "All policies removed.\n");
    } else if (argc < 4) {
        Usage();
        rc = 1;
    } else {
        const std::wstring instance = ResolveDevice(argv[2]);
        const std::wstring sessions = argv[3];
        MSAC_POLICY p{};
        if (instance.empty()) rc = 1;
        else if (instance.size() >= MSAC_MAX_ID) { printf("Instance ID too long.\n"); rc = 1; }
        else {
            wcsncpy_s(p.InstanceId, instance.c_str(), _TRUNCATE);
            if (sessions == L"any") {
                rc = DeviceIoControl(h, IOCTL_MSAC_CLEAR_POLICY, &p, sizeof(p), nullptr, 0, &got, nullptr) ? 0 : 1;
                printf(rc ? "Failed.\n" : "%ls: unrestricted.\n", instance.c_str());
            } else {
                if (sessions != L"none")
                    for (const wchar_t* s = sessions.c_str(); *s;) {
                        p.AllowedSessions |= 1ull << (_wtoi(s) & 63);
                        while (*s && *s != L',') ++s;
                        if (*s == L',') ++s;
                    }
                rc = DeviceIoControl(h, IOCTL_MSAC_SET_POLICY, &p, sizeof(p), nullptr, 0, &got, nullptr) ? 0 : 1;
                if (rc) printf("%s\n", ErrorText("Setting the policy failed").c_str());
                else printf("%ls: user-mode opens allowed from sessions %s only.\n", instance.c_str(), SessionsText(p.AllowedSessions).c_str());
            }
        }
    }
    CloseHandle(h);
    return rc;
}
