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
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>

#include <multiseat/access_ioctl.h>
#include <multiseat/strings.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

// Keyboard, Mouse, HIDClass setup classes.
const wchar_t* kClassKeys[] = {
    LR"(SYSTEM\CurrentControlSet\Control\Class\{4d36e96b-e325-11ce-bfc1-08002be10318})",
    LR"(SYSTEM\CurrentControlSet\Control\Class\{4d36e96f-e325-11ce-bfc1-08002be10318})",
    LR"(SYSTEM\CurrentControlSet\Control\Class\{745a17a0-74d3-11d0-b6fe-00a0c90f57da})",
};
const wchar_t* kClassNames[] = { L"Keyboard", L"Mouse", L"HIDClass" };

std::string LastErrorText(const char* what, DWORD e = GetLastError())
{
    char buf[512] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, buf, sizeof(buf), nullptr);
    return std::string(what) + ": " + buf;
}

std::vector<std::wstring> ReadMultiSz(HKEY key, const wchar_t* value)
{
    std::vector<std::wstring> out;
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, value, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS || type != REG_MULTI_SZ) return out;
    std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 2, 0);
    RegQueryValueExW(key, value, nullptr, &type, (BYTE*)buf.data(), &bytes);
    for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) out.emplace_back(p);
    return out;
}

bool WriteMultiSz(HKEY key, const wchar_t* value, const std::vector<std::wstring>& items)
{
    if (items.empty()) return RegDeleteValueW(key, value) == ERROR_SUCCESS;
    std::wstring data;
    for (auto& s : items) { data += s; data.push_back(L'\0'); }
    data.push_back(L'\0');
    return RegSetValueExW(key, value, 0, REG_MULTI_SZ, (const BYTE*)data.c_str(), (DWORD)(data.size() * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// Adds (or removes) our service at the end of each class's UpperFilters, so we
// sit above kbdclass/mouclass and see every open.
bool EditClassFilters(bool add)
{
    bool ok = true;
    for (int i = 0; i < 3; ++i) {
        HKEY key;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kClassKeys[i], 0, KEY_READ | KEY_WRITE, &key) != ERROR_SUCCESS) {
            printf("Cannot open the %ls class key (run elevated).\n", kClassNames[i]);
            ok = false;
            continue;
        }
        auto filters = ReadMultiSz(key, L"UpperFilters");
        std::vector<std::wstring> next;
        for (auto& f : filters)
            if (_wcsicmp(f.c_str(), MSAC_SERVICE_NAME) != 0) next.push_back(f);
        if (add) next.push_back(MSAC_SERVICE_NAME);
        if (!WriteMultiSz(key, L"UpperFilters", next)) { printf("Cannot write %ls UpperFilters.\n", kClassNames[i]); ok = false; }
        std::wstring shown;
        for (auto& f : next) shown += (shown.empty() ? L"" : L", ") + f;
        printf("  %-9ls UpperFilters: %ls\n", kClassNames[i], shown.empty() ? L"(none)" : shown.c_str());
        RegCloseKey(key);
    }
    return ok;
}

int Install(const wchar_t* sysPath)
{
    wchar_t sysDir[MAX_PATH];
    GetSystemDirectoryW(sysDir, MAX_PATH);
    const std::wstring target = std::wstring(sysDir) + L"\\drivers\\MultiseatAccess.sys";
    if (!CopyFileW(sysPath, target.c_str(), FALSE)) {
        printf("%s\n", LastErrorText("Copying the driver failed (run elevated; if it is loaded, remove the filter and reboot first)").c_str());
        return 1;
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) { printf("%s\n", LastErrorText("OpenSCManager failed (run elevated)").c_str()); return 1; }
    SC_HANDLE svc = CreateServiceW(scm, MSAC_SERVICE_NAME, L"Multiseat Device Access Filter", SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER,
                                   SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL, L"\\SystemRoot\\System32\\drivers\\MultiseatAccess.sys",
                                   nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!svc && GetLastError() != ERROR_SERVICE_EXISTS) {
        printf("%s\n", LastErrorText("CreateService failed").c_str());
        CloseServiceHandle(scm);
        return 1;
    }
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    printf("Driver copied to %ls and registered.\n", target.c_str());
    if (!EditClassFilters(true)) return 1;
    printf("Devices of these classes that start from now on get the filter (it attaches only to %ls devices).\n"
           "Recreate virtual devices, or restart existing ones, to apply it.\n", MSAC_ATTACH_MATCH);
    return 0;
}

int Uninstall()
{
    EditClassFilters(false);
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
        if (SC_HANDLE svc = OpenServiceW(scm, MSAC_SERVICE_NAME, DELETE)) {
            DeleteService(svc);
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    printf("Filter removed from the classes and the service marked for deletion. Devices already filtered keep it\n"
           "until they restart; reboot to unload the driver completely.\n");
    return 0;
}

HANDLE OpenControl()
{
    HANDLE h = CreateFileW(MSAC_USER_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) printf("The access filter is not attached to any device (not installed, or no matching device has started).\n");
        else if (e == ERROR_ACCESS_DENIED) printf("Access denied: run elevated.\n");
        else printf("%s\n", LastErrorText("Opening the access filter failed", e).c_str());
    }
    return h;
}

std::wstring InstanceOf(DEVINST dev)
{
    wchar_t id[MAX_DEVICE_ID_LEN] = {};
    return CM_Get_Device_IDW(dev, id, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS ? id : L"";
}

// "KBD01" -> the HID collection whose parent is VHF\...&KBD01. Anything else is taken as an instance ID.
std::wstring ResolveDevice(const std::wstring& arg)
{
    if (arg.find(L'\\') != std::wstring::npos) return arg;
    std::wstring tag = L"&" + arg;
    for (auto& c : tag) c = (wchar_t)towupper(c);
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA dev{ sizeof(dev) };
    std::wstring found;
    for (DWORD i = 0; found.empty() && SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
        const std::wstring id = InstanceOf(dev.DevInst);
        if (_wcsnicmp(id.c_str(), L"HID\\", 4) != 0) continue;
        DEVINST parent;
        if (CM_Get_Parent(&parent, dev.DevInst, 0) != CR_SUCCESS) continue;
        std::wstring pid = InstanceOf(parent);
        for (auto& c : pid) c = (wchar_t)towupper(c);
        if (pid.rfind(L"VHF\\", 0) == 0 && pid.size() > tag.size() && pid.compare(pid.size() - tag.size(), tag.size(), tag) == 0) found = id;
    }
    SetupDiDestroyDeviceInfoList(set);
    if (found.empty()) printf("No present virtual device with tag %ls.\n", arg.c_str());
    return found;
}

// For display: the virtual device tag (KBD01) of an instance, if it is one of ours.
std::wstring TagOf(const std::wstring& instance)
{
    DEVINST dev, parent;
    if (CM_Locate_DevNodeW(&dev, const_cast<wchar_t*>(instance.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return L"";
    if (CM_Get_Parent(&parent, dev, 0) != CR_SUCCESS) return L"";
    const std::wstring pid = InstanceOf(parent);
    const size_t amp = pid.find_last_of(L'&');
    return _wcsnicmp(pid.c_str(), L"VHF\\", 4) == 0 && amp != std::wstring::npos ? pid.substr(amp + 1) : L"";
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
        printf("%s\n", LastErrorText("Query failed").c_str());
        free(st);
        return 1;
    }
    printf("Attached devices: %lu\n", st->DeviceCount);
    for (ULONG i = 0; i < st->DeviceCount; ++i) {
        const auto& d = st->Devices[i];
        const std::wstring tag = TagOf(d.InstanceId);
        printf("  %-6ls %ls\n         policy: %s   user-mode opens allowed %lu, denied %lu",
               tag.c_str(), d.InstanceId, d.HasPolicy ? ("sessions " + SessionsText(d.AllowedSessions)).c_str() : "none (unrestricted)",
               d.Allowed, d.Denied);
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
    if (cmd == L"install") { if (argc < 3) { Usage(); return 1; } return Install(argv[2]); }
    if (cmd == L"uninstall") return Uninstall();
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
                if (rc) printf("%s\n", LastErrorText("Setting the policy failed").c_str());
                else printf("%ls: user-mode opens allowed from sessions %s only.\n", instance.c_str(), SessionsText(p.AllowedSessions).c_str());
            }
        }
    }
    CloseHandle(h);
    return rc;
}
