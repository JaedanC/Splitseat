// Shared helpers for the driver control tools (MultiseatAccessCtl,
// MultiseatInputCtl): installing a kernel service, editing class
// UpperFilters, and naming Multiseat's virtual devices by tag (KBD01, MOU02).
#pragma once
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>

#include <cstdio>
#include <string>
#include <vector>

namespace drvtools {

inline const wchar_t* kKeyboardClass = L"{4d36e96b-e325-11ce-bfc1-08002be10318}";
inline const wchar_t* kMouseClass = L"{4d36e96f-e325-11ce-bfc1-08002be10318}";
inline const wchar_t* kHidClass = L"{745a17a0-74d3-11d0-b6fe-00a0c90f57da}";

inline std::string ErrorText(const char* what, DWORD e = GetLastError())
{
    char buf[512] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, buf, sizeof(buf), nullptr);
    return std::string(what) + ": " + buf;
}

inline std::vector<std::wstring> ReadMultiSz(HKEY key, const wchar_t* value)
{
    std::vector<std::wstring> out;
    DWORD type = 0, bytes = 0;
    if (RegQueryValueExW(key, value, nullptr, &type, nullptr, &bytes) != ERROR_SUCCESS || type != REG_MULTI_SZ) return out;
    std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 2, 0);
    RegQueryValueExW(key, value, nullptr, &type, (BYTE*)buf.data(), &bytes);
    for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) out.emplace_back(p);
    return out;
}

inline bool WriteMultiSz(HKEY key, const wchar_t* value, const std::vector<std::wstring>& items)
{
    if (items.empty()) return RegDeleteValueW(key, value) == ERROR_SUCCESS;
    std::wstring data;
    for (auto& s : items) { data += s; data.push_back(L'\0'); }
    data.push_back(L'\0');
    return RegSetValueExW(key, value, 0, REG_MULTI_SZ, (const BYTE*)data.c_str(), (DWORD)(data.size() * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// Adds or removes 'service' in a setup class's UpperFilters. 'first' puts it at
// the front (loaded lowest, i.e. below kbdclass/mouclass), otherwise at the end
// (on top of the class driver). Prints the resulting list.
inline bool EditClassUpperFilters(const wchar_t* classGuid, const wchar_t* label, const wchar_t* service, bool add, bool first)
{
    const std::wstring path = std::wstring(LR"(SYSTEM\CurrentControlSet\Control\Class\)") + classGuid;
    HKEY key;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ | KEY_WRITE, &key) != ERROR_SUCCESS) {
        printf("Cannot open the %ls class key (run elevated).\n", label);
        return false;
    }
    std::vector<std::wstring> next;
    for (auto& f : ReadMultiSz(key, L"UpperFilters"))
        if (_wcsicmp(f.c_str(), service) != 0) next.push_back(f);
    if (add) {
        if (first) next.insert(next.begin(), service);
        else next.push_back(service);
    }
    const bool ok = WriteMultiSz(key, L"UpperFilters", next);
    RegCloseKey(key);
    std::wstring shown;
    for (auto& f : next) shown += (shown.empty() ? L"" : L", ") + f;
    printf("  %-9ls UpperFilters: %ls%s\n", label, shown.empty() ? L"(none)" : shown.c_str(), ok ? "" : "   (WRITE FAILED)");
    return ok;
}

// Copies the .sys into System32\drivers and registers a demand-start kernel service.
inline bool InstallKernelService(const wchar_t* sysPath, const wchar_t* service, const wchar_t* displayName)
{
    wchar_t sysDir[MAX_PATH];
    GetSystemDirectoryW(sysDir, MAX_PATH);
    const std::wstring target = std::wstring(sysDir) + L"\\drivers\\" + service + L".sys";
    if (!CopyFileW(sysPath, target.c_str(), FALSE)) {
        printf("%s\n", ErrorText("Copying the driver failed (run elevated; if it is loaded, remove the filter and reboot first)").c_str());
        return false;
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) { printf("%s\n", ErrorText("OpenSCManager failed (run elevated)").c_str()); return false; }
    const std::wstring bin = std::wstring(L"\\SystemRoot\\System32\\drivers\\") + service + L".sys";
    SC_HANDLE svc = CreateServiceW(scm, service, displayName, SERVICE_ALL_ACCESS, SERVICE_KERNEL_DRIVER, SERVICE_DEMAND_START,
                                   SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    const bool ok = svc || GetLastError() == ERROR_SERVICE_EXISTS;
    if (!ok) printf("%s\n", ErrorText("CreateService failed").c_str());
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (ok) printf("Driver copied to %ls and registered as service %ls.\n", target.c_str(), service);
    return ok;
}

inline void DeleteKernelService(const wchar_t* service)
{
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE svc = OpenServiceW(scm, service, DELETE)) {
            DeleteService(svc);
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
}

inline std::wstring InstanceOf(DEVINST dev)
{
    wchar_t id[MAX_DEVICE_ID_LEN] = {};
    return CM_Get_Device_IDW(dev, id, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS ? id : L"";
}

// "KBD01" -> the HID collection whose parent is VHF\...&KBD01 (where the filters
// attach). Anything containing a backslash is returned as an instance ID.
inline std::wstring ResolveDevice(const std::wstring& arg)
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
inline std::wstring TagOf(const std::wstring& instance)
{
    DEVINST dev, parent;
    if (instance.empty() || CM_Locate_DevNodeW(&dev, const_cast<wchar_t*>(instance.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return L"";
    if (CM_Get_Parent(&parent, dev, 0) != CR_SUCCESS) return L"";
    const std::wstring pid = InstanceOf(parent);
    const size_t amp = pid.find_last_of(L'&');
    return _wcsnicmp(pid.c_str(), L"VHF\\", 4) == 0 && amp != std::wstring::npos ? pid.substr(amp + 1) : L"";
}

} // namespace drvtools
