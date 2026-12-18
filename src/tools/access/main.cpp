// MultiseatAccessCtl: installs and drives the Multiseat device-access filter
// (drivers/access). Run elevated; for test machines only.
//
//   MultiseatAccessCtl install <path>\MultiseatAccess.sys   copy, register, add as class upper filter
//   MultiseatAccessCtl uninstall                            remove the class filter and the service
//   MultiseatAccessCtl status                               attached devices, counters, policies
//   MultiseatAccessCtl allow <device> <seats>               e.g. allow KBD01 1   |  allow KBD01 svc,2  |  allow KBD01 none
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

// Masks carry seat bits once the service has sent the session map: bit 0 = session 0
// (services), bit 1+s = seat s (an older driver: bit n = session n).
std::string SessionsText(ULONGLONG mask)
{
    if (!(mask & MSAC_SESSION_MASK)) return "none";
    std::string s = (mask & 1) ? "svc" : "";
    for (int i = 0; i < MSAC_MAX_SEATS; ++i)
        if (mask & MSAC_SEAT_BIT(i)) s += (s.empty() ? "seat " : ",") + std::to_string(i);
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
               d.HasPolicy ? ("allowed: " + SessionsText(d.AllowedSessions)).c_str() : "none (unrestricted)", d.Allowed, d.Denied);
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
           "  allow <device> <seats>          seats: 1 | svc,2 (svc = services, session 0) | none | any (= no policy)\n"
           "  clear                           remove all policies\n"
           "  session <device> <n|none>       tag the device with DEVPKEY_Device_SessionId when it is next added\n"
           "  open-for <pid> <device>         read handle opened from kernel mode, duplicated into <pid>\n"
           "                                  (prints its value; a seat's input source for termsrv)\n"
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
    if (cmd != L"status" && cmd != L"allow" && cmd != L"clear" && cmd != L"open-for" && cmd != L"session") { Usage(); return cmd == L"help" ? 0 : 1; }

    HANDLE h = OpenControl();
    if (h == INVALID_HANDLE_VALUE) return 1;
    int rc = 0;
    DWORD got = 0;
    if (cmd == L"session") {
        // session <device> <n|none>: DEVPKEY_Device_SessionId set when the stack is next added.
        if (argc < 4) { Usage(); CloseHandle(h); return 1; }
        const std::wstring instance = ResolveDevice(argv[2]);
        MSAC_POLICY p{};
        if (instance.empty() || instance.size() >= MSAC_MAX_ID) rc = 1;
        else {
            wcsncpy_s(p.InstanceId, instance.c_str(), _TRUNCATE);
            p.AllowedSessions = wcscmp(argv[3], L"none") == 0 ? MSAC_NO_SESSION_TAG : (ULONGLONG)_wtoi(argv[3]);
            rc = DeviceIoControl(h, IOCTL_MSAC_SET_SESSION_TAG, &p, sizeof(p), nullptr, 0, &got, nullptr) ? 0 : 1;
            if (rc) printf("%s\n", ErrorText("Setting the session tag failed").c_str());
            else printf("%ls: session tag %ls; applies when the device is next created or restarted.\n", instance.c_str(), argv[3]);
        }
        CloseHandle(h);
        return rc;
    }
    if (cmd == L"open-for") {
        // open-for <pid> <device>: kernel-mode read handle, duplicated into process <pid>; prints its value.
        if (argc < 4) { Usage(); CloseHandle(h); return 1; }
        const DWORD pid = (DWORD)_wtoi(argv[2]);
        const std::wstring instance = ResolveDevice(argv[3]);
        MSAC_POLICY p{};
        ULONGLONG mine = 0;
        HANDLE target = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
        HANDLE dup = nullptr;
        if (instance.empty() || instance.size() >= MSAC_MAX_ID) rc = 1;
        else if (!target) { printf("%s\n", ErrorText("Opening the target process failed").c_str()); rc = 1; }
        else {
            wcsncpy_s(p.InstanceId, instance.c_str(), _TRUNCATE);
            if (!DeviceIoControl(h, IOCTL_MSAC_OPEN_DEVICE, &p, sizeof(p), &mine, sizeof(mine), &got, nullptr)) {
                printf("%s\n", ErrorText("Opening the device failed").c_str());
                rc = 1;
            } else if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)(ULONG_PTR)mine, target, &dup, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE)) {
                printf("%s\n", ErrorText("Duplicating the handle failed").c_str());
                CloseHandle((HANDLE)(ULONG_PTR)mine);
                rc = 1;
            } else {
                printf("%llu\n", (unsigned long long)(ULONG_PTR)dup);
            }
        }
        if (target) CloseHandle(target);
        CloseHandle(h);
        return rc;
    }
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
                        p.AllowedSessions |= !wcsncmp(s, L"svc", 3) ? 1ull : MSAC_SEAT_BIT(_wtoi(s) % MSAC_MAX_SEATS); // svc = session 0; else a seat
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
