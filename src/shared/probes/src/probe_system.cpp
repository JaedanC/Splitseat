#include <winsock2.h>
#include <ws2tcpip.h>
#include "probes.h"

#include <iphlpapi.h>
#include <wtsapi32.h>
#include <winternl.h>
#include <intrin.h>
#include <cstdlib>
#include <algorithm>
#include <cstdio>

// ---------------------------------------------------------------- sessions

static const char* SessionStateName(WTS_CONNECTSTATE_CLASS s)
{
    switch (s) {
    case WTSActive:       return "Active";
    case WTSConnected:    return "Connected";
    case WTSConnectQuery: return "ConnectQuery";
    case WTSShadow:       return "Shadow";
    case WTSDisconnected: return "Disconnected";
    case WTSIdle:         return "Idle";
    case WTSListen:       return "Listen";
    case WTSReset:        return "Reset";
    case WTSDown:         return "Down";
    case WTSInit:         return "Init";
    default:              return "?";
    }
}

static std::string QuerySessionString(DWORD id, WTS_INFO_CLASS cls)
{
    LPWSTR buf = nullptr;
    DWORD bytes = 0;
    std::string out;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, id, cls, &buf, &bytes) && buf) {
        out = Utf8(buf);
        WTSFreeMemory(buf);
    }
    return out;
}

std::vector<SessionInfo> EnumerateSessions()
{
    std::vector<SessionInfo> out;
    PWTS_SESSION_INFOW info = nullptr;
    DWORD count = 0;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &info, &count)) return out;
    for (DWORD i = 0; i < count; ++i) {
        SessionInfo s;
        s.id = info[i].SessionId;
        s.station = Utf8(info[i].pWinStationName ? info[i].pWinStationName : L"");
        s.state = SessionStateName(info[i].State);
        std::string domain = QuerySessionString(s.id, WTSDomainName);
        std::string user = QuerySessionString(s.id, WTSUserName);
        s.user = user.empty() ? "" : (domain.empty() ? user : domain + "\\" + user);
        out.push_back(std::move(s));
    }
    WTSFreeMemory(info);
    return out;
}

DWORD CurrentSessionId()
{
    DWORD id = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &id);
    return id;
}

// ---------------------------------------------------------------- network

std::vector<AdapterAddr> EnumerateIPv4Addresses()
{
    std::vector<AdapterAddr> out;
    ULONG size = 16 * 1024;
    std::vector<BYTE> buf(size);
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = (PIP_ADAPTER_ADDRESSES)buf.data(); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            char ip[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &((sockaddr_in*)u->Address.lpSockaddr)->sin_addr, ip, sizeof(ip));
            out.push_back({ Utf8(a->FriendlyName), ip });
        }
    }
    return out;
}

std::vector<NetAdapter> EnumerateAdapters()
{
    std::vector<NetAdapter> out;
    ULONG size = 32 * 1024;
    std::vector<BYTE> buf(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = (PIP_ADAPTER_ADDRESSES)buf.data(); a; a = a->Next) {
        // Only adapters that can carry a seat's LAN traffic: skip loopback,
        // tunnels and PPP/WAN miniports.
        if (a->IfType != IF_TYPE_ETHERNET_CSMACD && a->IfType != IF_TYPE_IEEE80211) continue;
        NetAdapter n;
        n.name = Utf8(a->FriendlyName);
        n.description = Utf8(a->Description);
        if (n.description.rfind("WAN Miniport", 0) == 0 || n.description.find("Kernel Debug") != std::string::npos) continue;
        for (ULONG i = 0; i < a->PhysicalAddressLength && i < 8; ++i) {
            char b[4];
            snprintf(b, sizeof(b), "%02X", a->PhysicalAddress[i]);
            if (i) n.mac += '-';
            n.mac += b;
        }
        n.up = a->OperStatus == IfOperStatusUp;
        n.dhcp = (a->Flags & IP_ADAPTER_DHCP_ENABLED) != 0;
        n.wifi = a->IfType == IF_TYPE_IEEE80211;
        n.hyperVNic = n.description.rfind("Hyper-V Virtual Ethernet Adapter", 0) == 0;
        n.defaultSwitch = n.hyperVNic && n.name.find("Default Switch") != std::string::npos;
        n.ethernet = !n.wifi && !n.hyperVNic && n.description.find("Virtual") == std::string::npos &&
                     n.description.find("ZeroTier") == std::string::npos && n.description.find("TAP") == std::string::npos;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            char ip[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &((sockaddr_in*)u->Address.lpSockaddr)->sin_addr, ip, sizeof(ip));
            n.ipv4.push_back(ip);
            n.prefix.push_back(u->OnLinkPrefixLength);
        }
        if (a->FirstGatewayAddress && a->FirstGatewayAddress->Address.lpSockaddr->sa_family == AF_INET) {
            char gw[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &((sockaddr_in*)a->FirstGatewayAddress->Address.lpSockaddr)->sin_addr, gw, sizeof(gw));
            n.gateway = gw;
        }
        out.push_back(std::move(n));
    }
    return out;
}

int MonitorRefreshAt(const std::vector<MonitorInfo>& monitors, POINT pt)
{
    const MonitorInfo* best = nullptr;
    long bestDist = LONG_MAX;
    for (const auto& m : monitors) {
        const long dx = pt.x < m.rect.left ? m.rect.left - pt.x : pt.x >= m.rect.right ? pt.x - m.rect.right + 1 : 0;
        const long dy = pt.y < m.rect.top ? m.rect.top - pt.y : pt.y >= m.rect.bottom ? pt.y - m.rect.bottom + 1 : 0;
        if (dx + dy < bestDist) { bestDist = dx + dy; best = &m; }
    }
    return best ? best->refreshHz : 60;
}

std::vector<MonitorInfo> EnumerateMonitors()
{
    std::vector<MonitorInfo> out;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
        auto& list = *(std::vector<MonitorInfo>*)lp;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(hm, &mi)) return TRUE;
        MonitorInfo m;
        m.gdiName = Utf8(mi.szDevice);
        m.rect = mi.rcMonitor;
        m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) m.refreshHz = (int)dm.dmDisplayFrequency;
        const size_t digits = m.gdiName.find_last_not_of("0123456789");
        m.number = digits == std::string::npos ? 0 : atoi(m.gdiName.c_str() + digits + 1);
        DISPLAY_DEVICEW adapter{};
        adapter.cb = sizeof(adapter);
        for (DWORD a = 0; EnumDisplayDevicesW(nullptr, a, &adapter, 0); ++a)
            if (_wcsicmp(adapter.DeviceName, mi.szDevice) == 0) { m.adapter = Utf8(adapter.DeviceString); break; }
        // The monitor attached to this output; its interface path maps to the PnP instance ID.
        DISPLAY_DEVICEW mon{};
        mon.cb = sizeof(mon);
        for (DWORD j = 0; EnumDisplayDevicesW(mi.szDevice, j, &mon, EDD_GET_DEVICE_INTERFACE_NAME); ++j) {
            if (!(mon.StateFlags & DISPLAY_DEVICE_ACTIVE)) continue;
            m.instanceId = InterfacePathToInstanceId(mon.DeviceID);
            break;
        }
        list.push_back(std::move(m));
        return TRUE;
    }, (LPARAM)&out);
    std::sort(out.begin(), out.end(), [](const MonitorInfo& a, const MonitorInfo& b) { return a.number < b.number; });
    return out;
}

static bool ServiceState(SC_HANDLE scm, const wchar_t* name, bool* running)
{
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_QUERY_STATUS);
    if (!s) return false;
    SERVICE_STATUS st{};
    if (running) *running = QueryServiceStatus(s, &st) && st.dwCurrentState == SERVICE_RUNNING;
    CloseServiceHandle(s);
    return true;
}

HyperVStatus QueryHyperV()
{
    HyperVStatus h;
    int regs[4] = {};
    __cpuid(regs, 1);
    h.hypervisorRunning = (regs[2] & (1 << 31)) != 0;
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        h.vmmsInstalled = ServiceState(scm, L"vmms", &h.vmmsRunning);
        h.vmswitchInstalled = ServiceState(scm, L"vmswitch", nullptr);
        h.hcsInstalled = ServiceState(scm, L"vmcompute", nullptr);
        CloseServiceHandle(scm);
    }
    return h;
}

static std::string ProcessName(DWORD pid)
{
    if (pid == 0) return "System Idle";
    if (pid == 4) return "System";
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return "(access denied)";
    wchar_t path[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    std::string out = "?";
    if (QueryFullProcessImageNameW(h, 0, path, &len)) {
        const wchar_t* base = wcsrchr(path, L'\\');
        out = Utf8(base ? base + 1 : path);
    }
    CloseHandle(h);
    return out;
}

static std::string Ipv4(DWORD addr)
{
    char ip[INET_ADDRSTRLEN] = {};
    in_addr a{};
    a.S_un.S_addr = addr;
    inet_ntop(AF_INET, &a, ip, sizeof(ip));
    return ip;
}

std::vector<SocketEntry> EnumerateListeningSockets()
{
    std::vector<SocketEntry> out;
    auto fill = [&](SocketEntry& e) {
        ProcessIdToSessionId(e.pid, &e.session);
        e.process = ProcessName(e.pid);
        out.push_back(std::move(e));
    };

    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    std::vector<BYTE> buf(size + 1024);
    size = (DWORD)buf.size();
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
        auto* t = (PMIB_TCPTABLE_OWNER_PID)buf.data();
        for (DWORD i = 0; i < t->dwNumEntries; ++i) {
            SocketEntry e;
            e.tcp = true;
            e.localIp = Ipv4(t->table[i].dwLocalAddr);
            e.port = ntohs((u_short)t->table[i].dwLocalPort);
            e.pid = t->table[i].dwOwningPid;
            fill(e);
        }
    }

    size = 0;
    GetExtendedUdpTable(nullptr, &size, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0);
    buf.assign(size + 1024, 0);
    size = (DWORD)buf.size();
    if (GetExtendedUdpTable(buf.data(), &size, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0) == NO_ERROR) {
        auto* t = (PMIB_UDPTABLE_OWNER_PID)buf.data();
        for (DWORD i = 0; i < t->dwNumEntries; ++i) {
            SocketEntry e;
            e.tcp = false;
            e.localIp = Ipv4(t->table[i].dwLocalAddr);
            e.port = ntohs((u_short)t->table[i].dwLocalPort);
            e.pid = t->table[i].dwOwningPid;
            fill(e);
        }
    }
    std::sort(out.begin(), out.end(), [](const SocketEntry& a, const SocketEntry& b) { return a.port < b.port; });
    return out;
}

// ----------------------------------------------------------- named objects
// NtOpenDirectoryObject / NtQueryDirectoryObject are exported by ntdll but not
// declared in the user-mode SDK headers.

namespace {
struct OBJECT_DIRECTORY_INFORMATION { UNICODE_STRING Name; UNICODE_STRING TypeName; };
using NtOpenDirectoryObject_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
using NtQueryDirectoryObject_t = NTSTATUS(NTAPI*)(HANDLE, PVOID, ULONG, BOOLEAN, BOOLEAN, PULONG, PULONG);
constexpr ACCESS_MASK kDirectoryQuery = 0x0001;
constexpr NTSTATUS kStatusMoreEntries = 0x00000105;
}

bool EnumerateObjectDirectory(const std::wstring& dir, std::vector<NamedObject>& out, std::string& err)
{
    static HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    static auto pOpen = (NtOpenDirectoryObject_t)GetProcAddress(ntdll, "NtOpenDirectoryObject");
    static auto pQuery = (NtQueryDirectoryObject_t)GetProcAddress(ntdll, "NtQueryDirectoryObject");
    out.clear();
    if (!pOpen || !pQuery) { err = "ntdll exports not found"; return false; }

    UNICODE_STRING name;
    name.Buffer = const_cast<PWSTR>(dir.c_str());
    name.Length = (USHORT)(dir.size() * sizeof(wchar_t));
    name.MaximumLength = name.Length;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);

    HANDLE h = nullptr;
    NTSTATUS st = pOpen(&h, kDirectoryQuery, &oa);
    if (st < 0) {
        char b[64];
        snprintf(b, sizeof(b), "NtOpenDirectoryObject failed: 0x%08lX", (unsigned long)st);
        err = b;
        return false;
    }

    std::vector<BYTE> buf(64 * 1024);
    ULONG context = 0;
    bool restart = true;
    for (;;) {
        ULONG ret = 0;
        st = pQuery(h, buf.data(), (ULONG)buf.size(), FALSE, restart, &context, &ret);
        restart = false;
        if (st < 0) break; // STATUS_NO_MORE_ENTRIES or error
        for (auto* e = (OBJECT_DIRECTORY_INFORMATION*)buf.data(); e->Name.Buffer; ++e)
            out.push_back({ Utf8(e->Name.Buffer, e->Name.Length / sizeof(wchar_t)),
                            Utf8(e->TypeName.Buffer, e->TypeName.Length / sizeof(wchar_t)) });
        if (st != kStatusMoreEntries) break;
    }
    CloseHandle(h);
    std::sort(out.begin(), out.end(), [](const NamedObject& a, const NamedObject& b) { return a.name < b.name; });
    err.clear();
    return true;
}
