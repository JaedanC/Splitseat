// Own network seats: see seat_compartment.h.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <objbase.h>
#include <wtsapi32.h>
#include <tlhelp32.h>

#include "seat_compartment.h"

#include <multiseat/log.h>
#include <multiseat/strings.h>

#include <algorithm>
#include <map>
#include <set>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <vector>

using namespace multiseat;

namespace {

// ---------------------------------------------------------------- HCN / HNS, loaded at run time
// (only present with the Host Network Service; CheckOwnNetworkSupport says whether they are).
using Handle = void*;
struct Hcn {
    HRESULT(WINAPI* EnumNetworks)(PCWSTR, PWSTR*, PWSTR*) = nullptr;
    HRESULT(WINAPI* CreateNetwork)(REFGUID, PCWSTR, Handle*, PWSTR*) = nullptr;
    HRESULT(WINAPI* OpenNetwork)(REFGUID, Handle*, PWSTR*) = nullptr;
    HRESULT(WINAPI* QueryNetwork)(Handle, PCWSTR, PWSTR*, PWSTR*) = nullptr;
    HRESULT(WINAPI* DeleteNetwork)(REFGUID, PWSTR*) = nullptr;
    HRESULT(WINAPI* CloseNetwork)(Handle) = nullptr;
    HRESULT(WINAPI* CreateNamespace)(REFGUID, PCWSTR, Handle*, PWSTR*) = nullptr;
    HRESULT(WINAPI* OpenNamespace)(REFGUID, Handle*, PWSTR*) = nullptr;
    HRESULT(WINAPI* QueryNamespace)(Handle, PCWSTR, PWSTR*, PWSTR*) = nullptr;
    HRESULT(WINAPI* ModifyNamespace)(Handle, PCWSTR, PWSTR*) = nullptr;
    HRESULT(WINAPI* DeleteNamespace)(REFGUID, PWSTR*) = nullptr;
    HRESULT(WINAPI* CloseNamespace)(Handle) = nullptr;
    HRESULT(WINAPI* CreateEndpoint)(Handle, REFGUID, PCWSTR, Handle*, PWSTR*) = nullptr;
    HRESULT(WINAPI* DeleteEndpoint)(REFGUID, PWSTR*) = nullptr;
    HRESULT(WINAPI* CloseEndpoint)(Handle) = nullptr;
    HRESULT(WINAPI* HnsCall)(PCWSTR, PCWSTR, PCWSTR, PWSTR*) = nullptr;
    bool ok = false;
};

const Hcn& Api()
{
    static Hcn h = [] {
        Hcn a;
        HMODULE n = LoadLibraryExW(L"computenetwork.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE v = LoadLibraryExW(L"vmcompute.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!n || !v) return a;
        auto get = [&](auto& fn, HMODULE m, const char* name) { fn = (std::remove_reference_t<decltype(fn)>)GetProcAddress(m, name); return fn != nullptr; };
        a.ok = get(a.EnumNetworks, n, "HcnEnumerateNetworks") && get(a.CreateNetwork, n, "HcnCreateNetwork") &&
               get(a.OpenNetwork, n, "HcnOpenNetwork") && get(a.QueryNetwork, n, "HcnQueryNetworkProperties") &&
               get(a.DeleteNetwork, n, "HcnDeleteNetwork") && get(a.CloseNetwork, n, "HcnCloseNetwork") &&
               get(a.CreateNamespace, n, "HcnCreateNamespace") && get(a.OpenNamespace, n, "HcnOpenNamespace") &&
               get(a.QueryNamespace, n, "HcnQueryNamespaceProperties") && get(a.ModifyNamespace, n, "HcnModifyNamespace") &&
               get(a.DeleteNamespace, n, "HcnDeleteNamespace") && get(a.CloseNamespace, n, "HcnCloseNamespace") &&
               get(a.CreateEndpoint, n, "HcnCreateEndpoint") && get(a.DeleteEndpoint, n, "HcnDeleteEndpoint") &&
               get(a.CloseEndpoint, n, "HcnCloseEndpoint") && get(a.HnsCall, v, "HNSCall");
        return a;
    }();
    return h;
}

std::wstring W(const std::string& s) { return Wide(s); }

// "0x80070005 <HNS's message>" for logs and the UI; frees the error record.
std::string HcnError(HRESULT hr, PWSTR record)
{
    char b[32];
    snprintf(b, sizeof(b), "0x%08lX", (unsigned long)hr);
    std::string s = b;
    if (record) {
        s += " " + Utf8(record);
        CoTaskMemFree(record);
    }
    return s;
}

std::string GuidText(const GUID& g)
{
    wchar_t w[64];
    StringFromGUID2(g, w, 64);
    std::string s = Utf8(w);
    return s.size() > 2 ? s.substr(1, s.size() - 2) : s; // HCN JSON wants it without braces
}

bool ParseGuid(const std::string& text, GUID& g)
{
    std::string t = text;
    if (!t.empty() && t[0] != '{') t = "{" + t + "}";
    return SUCCEEDED(CLSIDFromString(W(t).c_str(), &g));
}

// The string value of "key" in a JSON text (first one; enough for HNS's flat answers).
std::string JsonString(const std::string& json, const std::string& key)
{
    const std::string k = "\"" + key + "\":\"";
    const size_t p = json.find(k);
    if (p == std::string::npos) return {};
    const size_t q = json.find('"', p + k.size());
    return q == std::string::npos ? std::string() : json.substr(p + k.size(), q - p - k.size());
}
long JsonNumber(const std::string& json, const std::string& key)
{
    const std::string k = "\"" + key + "\":";
    const size_t p = json.find(k);
    return p == std::string::npos ? -1 : strtol(json.c_str() + p + k.size(), nullptr, 10);
}

std::string JsonEscape(const std::string& s)
{
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        o += c;
    }
    return o;
}

const char* kNetworkName = "Splitseat LAN";
// Splitseat's NAT (own_network_type=nat): its name, and a private subnet that is unlikely to be in
// use (Hyper-V's Default Switch and WSL pick from 172.16-31 too, but at random /20s and /28s).
const char* kNatName = "Splitseat NAT";
const char* kNatSubnet = "172.31.250.0/24";
const char* kNatGateway = "172.31.250.1";

std::string StatePath() { return ProgramDataDir() + "\\own_net_state.txt"; }

// The address each seat had last ("seat <n> <a.b.c.d>" lines), asked for again on the next
// discover, so a seat keeps its address across Off/On even with DHCP servers that would pick
// another one (Windows' own, in the VM, does).
std::string LastAddressPath() { return ProgramDataDir() + "\\own_net_addresses.txt"; }
std::mutex g_lastMu;

uint32_t LastAddress(int seat)
{
    std::lock_guard<std::mutex> lock(g_lastMu);
    std::string text;
    if (!ReadFileUtf8(LastAddressPath(), text)) return 0;
    std::istringstream in(text);
    for (std::string k; in >> k;) {
        int n = -1;
        std::string ip;
        in >> n >> ip;
        uint32_t a = 0;
        if (k == "seat" && n == seat && inet_pton(AF_INET, ip.c_str(), &a) == 1) return a;
    }
    return 0;
}

void RememberAddress(int seat, uint32_t address)
{
    std::lock_guard<std::mutex> lock(g_lastMu);
    std::string text, out;
    ReadFileUtf8(LastAddressPath(), text);
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        std::istringstream ls(line);
        std::string k;
        int n = -1;
        ls >> k >> n;
        if (k == "seat" && n != seat) out += line + "\n";
    }
    char a[32] = "";
    inet_ntop(AF_INET, &address, a, sizeof(a));
    out += "seat " + std::to_string(seat) + " " + a + "\n";
    WriteFileAtomic(LastAddressPath(), out);
}

// A fixed MAC per PC and seat (Hyper-V's 00-15-5D prefix), so the router gives each seat the same
// address every time.
std::array<uint8_t, 6> SeatMac(const std::string& pcName, int seat)
{
    uint32_t h = 2166136261u;
    for (char c : pcName + "#" + std::to_string(seat)) h = (h ^ (uint8_t)c) * 16777619u;
    return { 0x00, 0x15, 0x5D, (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h };
}
std::string MacText(const std::array<uint8_t, 6>& m)
{
    char b[24];
    snprintf(b, sizeof(b), "%02X-%02X-%02X-%02X-%02X-%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

std::string Ip(uint32_t net)
{
    char t[32] = "";
    inet_ntop(AF_INET, &net, t, sizeof(t));
    return t;
}

// ---------------------------------------------------------------- DHCP (RFC 2131), our own client
#pragma pack(push, 1)
struct DhcpPacket {
    uint8_t op, htype, hlen, hops;
    uint32_t xid;
    uint16_t secs, flags;
    uint32_t ciaddr, yiaddr, siaddr, giaddr;
    uint8_t chaddr[16];
    uint8_t sname[64], file[128];
    uint32_t cookie;
    uint8_t options[312];
};
#pragma pack(pop)

enum : uint8_t { kDiscover = 1, kOffer = 2, kRequest = 3, kAck = 5, kNak = 6, kRelease = 7 };

struct DhcpReply {
    uint8_t type = 0;
    uint32_t yiaddr = 0, server = 0, mask = 0, router = 0, lease = 0, t1 = 0, t2 = 0;
    std::vector<uint32_t> dns;
};

} // namespace

struct SeatCompartment::Lease {
    uint32_t address = 0, server = 0, mask = 0, router = 0;
    std::vector<uint32_t> dns;
    uint32_t seconds = 0, t1 = 0, t2 = 0;
    ULONGLONG obtained = 0; // GetTickCount64
};

struct SeatCompartment::SeatSlot {
    GUID ns{}, ep{};
    bool hasNs = false, hasEp = false;
    uint32_t compartment = 0;
    int32_t attachedSession = -1; // under SeatCompartment::mu_ (AttachBeforeSignIn sets it too)
    // Every session ever put in this compartment (also the short-lived ones of a sign-in): Windows
    // keeps a session ID's compartment after the session ends, and IDs are reused, so each one is
    // put back when the compartment goes. Under SeatCompartment::mu_.
    std::set<uint32_t> sessions;
    bool ready = false;           // compartment and adapter in place (sessions may join)
    bool nat = false;             // on Splitseat's NAT: HNS gives the address (NatAddressLoop), not our DHCP
    HANDLE watch = nullptr;       // NotifyIpInterfaceChange in the seat's compartment (own_network_watch=notify; worker)
    HANDLE shellJob = nullptr;    // the seat's shell processes, kept on compartment 1 (ShellGuard; under SeatCompartment::mu_)
    std::set<DWORD> shellPids;    // ShellGuard: already handled
    std::map<DWORD, HANDLE> nestedJobs; // ShellGuard: a job each for shell processes already in a job
    bool shellLogged = false;
    std::array<uint8_t, 6> mac{};
    std::string hostName;
    std::thread dhcp;
    std::atomic<bool> stop{ false };
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // Reported (under mu).
    std::mutex mu;
    uint8_t state = DriverReport::NetWaiting;
    std::string address, detail;
    ~SeatSlot() { CloseHandle(wake); }
    void Status(uint8_t s, const std::string& d, const std::string& a = std::string())
    {
        std::lock_guard<std::mutex> lock(mu);
        state = s;
        detail = d;
        address = a;
    }
};

namespace {

size_t DhcpBuild(DhcpPacket& p, uint8_t type, uint32_t xid, const std::array<uint8_t, 6>& mac, const std::string& host,
                 uint32_t ciaddr, uint32_t requested, uint32_t server, bool broadcast)
{
    memset(&p, 0, sizeof(p));
    p.op = 1; p.htype = 1; p.hlen = 6;
    p.xid = xid;
    p.flags = broadcast ? htons(0x8000) : 0;
    p.ciaddr = ciaddr;
    memcpy(p.chaddr, mac.data(), 6);
    p.cookie = htonl(0x63825363);
    uint8_t* o = p.options;
    *o++ = 53; *o++ = 1; *o++ = type;
    *o++ = 61; *o++ = 7; *o++ = 1; memcpy(o, mac.data(), 6); o += 6;
    if (requested) { *o++ = 50; *o++ = 4; memcpy(o, &requested, 4); o += 4; }
    if (server) { *o++ = 54; *o++ = 4; memcpy(o, &server, 4); o += 4; }
    if (type != kRelease && !host.empty()) {
        const size_t n = std::min<size_t>(host.size(), 63);
        *o++ = 12; *o++ = (uint8_t)n; memcpy(o, host.data(), n); o += n;
    }
    if (type != kRelease) { *o++ = 55; *o++ = 6; *o++ = 1; *o++ = 3; *o++ = 6; *o++ = 51; *o++ = 58; *o++ = 59; }
    *o++ = 255;
    return (size_t)(o - (uint8_t*)&p);
}

// A reply to xid (offer, ack or nak) within the socket's receive timeout; type 0 = none.
DhcpReply DhcpReceive(SOCKET s, uint32_t xid, const std::array<uint8_t, 6>& mac, ULONGLONG until)
{
    DhcpReply r;
    while (GetTickCount64() < until) {
        DhcpPacket p;
        const int n = recv(s, (char*)&p, sizeof(p), 0);
        if (n <= 0) continue; // receive timeout: look at the clock again
        if (n < 240 || p.op != 2 || p.xid != xid || p.cookie != htonl(0x63825363) || memcmp(p.chaddr, mac.data(), 6)) continue;
        DhcpReply x;
        x.yiaddr = p.yiaddr;
        for (const uint8_t* o = p.options; o + 1 < (const uint8_t*)&p + n && *o != 255;) {
            if (*o == 0) { ++o; continue; }
            const uint8_t code = o[0], len = o[1];
            const uint8_t* v = o + 2;
            auto u32 = [&] { uint32_t t; memcpy(&t, v, 4); return t; };
            if (code == 53 && len >= 1) x.type = v[0];
            if (code == 54 && len >= 4) x.server = u32();
            if (code == 1 && len >= 4) x.mask = u32();
            if (code == 3 && len >= 4) x.router = u32();
            if (code == 6) for (int i = 0; i + 4 <= len; i += 4) { uint32_t t; memcpy(&t, v + i, 4); x.dns.push_back(t); }
            if (code == 51 && len >= 4) x.lease = ntohl(u32());
            if (code == 58 && len >= 4) x.t1 = ntohl(u32());
            if (code == 59 && len >= 4) x.t2 = ntohl(u32());
            o += 2 + len;
        }
        if (x.type == kOffer || x.type == kAck || x.type == kNak) return x;
    }
    return r;
}

// The seat's adapter in this thread's compartment (the only one that is not loopback).
bool CompartmentAdapter(NET_LUID& luid, NET_IFINDEX& index)
{
    ULONG size = 32 * 1024;
    std::vector<char> buf(size);
    auto* a = (IP_ADAPTER_ADDRESSES*)buf.data();
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &size) != NO_ERROR) return false;
    for (; a; a = a->Next)
        if (a->IfType != IF_TYPE_SOFTWARE_LOOPBACK) { luid = a->Luid; index = a->IfIndex; return true; }
    return false;
}

int Prefix(uint32_t maskNet)
{
    int p = 0;
    for (uint32_t m = ntohl(maskNet); m & 0x80000000u; m <<= 1) ++p;
    return p;
}

// The lease onto the adapter: address (lifetime = lease), default route, DNS servers; the
// autoconfiguration (169.254) address Windows gave it goes.
void ApplyLease(const NET_LUID& luid, const SeatCompartment::Lease& l)
{
    MIB_UNICASTIPADDRESS_ROW row;
    InitializeUnicastIpAddressEntry(&row);
    row.InterfaceLuid = luid;
    row.Address.Ipv4.sin_family = AF_INET;
    row.Address.Ipv4.sin_addr.s_addr = l.address;
    row.OnLinkPrefixLength = (UINT8)Prefix(l.mask ? l.mask : htonl(0xFFFFFF00));
    row.PrefixOrigin = IpPrefixOriginDhcp;
    row.SuffixOrigin = IpSuffixOriginDhcp;
    row.ValidLifetime = row.PreferredLifetime = l.seconds ? l.seconds : 0xFFFFFFFF;
    row.DadState = IpDadStatePreferred;
    if (CreateUnicastIpAddressEntry(&row) == ERROR_OBJECT_ALREADY_EXISTS) SetUnicastIpAddressEntry(&row); // renewed: new lifetime

    PMIB_UNICASTIPADDRESS_TABLE table = nullptr;
    if (GetUnicastIpAddressTable(AF_INET, &table) == NO_ERROR) {
        for (ULONG i = 0; i < table->NumEntries; ++i) {
            MIB_UNICASTIPADDRESS_ROW& r = table->Table[i];
            if (r.InterfaceLuid.Value == luid.Value && (ntohl(r.Address.Ipv4.sin_addr.s_addr) >> 16) == 0xA9FE) DeleteUnicastIpAddressEntry(&r);
        }
        FreeMibTable(table);
    }
    if (l.router) {
        MIB_IPFORWARD_ROW2 route;
        InitializeIpForwardEntry(&route);
        route.InterfaceLuid = luid;
        route.DestinationPrefix.Prefix.Ipv4.sin_family = AF_INET;
        route.NextHop.Ipv4.sin_family = AF_INET;
        route.NextHop.Ipv4.sin_addr.s_addr = l.router;
        route.Metric = 1;
        CreateIpForwardEntry2(&route); // already there after a renewal: fine
    }
    if (!l.dns.empty()) {
        GUID ifGuid;
        if (ConvertInterfaceLuidToGuid(&luid, &ifGuid) == NO_ERROR) {
            std::string list;
            for (uint32_t d : l.dns) list += (list.empty() ? "" : ",") + Ip(d);
            std::wstring w = Wide(list);
            DNS_INTERFACE_SETTINGS dns = {};
            dns.Version = DNS_INTERFACE_SETTINGS_VERSION1;
            dns.Flags = DNS_SETTING_NAMESERVER;
            dns.NameServer = w.data();
            SetInterfaceDnsSettings(ifGuid, &dns);
        }
    }
}

void RemoveLease(const NET_LUID& luid, const SeatCompartment::Lease& l)
{
    MIB_UNICASTIPADDRESS_ROW row;
    InitializeUnicastIpAddressEntry(&row);
    row.InterfaceLuid = luid;
    row.Address.Ipv4.sin_family = AF_INET;
    row.Address.Ipv4.sin_addr.s_addr = l.address;
    DeleteUnicastIpAddressEntry(&row);
    if (l.router) {
        MIB_IPFORWARD_ROW2 route;
        InitializeIpForwardEntry(&route);
        route.InterfaceLuid = luid;
        route.DestinationPrefix.Prefix.Ipv4.sin_family = AF_INET;
        route.NextHop.Ipv4.sin_family = AF_INET;
        route.NextHop.Ipv4.sin_addr.s_addr = l.router;
        DeleteIpForwardEntry2(&route);
    }
}

// One seat's DHCP client, in the seat's compartment until stop: discover, then renew at T1
// (unicast to the server), rebind at T2 (broadcast), start over when the lease runs out;
// at stop the lease is released and the address removed.
void DhcpLoop(SeatCompartment::SeatSlot* slot, int seat)
{
    using Slot = SeatCompartment::SeatSlot;
    Slot& s = *slot;
    const std::string who = SeatLabel(seat);
    if (DWORD e = SetCurrentThreadCompartmentId(s.compartment)) {
        s.Status(DriverReport::NetError, "could not enter its network (" + std::to_string(e) + ")");
        Log("Own network: %s: SetCurrentThreadCompartmentId(%u) = %lu", who.c_str(), s.compartment, e);
        return;
    }
    auto sleepOrStop = [&](DWORD ms) { WaitForSingleObject(s.wake, ms); return s.stop.load(); };

    // The adapter appears in the compartment a moment after the host attach.
    NET_LUID luid{};
    NET_IFINDEX index = 0;
    for (int i = 0; !CompartmentAdapter(luid, index); ++i) {
        if (i == 20) s.Status(DriverReport::NetError, "its network adapter did not appear");
        if (sleepOrStop(500)) return;
    }

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa); // the service may not have Winsock up (10093 without)
    struct WsaEnd { ~WsaEnd() { WSACleanup(); } } wsaEnd;
    SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    BOOL on = TRUE;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof(on));
    const DWORD ifNet = htonl(index); // IP_UNICAST_IF: the index in network order
    setsockopt(sock, IPPROTO_IP, IP_UNICAST_IF, (const char*)&ifNet, sizeof(ifNet));
    DWORD rcv = 500;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcv, sizeof(rcv));
    sockaddr_in me = {};
    me.sin_family = AF_INET;
    me.sin_port = htons(68);
    if (bind(sock, (sockaddr*)&me, sizeof(me))) {
        const int e = WSAGetLastError();
        s.Status(DriverReport::NetError, "DHCP port busy (" + std::to_string(e) + ")");
        Log("Own network: %s: bind 0.0.0.0:68 = %d", who.c_str(), e);
        closesocket(sock);
        return;
    }
    sockaddr_in bcast = {};
    bcast.sin_family = AF_INET;
    bcast.sin_port = htons(67);
    bcast.sin_addr.s_addr = INADDR_BROADCAST;

    SeatCompartment::Lease lease;
    bool have = false;
    DhcpPacket p;
    auto newXid = [] { GUID g; CoCreateGuid(&g); return (uint32_t)g.Data1; };
    auto take = [&](const DhcpReply& a, uint32_t server) {
        lease.address = a.yiaddr;
        lease.server = a.server ? a.server : server;
        lease.mask = a.mask;
        lease.router = a.router;
        lease.dns = a.dns;
        lease.seconds = a.lease ? a.lease : 86400;
        lease.t1 = a.t1 ? a.t1 : lease.seconds / 2;
        lease.t2 = a.t2 ? a.t2 : lease.seconds * 7 / 8;
        lease.obtained = GetTickCount64();
        ApplyLease(luid, lease);
        have = true;
        char addr[48];
        snprintf(addr, sizeof(addr), "%s/%d", Ip(lease.address).c_str(), Prefix(lease.mask));
        s.Status(DriverReport::NetActive, "", addr);
    };

    int backoff = 2000;
    while (!s.stop) {
        if (!have) {
            // ---- discover / offer / request / ack
            s.Status(DriverReport::NetWaiting, "asking the router for an address");
            const uint32_t xid = newXid();
            size_t len = DhcpBuild(p, kDiscover, xid, s.mac, s.hostName, 0, LastAddress(seat), 0, true);
            sendto(sock, (const char*)&p, (int)len, 0, (sockaddr*)&bcast, sizeof(bcast));
            DhcpReply offer = DhcpReceive(sock, xid, s.mac, GetTickCount64() + 4000);
            if (offer.type != kOffer) {
                s.Status(DriverReport::NetWaiting, "no answer from a DHCP server yet (wired Ethernet with a router?)");
                if (sleepOrStop(backoff)) break;
                backoff = std::min(backoff * 2, 60000);
                continue;
            }
            len = DhcpBuild(p, kRequest, xid, s.mac, s.hostName, 0, offer.yiaddr, offer.server, true);
            sendto(sock, (const char*)&p, (int)len, 0, (sockaddr*)&bcast, sizeof(bcast));
            DhcpReply ack = DhcpReceive(sock, xid, s.mac, GetTickCount64() + 4000);
            if (ack.type != kAck) {
                if (sleepOrStop(1000)) break;
                continue;
            }
            take(ack, offer.server);
            RememberAddress(seat, lease.address);
            backoff = 2000;
            Log("Own network: %s has %s from %s for %u s (MAC %s)", who.c_str(), Ip(lease.address).c_str(), Ip(lease.server).c_str(),
                lease.seconds, MacText(s.mac).c_str());
            continue;
        }
        // ---- holding a lease: wait for T1, then renew (unicast), from T2 rebind (broadcast)
        const ULONGLONG age = (GetTickCount64() - lease.obtained) / 1000;
        if (age < lease.t1) {
            if (sleepOrStop((DWORD)std::min<ULONGLONG>((lease.t1 - age) * 1000, 60000))) break;
            continue;
        }
        if (age >= lease.seconds) {
            Log("Own network: %s: lease on %s ran out", who.c_str(), Ip(lease.address).c_str());
            RemoveLease(luid, lease);
            have = false;
            continue;
        }
        const bool rebind = age >= lease.t2;
        const uint32_t xid = newXid();
        const size_t len = DhcpBuild(p, kRequest, xid, s.mac, s.hostName, lease.address, 0, 0, false);
        sockaddr_in to = bcast;
        if (!rebind) to.sin_addr.s_addr = lease.server;
        sendto(sock, (const char*)&p, (int)len, 0, (sockaddr*)&to, sizeof(to));
        DhcpReply ack = DhcpReceive(sock, xid, s.mac, GetTickCount64() + 4000);
        if (ack.type == kAck && ack.yiaddr == lease.address) take(ack, lease.server);
        else if (ack.type == kNak) {
            Log("Own network: %s: the router took back %s", who.c_str(), Ip(lease.address).c_str());
            RemoveLease(luid, lease);
            have = false;
        } else if (sleepOrStop(30000)) break; // try again in a while
    }

    // ---- stop: give the address back
    if (have) {
        const size_t len = DhcpBuild(p, kRelease, newXid(), s.mac, s.hostName, lease.address, 0, lease.server, false);
        sockaddr_in to = bcast;
        to.sin_addr.s_addr = lease.server;
        sendto(sock, (const char*)&p, (int)len, 0, (sockaddr*)&to, sizeof(to));
        RemoveLease(luid, lease);
        Log("Own network: %s released %s", who.c_str(), Ip(lease.address).c_str());
    }
    closesocket(sock);
}

// A seat on Splitseat's NAT: HNS hands the seat's adapter its address itself (its NAT network has
// DHCP). Wait for it in the seat's compartment and report it; keep reporting until stop.
void NatAddressLoop(SeatCompartment::SeatSlot* slot, int seat)
{
    SeatCompartment::SeatSlot& s = *slot;
    const std::string who = SeatLabel(seat);
    if (DWORD e = SetCurrentThreadCompartmentId(s.compartment)) {
        s.Status(DriverReport::NetError, "could not enter its network (" + std::to_string(e) + ")");
        return;
    }
    s.Status(DriverReport::NetWaiting, "waiting for its address on Splitseat's NAT");
    std::string last;
    for (int i = 0; !s.stop; ++i) {
        std::string addr;
        ULONG size = 16 * 1024;
        std::vector<char> buf(size);
        auto* a = (IP_ADAPTER_ADDRESSES*)buf.data();
        if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &size) == NO_ERROR)
            for (; a && addr.empty(); a = a->Next) {
                if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
                for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                    const uint32_t ip = ((sockaddr_in*)u->Address.lpSockaddr)->sin_addr.s_addr;
                    if ((ntohl(ip) >> 16) == 0xA9FE) continue; // 169.254: not yet
                    addr = Ip(ip) + "/" + std::to_string(u->OnLinkPrefixLength);
                    break;
                }
            }
        if (!addr.empty() && addr != last) {
            s.Status(DriverReport::NetActive, "", addr);
            Log("Own network: %s has %s on Splitseat's NAT", who.c_str(), addr.c_str());
            last = addr;
        } else if (addr.empty() && i == 30) {
            s.Status(DriverReport::NetError, "no address on Splitseat's NAT yet");
        }
        WaitForSingleObject(s.wake, last.empty() ? 500 : 5000);
    }
}

std::string ComputerName()
{
    wchar_t b[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    return GetComputerNameW(b, &n) ? Utf8(b) : std::string("PC");
}

// A DHCP host name for the seat: "<PC>-<seat>", letters, digits and '-' only.
std::string HostName(const std::string& pc, const std::string& seatName)
{
    std::string o;
    for (char c : pc + "-" + seatName) {
        if (isalnum((unsigned char)c)) o += c;
        else if (!o.empty() && o.back() != '-') o += '-';
    }
    while (!o.empty() && o.back() == '-') o.pop_back();
    return o.substr(0, 63);
}

ULONG DefaultCompartment() { return GetDefaultCompartmentId(); }

// Runs a PowerShell command without a window (as the service: SYSTEM). Exit code; its output.
DWORD RunPowerShell(const std::string& command, DWORD timeoutMs, std::string& out)
{
    out.clear();
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return GetLastError();
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(sys) + L"\\WindowsPowerShell\\v1.0\\powershell.exe\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" +
                       Wide(command) + L"\"";
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) { const DWORD e = GetLastError(); CloseHandle(rd); return e; }
    char chunk[512];
    DWORD got = 0;
    while (ReadFile(rd, chunk, sizeof(chunk), &got, nullptr) && got) out.append(chunk, got);
    CloseHandle(rd);
    if (WaitForSingleObject(pi.hProcess, timeoutMs) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return code;
}

// 'text' inside a PowerShell single-quoted string (passed inside the -Command's double quotes).
std::string PsQuote(const std::string& text)
{
    std::string o = "'";
    for (char c : text) {
        if (c == '\'') o += "''";
        else if (c == '"') o += "\\\"";
        else o += c;
    }
    return o + "'";
}

// The adapter with this friendly name is Wi-Fi (802.11).
bool IsWifiAdapter(const std::string& name)
{
    if (name.empty()) return false;
    NET_LUID luid;
    if (ConvertInterfaceAliasToLuid(Wide(name).c_str(), &luid) != NO_ERROR) return false;
    MIB_IF_ROW2 row = {};
    row.InterfaceLuid = luid;
    return GetIfEntry2(&row) == NO_ERROR && row.Type == IF_TYPE_IEEE80211;
}

// ---------------------------------------------------------------- Windows deletes seat compartments
// Root cause (kernel debugger, VM, 2026-12-18): a packaged desktop app (MSIX "Desktop AppX"
// container, e.g. Windows Terminal hosting a console program) started in a seat's session runs in
// the seat's compartment. When the app ends, daxexec's container cleanup
// (container!container::NetworkProvider::Cleanup) does
//     c = GetJobCompartmentId(job); if (c != 1) { SetJobCompartmentId(job, 0); DeleteCompartment(c); }
// assuming any compartment but 1 is the container's own. The seat's compartment is deleted:
// its loopback goes (127.0.0.1 fails), its adapter stays. Re-registering it with the same GUID
// and ID (IPHLPAPI CreateCompartment, undocumented; entry laid out as container.dll fills it)
// brings the loopback back for the session and its running programs, so the worker watches
// each seat's compartment and repairs it.
#pragma pack(push, 1)
struct CompartmentEntry {
    GUID guid;              // +0x00
    ULONG id;               // +0x10 (in: the ID to use; out: the ID given)
    WCHAR description[257]; // +0x14
    BYTE pad[0x218 - 0x14 - 257 * 2];
    ULONG flags;            // +0x218 (container.dll sets bit 0)
};
#pragma pack(pop)
static_assert(sizeof(CompartmentEntry) == 0x21C, "IPHLPAPI compartment entry layout");

// The compartment still has its loopback interface (= Windows has not deleted it).
bool CompartmentIntact(ULONG compartment)
{
    const ULONG before = GetCurrentThreadCompartmentId();
    if (SetCurrentThreadCompartmentId(compartment) != NO_ERROR) return false;
    bool loopback = false;
    ULONG size = 16 * 1024;
    std::vector<char> buf(size);
    auto* a = (IP_ADAPTER_ADDRESSES*)buf.data();
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &size) == NO_ERROR)
        for (; a; a = a->Next) loopback |= a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
    else
        loopback = true; // cannot tell: leave it alone
    SetCurrentThreadCompartmentId(before);
    return loopback;
}

// Re-register a deleted compartment under its old GUID and ID. Returns the Win32 result.
DWORD RecreateCompartment(const GUID& guid, ULONG id)
{
    using InitFn = VOID(WINAPI*)(CompartmentEntry*);
    using CreateFn = DWORD(WINAPI*)(CompartmentEntry*);
    static HMODULE m = LoadLibraryExW(L"iphlpapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto init = m ? (InitFn)GetProcAddress(m, "InitializeCompartmentEntry") : nullptr;
    static auto create = m ? (CreateFn)GetProcAddress(m, "CreateCompartment") : nullptr;
    if (!init || !create) return ERROR_PROC_NOT_FOUND;
    CompartmentEntry e;
    memset(&e, 0, sizeof(e));
    init(&e);
    e.guid = guid;
    e.id = id;
    wcscpy_s(e.description, L"Splitseat seat network");
    e.flags |= 1;
    const DWORD r = create(&e);
    if (r == NO_ERROR && e.id != id) return ERROR_INVALID_DATA; // got another ID: the seat's session would not use it
    return r;
}

bool SessionExists(DWORD session)
{
    WTS_SESSION_INFOW* list = nullptr;
    DWORD n = 0;
    bool found = false;
    if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &list, &n)) {
        for (DWORD i = 0; i < n; ++i) found |= list[i].SessionId == session;
        WTSFreeMemory(list);
    }
    return found;
}

} // namespace

// ---------------------------------------------------------------- the class
SeatCompartment::SeatCompartment()
{
    pcName_ = ComputerName();
    session_.fill(-1);
    worker_ = std::thread(&SeatCompartment::Worker, this);
    shell_ = std::thread(&SeatCompartment::ShellGuard, this);
}

SeatCompartment::~SeatCompartment()
{
    Stop(false); // the service ends: everything down, kept seats too
    {
        std::lock_guard<std::mutex> lock(mu_);
        quit_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    if (shell_.joinable()) shell_.join();
}

// ---------------------------------------------------------------- the seats' shell on compartment 1
// Root cause (user's PC, crash dump + symbols, 2026-12-18): Explorer's network UX
// (NetworkUXBroker -> WlanMediaManager) builds a WlanInterface for each Wi-Fi adapter the Wi-Fi
// service reports (it reports the PC's, whatever the compartment). Its constructor first calls
// ConvertInterfaceGuidToLuid, which only finds interfaces of the calling thread's compartment:
// in a seat's compartment it fails (87), the constructor returns early with its WlanClient null,
// and WlanClient::QueryCurrentConnection then crashes on it (Explorer restarts, crashes again...;
// RuntimeBroker too). So on a PC with Wi-Fi every Own network seat looped.
// A job's compartment applies at once to the threads of a process put in it, and with silent
// breakaway what the process starts does not inherit it (VM: a running process in a seat moved to
// compartment 1, its child landed in the seat's compartment again). So the shell processes that
// load the Wi-Fi UX go into a job on compartment 1; the programs they start (Steam, games) still
// run on the seat's own network.
namespace {
const wchar_t* const kShellProcesses[] = { L"explorer.exe", L"runtimebroker.exe", L"shellexperiencehost.exe", L"shellhost.exe",
                                           L"systemsettings.exe" };
bool IsShellProcess(const wchar_t* exe)
{
    for (const wchar_t* n : kShellProcesses)
        if (!_wcsicmp(exe, n)) return true;
    return false;
}
}

void SeatCompartment::ShellGuard()
{
    // RuntimeBroker's security descriptor does not let even SYSTEM open it for a job (VM: access
    // denied); SeDebugPrivilege (LocalSystem has it, disabled) does. Enabled for this process.
    {
        HANDLE token = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
            TOKEN_PRIVILEGES tp = {};
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            if (LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &tp.Privileges[0].Luid))
                AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
            CloseHandle(token);
        }
    }
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mu_);
            if (cv_.wait_for(lock, std::chrono::milliseconds(200), [this] { return quit_; })) return;
            bool any = false;
            for (auto& s : seats_) any |= s && s->ready && !s->sessions.empty();
            if (!any) continue;
        }
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) continue;
        PROCESSENTRY32W pe = { sizeof(pe) };
        std::vector<std::pair<DWORD, std::wstring>> shells;
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
            if (IsShellProcess(pe.szExeFile)) shells.emplace_back(pe.th32ProcessID, pe.szExeFile);
        CloseHandle(snap);

        std::lock_guard<std::mutex> lock(mu_);
        for (int s = 1; s < kMaxSeats; ++s) {
            SeatSlot* slot = seats_[s].get();
            if (!slot || !slot->ready || slot->sessions.empty()) continue;
            std::set<DWORD> alive;
            for (auto& [pid, exe] : shells) {
                DWORD session = 0;
                if (!ProcessIdToSessionId(pid, &session) || !slot->sessions.count(session) || GetSessionCompartmentId(session) != slot->compartment) continue;
                alive.insert(pid);
                if (slot->shellPids.count(pid)) continue;
                // A job on compartment 1; what its processes start breaks away to the seat's network.
                auto makeJob = [&]() -> HANDLE {
                    HANDLE j = CreateJobObjectW(nullptr, nullptr);
                    if (!j) return nullptr;
                    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
                    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
                    SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof(li));
                    if (DWORD r = SetJobCompartmentId(j, DefaultCompartment()))
                        Log("Own network: %s: SetJobCompartmentId = %lu", SeatLabel(s).c_str(), r);
                    return j;
                };
                slot->shellPids.insert(pid);
                HANDLE p = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                // A process already in a job (RuntimeBroker in DcomLaunch's, a packaged app such as Settings in
                // its container's) can only join a job that becomes a child of that one, and a job has one
                // parent: the seat's shared job (Explorer in it) is refused, access denied. Such a process
                // gets an empty job of its own.
                BOOL inJob = FALSE;
                if (p) IsProcessInJob(p, nullptr, &inJob);
                HANDLE job = nullptr;
                if (inJob) job = makeJob();
                else {
                    if (!slot->shellJob) slot->shellJob = makeJob();
                    job = slot->shellJob;
                }
                const bool ok = p && job && AssignProcessToJobObject(job, p);
                const DWORD e = ok ? 0 : GetLastError();
                if (p) CloseHandle(p);
                if (inJob && job) {
                    if (ok) slot->nestedJobs[pid] = job;
                    else CloseHandle(job);
                }
                if (!ok) {
                    Log("Own network: %s: could not keep %ls (pid %lu) on the PC's network (%lu)", SeatLabel(s).c_str(), exe.c_str(), pid, e);
                    continue;
                }
                if (inJob) Log("Own network: %s: %ls (pid %lu, in a job already) kept on the PC's network with a job of its own", SeatLabel(s).c_str(), exe.c_str(), pid);
                if (!slot->shellLogged) {
                    Log("Own network: %s: its shell (%ls...) runs on the PC's network, what it starts on the seat's "
                        "(Windows' Wi-Fi status crashes in a seat's compartment)", SeatLabel(s).c_str(), exe.c_str());
                    slot->shellLogged = true;
                }
            }
            for (auto it = slot->shellPids.begin(); it != slot->shellPids.end();) it = alive.count(*it) ? std::next(it) : slot->shellPids.erase(it);
            for (auto it = slot->nestedJobs.begin(); it != slot->nestedJobs.end();) {
                if (alive.count(it->first)) { ++it; continue; }
                CloseHandle(it->second);
                it = slot->nestedJobs.erase(it);
            }
        }
    }
}

void SeatCompartment::Apply(const Config& cfg, DriverReport& rep)
{
    // A Wi-Fi adapter only with wifi_bridge on (Hyper-V rewrites the seats' MACs there; it depends on the router).
    const bool wifiBlocked = !AdapterAllowed(cfg);
    const bool supported = CheckOwnNetworkSupportCached();
    const bool usable = cfg.ownNetwork && supported && !wifiBlocked;
    // Which network the seats join: the bridge on an adapter (its name), or Splitseat's NAT.
    const std::string key = cfg.ownNetworkNat ? std::string(kNatKey) : cfg.ownNetworkAdapter;
    std::array<bool, kMaxSeats> want{};
    std::array<int32_t, kMaxSeats> session;
    session.fill(-1);
    for (int s = 1; s < cfg.seatCount && s < kMaxSeats; ++s)
        want[s] = usable && cfg.seats[s].enabled && cfg.seats[s].netMode == NetMode::Own;
    for (auto& sv : rep.seats)
        if (sv.seat < kMaxSeats) session[sv.seat] = sv.session;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        changed = want != want_ || session != session_ || adapter_ != key;
        dirty_ |= changed;
        want_ = want;
        kept_.fill(false); // on again: the config decides
        session_ = session;
        adapter_ = key;
        if (notify_ != cfg.ownNetworkNotify) { notify_ = cfg.ownNetworkNotify; watchChanged_ = dirty_ = changed = true; }
        for (int s = 0; s < kMaxSeats; ++s) seatName_[s] = cfg.seats[s].name.empty() ? SeatLabel(s) : cfg.seats[s].name;
    }
    if (changed) cv_.notify_all();

    // Report every seat set to Own, also when it cannot have it (then it acts as Shared).
    std::lock_guard<std::mutex> lock(mu_); // networkError_, seats_
    const std::string netErr = networkError_;
    for (int s = 1; s < cfg.seatCount && s < kMaxSeats; ++s) {
        const SeatConfig& sc = cfg.seats[s];
        if (!sc.enabled || sc.netMode != NetMode::Own) continue;
        DriverReport::SeatNet n;
        n.seat = (uint8_t)s;
        n.adapter = cfg.ownNetworkNat ? std::string("Own network (NAT behind this PC)")
                                      : "Own network" + (cfg.ownNetworkAdapter.empty() ? std::string() : " via " + cfg.ownNetworkAdapter);
        if (!cfg.ownNetwork) { n.state = DriverReport::NetError; n.detail = "Own network is switched off: Shared for now"; }
        else if (!supported) { n.state = DriverReport::NetError; n.detail = "this PC does not support Own network: Shared for now"; }
        else if (wifiBlocked) { n.state = DriverReport::NetError; n.detail = cfg.ownNetworkAdapter + " is Wi-Fi: turn on bridging over Wi-Fi (experimental) or choose a wired adapter"; }
        else if (key.empty()) { n.state = DriverReport::NetError; n.detail = "choose the adapter seats join the LAN through (Network details > Own network)"; }
        else if (!netErr.empty()) { n.state = DriverReport::NetError; n.detail = netErr; }
        else if (SeatSlot* slot = seats_[s].get()) {
            std::lock_guard<std::mutex> slotLock(slot->mu);
            n.state = slot->state;
            n.address = slot->address;
            n.detail = slot->detail;
        } else {
            n.detail = "setting up its network";
        }
        rep.seatNet.push_back(n);
    }
}

bool SeatCompartment::CheckOwnNetworkSupportCached()
{
    static const bool ok = CheckOwnNetworkSupport().available && Api().ok;
    return ok;
}

void SeatCompartment::Stop(bool keepSignedInSeats)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (int s = 0; s < kMaxSeats; ++s) {
            // Kept signed in (only disconnected): its programs keep running, so its network stays
            // until its session ends (the worker watches) or the next On decides.
            const SeatSlot* slot = seats_[s].get();
            kept_[s] = keepSignedInSeats && slot && slot->ready && slot->attachedSession > 0 && SessionExists((DWORD)slot->attachedSession);
            want_[s] = kept_[s];
            if (kept_[s]) Log("Own network: %s stays on its own network while Splitseat is off (kept signed in)", SeatLabel(s).c_str());
        }
        session_.fill(-1);
        dirty_ = true;
        stopping_ = true;
    }
    cv_.notify_all();
    // Wait until the worker has taken everything down.
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::seconds(60), [this] { return !stopping_ || quit_; });
}

void SeatCompartment::Worker()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(mu_);
            bool anyReady = false;
            for (auto& s : seats_) anyReady |= s && s->ready;
            // While seats have compartments, Windows may delete one (RepairCompartments): with the
            // notification (Watch) an interface deletion wakes us at once and this is a backstop;
            // without it, every second.
            const int secs = !anyReady ? 5 : notify_ ? 10 : 1;
            cv_.wait_for(lock, std::chrono::seconds(secs), [this] { return dirty_ || quit_; });
            if (quit_) break;
            dirty_ = false;
        }
        // A seat kept on its network while off (kept signed in) whose session has ended: down.
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (int s = 0; s < kMaxSeats; ++s) {
                const SeatSlot* slot = seats_[s].get();
                if (kept_[s] && (!slot || slot->attachedSession <= 0 || !SessionExists((DWORD)slot->attachedSession))) {
                    kept_[s] = want_[s] = false;
                    Log("Own network: %s's kept session has ended", SeatLabel(s).c_str());
                }
            }
        }
        Reconcile();
        RepairCompartments();
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_) {
            bool anyKept = false, any = false;
            for (int s = 0; s < kMaxSeats; ++s) {
                anyKept |= kept_[s];
                any |= seats_[s] != nullptr && !kept_[s];
            }
            if (!anyKept) any |= haveNetwork_;
            if (!any) { stopping_ = false; cv_.notify_all(); }
        }
    }
    CoUninitialize();
}

// own_network_watch=notify: Windows' interface-change notification, registered from a thread in
// the seat's compartment (registered from the default one it sees nothing of other compartments;
// VM: the loopback's deletion arrived ~40 ms after the packaged app closed, and the registration
// keeps working after the compartment is restored). It only wakes the worker, which checks.
void WINAPI SeatCompartment::OnInterfaceChange(PVOID context, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE type)
{
    if (type != MibDeleteInstance) return;
    auto* self = (SeatCompartment*)context;
    {
        std::lock_guard<std::mutex> lock(self->mu_);
        self->dirty_ = true;
    }
    self->cv_.notify_all();
}

void SeatCompartment::Watch(int seat, SeatSlot& slot)
{
    if (slot.watch || !slot.compartment) return;
    const ULONG before = GetCurrentThreadCompartmentId();
    DWORD r = SetCurrentThreadCompartmentId(slot.compartment);
    if (r == NO_ERROR) r = NotifyIpInterfaceChange(AF_INET, OnInterfaceChange, this, FALSE, &slot.watch);
    SetCurrentThreadCompartmentId(before);
    if (r != NO_ERROR) {
        slot.watch = nullptr;
        Log("Own network: %s: no change notification for its compartment (%lu); checking every 10 s only", SeatLabel(seat).c_str(), r);
    }
}

// Not while holding mu_: CancelMibChangeNotify2 waits for a running callback, which takes mu_.
void SeatCompartment::Unwatch(SeatSlot& slot)
{
    if (slot.watch) CancelMibChangeNotify2(slot.watch);
    slot.watch = nullptr;
}

// A seat's compartment that Windows deleted (see CompartmentIntact): registered again, same ID.
void SeatCompartment::RepairCompartments()
{
    // own_network_watch changed: notification on or off for the seats that have compartments.
    bool switchWatch = false, notify = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        switchWatch = watchChanged_;
        notify = notify_;
        watchChanged_ = false;
    }
    if (switchWatch)
        for (int s = 1; s < kMaxSeats; ++s) {
            SeatSlot* slot = seats_[s].get(); // only the worker adds or removes slots
            if (!slot || !slot->ready) continue;
            if (notify) Watch(s, *slot);
            else Unwatch(*slot);
        }
    for (int s = 1; s < kMaxSeats; ++s) {
        GUID guid;
        ULONG id;
        {
            std::lock_guard<std::mutex> lock(mu_);
            SeatSlot* slot = seats_[s].get();
            if (!slot || !slot->ready || !slot->compartment) continue;
            guid = slot->ns; // HNS: the namespace ID is the compartment's GUID
            id = slot->compartment;
        }
        if (CompartmentIntact(id)) continue;
        const DWORD r = RecreateCompartment(guid, id);
        ++repairs_[s];
        Log("Own network: Windows deleted %s's network compartment %lu (a packaged app closed in the seat; Windows assumes "
            "the compartment was the app's): %s (%lu)", SeatLabel(s).c_str(), id, r == NO_ERROR ? "restored" : "could not restore", r);
    }
}

void SeatCompartment::Reconcile()
{
    std::array<bool, kMaxSeats> want;
    std::array<int32_t, kMaxSeats> session;
    std::string adapter;
    {
        std::lock_guard<std::mutex> lock(mu_);
        want = want_;
        session = session_;
        adapter = adapter_;
    }
    bool anyWanted = false;
    for (bool w : want) anyWanted |= w;

    // Seats no longer wanted (or all of them, when the adapter changed) go first.
    const bool adapterChanged = haveNetwork_ && networkAdapter_ != adapter;
    for (int s = 0; s < kMaxSeats; ++s)
        if (seats_[s] && (!want[s] || adapterChanged || adapter.empty())) {
            TearDownSeat(s, *seats_[s]);
            {
                std::lock_guard<std::mutex> lock(mu_);
                seats_[s].reset();
            }
            SaveState();
        }
    if (haveNetwork_ && (!anyWanted || adapterChanged || adapter.empty())) { DeleteNetwork(); SaveState(); }
    if (!anyWanted || adapter.empty()) return;

    std::string err;
    if (!haveNetwork_) {
        // After a failure, wait before trying again (30 s, doubling up to 5 min); another network
        // (adapter or type) is tried at once.
        const ULONGLONG now = GetTickCount64();
        if (adapter == failedKey_ && now < nextNetworkTry_) return;
        if (!EnsureNetwork(adapter, err)) {
            networkBackoff_ = adapter == failedKey_ ? std::min<ULONGLONG>(networkBackoff_ * 2, 300000) : 30000;
            failedKey_ = adapter;
            nextNetworkTry_ = now + networkBackoff_;
            Log("Own network: trying again in %llu s", networkBackoff_ / 1000);
            std::lock_guard<std::mutex> lock(mu_);
            networkError_ = err + " (trying again in " + std::to_string(networkBackoff_ / 1000) + " s)";
            return;
        }
        failedKey_.clear();
        SaveState();
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        networkError_.clear();
    }
    for (int s = 1; s < kMaxSeats; ++s) {
        if (!want[s] || seats_[s]) continue;
        auto slot = std::make_unique<SeatSlot>();
        std::string name;
        {
            std::lock_guard<std::mutex> lock(mu_);
            name = seatName_[s];
        }
        slot->mac = SeatMac(pcName_, s);
        slot->hostName = HostName(pcName_, name);
        if (!SetUpSeat(s, *slot, err)) {
            slot->Status(DriverReport::NetError, err);
            Log("Own network: %s: %s", SeatLabel(s).c_str(), err.c_str());
            TearDownSeat(s, *slot); // whatever part of it exists
            // Keep the slot (reports the error); retried after the adapter or setting changes.
            {
                std::lock_guard<std::mutex> lock(mu_);
                seats_[s] = std::move(slot);
            }
            SaveState();
            continue;
        }
        slot->ready = true;
        bool notify;
        {
            std::lock_guard<std::mutex> lock(mu_);
            notify = notify_;
        }
        if (notify) Watch(s, *slot);
        {
            std::lock_guard<std::mutex> lock(mu_);
            seats_[s] = std::move(slot);
        }
        cv_.notify_all(); // AttachBeforeSignIn may be waiting for it
        SaveState();
    }
    // Sessions: a seat's session (when it has one) in its compartment. Normally done already
    // before its sign-in (AttachBeforeSignIn); this catches a session that existed before.
    bool changed = false;
    for (int s = 1; s < kMaxSeats; ++s) {
        std::lock_guard<std::mutex> lock(mu_);
        SeatSlot* slot = seats_[s].get();
        if (!slot || !slot->ready || session[s] <= 0 || slot->attachedSession == session[s]) continue;
        changed |= AttachLocked(s, *slot, (uint32_t)session[s], "after its sign-in: programs it starts from now use it");
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        changed |= stateDirty_;
        stateDirty_ = false;
    }
    if (changed) SaveState();
}

// mu_ held. The session into the seat's compartment.
bool SeatCompartment::AttachLocked(int seat, SeatSlot& slot, uint32_t session, const char* when)
{
    const DWORD r = SetSessionCompartmentId(session, slot.compartment);
    if (r != NO_ERROR) {
        Log("Own network: %s: SetSessionCompartmentId(%u, %u) = %lu", SeatLabel(seat).c_str(), session, slot.compartment, r);
        return false;
    }
    slot.attachedSession = (int32_t)session;
    slot.sessions.insert(session);
    Log("Own network: %s session %u in compartment %u (%s)", SeatLabel(seat).c_str(), session, slot.compartment, when);
    return true;
}

// A session of a seat that is not on Own network (or whose Own network is off): if its ID still
// points at a compartment from earlier (IDs are reused, Windows keeps the setting), back to the
// default one, so its programs get this PC's network.
void SeatCompartment::EnsureDefaultCompartment(int seat, uint32_t session)
{
    const ULONG c = GetSessionCompartmentId(session), def = DefaultCompartment();
    if (c == def || c == 0) return;
    const DWORD r = SetSessionCompartmentId(session, def);
    Log("Own network: %s session %u was set to compartment %lu (an earlier session with that ID): back to the PC's network (%lu)",
        SeatLabel(seat).c_str(), session, c, r);
}

bool SeatCompartment::AdapterAllowed(const Config& cfg)
{
    return cfg.ownNetworkNat || cfg.wifiBridge || !IsWifiAdapter(cfg.ownNetworkAdapter);
}

bool SeatCompartment::AttachBeforeSignIn(int seat, uint32_t session, DWORD timeoutMs)
{
    if (seat < 1 || seat >= kMaxSeats) return false;
    std::unique_lock<std::mutex> lock(mu_);
    if (!want_[seat]) { want_[seat] = true; dirty_ = true; cv_.notify_all(); } // before the engine's first pass
    const bool ok = cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                 [&] { return quit_ || (seats_[seat] && seats_[seat]->ready); });
    if (!ok || quit_) {
        Log("Own network: %s session %u signs in without its own network (not ready after %lu ms); "
            "it joins once ready, but programs started before then stay on the PC's network",
            SeatLabel(seat).c_str(), session, timeoutMs);
        return false;
    }
    SeatSlot& slot = *seats_[seat];
    // Already in (the worker saw the session first): still wait for the address below.
    const bool attached = slot.attachedSession == (int32_t)session || AttachLocked(seat, slot, session, "before its sign-in");
    if (attached && slot.attachedSession == (int32_t)session) stateDirty_ = dirty_ = true; // the worker writes the state file
    lock.unlock();
    cv_.notify_all();
    if (!attached) return false;

    // Hold the sign-in until the seat has its address too, so what starts at logon (Steam...)
    // starts online. The slot stays (only the worker removes it, after Stop's want_ change).
    const ULONGLONG until = GetTickCount64() + 15000;
    for (;;) {
        {
            std::lock_guard<std::mutex> l(mu_);
            SeatSlot* sl = seats_[seat].get();
            if (!sl || quit_ || stopping_) return true;
            std::lock_guard<std::mutex> st(sl->mu);
            if (sl->state == DriverReport::NetActive) {
                Log("Own network: %s has its address %s; its sign-in goes on", SeatLabel(seat).c_str(), sl->address.c_str());
                return true;
            }
        }
        if (GetTickCount64() >= until) {
            Log("Own network: %s has no address yet (15 s); its sign-in goes on, programs started now may be offline for a moment",
                SeatLabel(seat).c_str());
            return true;
        }
        Sleep(200);
    }
}

// Splitseat's NAT (own_network_type=nat): an HNS NAT network on a private subnet. HNS gives each
// endpoint an address there (its own DHCP) and NATs it out through whatever this PC is connected
// by (Wi-Fi included). An existing one (a crash) is reused.
bool SeatCompartment::EnsureNatNetwork(std::string& err)
{
    const Hcn& h = Api();
    PWSTR list = nullptr, rec = nullptr;
    if (SUCCEEDED(h.EnumNetworks(L"", &list, &rec)) && list) {
        const std::string ids = Utf8(list);
        CoTaskMemFree(list);
        for (size_t p = ids.find('"'); p != std::string::npos; p = ids.find('"', p + 1)) {
            const size_t q = ids.find('"', p + 1);
            if (q == std::string::npos) break;
            GUID id;
            Handle net = nullptr;
            if (ParseGuid(ids.substr(p + 1, q - p - 1), id) && SUCCEEDED(h.OpenNetwork(id, &net, &rec))) {
                PWSTR props = nullptr;
                if (SUCCEEDED(h.QueryNetwork(net, L"", &props, &rec)) && props) {
                    const std::string j = Utf8(props);
                    CoTaskMemFree(props);
                    if (JsonString(j, "Name") == kNatName && JsonString(j, "Type") == "NAT") {
                        h.CloseNetwork(net);
                        network_ = id;
                        haveNetwork_ = networkOurs_ = true;
                        networkAdapter_ = kNatKey;
                        Log("Own network: reusing Splitseat's NAT");
                        return true;
                    }
                }
                h.CloseNetwork(net);
            }
            p = q;
        }
    } else if (rec) CoTaskMemFree(rec);

    GUID id;
    CoCreateGuid(&id);
    const std::string settings = std::string("{\"SchemaVersion\":{\"Major\":2,\"Minor\":0},\"Name\":\"") + kNatName +
                                 "\",\"Type\":\"NAT\",\"Ipams\":[{\"Type\":\"Static\",\"Subnets\":[{\"IpAddressPrefix\":\"" + kNatSubnet +
                                 "\",\"Routes\":[{\"NextHop\":\"" + kNatGateway + "\",\"DestinationPrefix\":\"0.0.0.0/0\"}]}]}]}";
    Handle net = nullptr;
    rec = nullptr;
    const HRESULT hr = h.CreateNetwork(id, W(settings).c_str(), &net, &rec);
    if (FAILED(hr)) {
        err = std::string("could not create Splitseat's NAT (") + kNatSubnet + "): " + HcnError(hr, rec);
        Log("Own network: %s", err.c_str());
        return false;
    }
    h.CloseNetwork(net);
    network_ = id;
    haveNetwork_ = networkOurs_ = true;
    networkAdapter_ = kNatKey;
    Log("Own network: Splitseat's NAT %s (%s)", GuidText(id).c_str(), kNatSubnet);
    return true;
}

// The HNS network of a Hyper-V switch with this name. HNS lists switches it did not create (made
// with New-VMSwitch) only through its v1 interface (GET /networks, as Name and/or SwitchName);
// HcnEnumerateNetworks (v2) leaves them out (user's PC). The ID works with the v2 calls.
static bool FindHnsNetwork(const std::string& name, GUID& found)
{
    const Hcn& h = Api();
    PWSTR resp = nullptr;
    if (SUCCEEDED(h.HnsCall(L"GET", L"/networks", L"", &resp)) && resp) {
        const std::string j = Utf8(resp);
        CoTaskMemFree(resp);
        // Each network object: find "Name":"<name>" or "SwitchName":"<name>", then the nearest "ID" of that object.
        for (const std::string key : { "\"Name\":\"" + JsonEscape(name) + "\"", "\"SwitchName\":\"" + JsonEscape(name) + "\"" }) {
            const size_t at = j.find(key);
            if (at == std::string::npos) continue;
            const size_t start = j.rfind("{\"ActivityId\"", at) != std::string::npos ? j.rfind("{\"ActivityId\"", at) : j.rfind('{', at);
            const size_t idAt = j.find("\"ID\":\"", start);
            if (idAt == std::string::npos) continue;
            if (ParseGuid(j.substr(idAt + 6, 36), found)) return true;
        }
    } else if (resp) CoTaskMemFree(resp);
    // HNS's own networks are listed by v2 too.
    PWSTR list = nullptr, rec = nullptr;
    if (FAILED(h.EnumNetworks(L"", &list, &rec)) || !list) {
        if (rec) CoTaskMemFree(rec);
        return false;
    }
    const std::string ids = Utf8(list);
    CoTaskMemFree(list);
    for (size_t p = ids.find('"'); p != std::string::npos; p = ids.find('"', p + 1)) {
        const size_t q = ids.find('"', p + 1);
        if (q == std::string::npos) break;
        GUID id;
        Handle net = nullptr;
        if (ParseGuid(ids.substr(p + 1, q - p - 1), id) && SUCCEEDED(h.OpenNetwork(id, &net, &rec))) {
            PWSTR props = nullptr;
            bool match = false;
            if (SUCCEEDED(h.QueryNetwork(net, L"", &props, &rec)) && props) {
                match = JsonString(Utf8(props), "Name") == name;
                CoTaskMemFree(props);
            }
            h.CloseNetwork(net);
            if (match) { found = id; return true; }
        }
        p = q;
    }
    return false;
}

// Bridging onto Wi-Fi (wifi_bridge): HNS refuses to bind a Wi-Fi adapter to a switch of its own
// ("failed to bind external adapter to vswitch", 0x80070057, the user's PC), but Hyper-V's own
// external switch accepts Wi-Fi (it rewrites the seats' MACs), and HNS lists that switch as a
// Transparent network of the same name. Endpoints on it work (user's PC, UniFi over Wi-Fi: the
// seat's adapter got 192.168.0.175 from the router through our DHCP). Needs the Hyper-V role.
bool SeatCompartment::EnsureHyperVSwitch(const std::string& adapter, std::string& err)
{
    const std::string name = "Splitseat LAN (" + adapter + ")";
    GUID id;
    if (FindHnsNetwork(name, id)) {
        network_ = id;
        haveNetwork_ = true;
        networkOurs_ = false;
        vmSwitch_ = name;
        networkAdapter_ = adapter;
        Log("Own network: reusing the Hyper-V switch '%s'", name.c_str());
        return true;
    }
    std::string out;
    Log("Own network: creating the Hyper-V switch '%s' on %s (this PC's connection moves onto it: a short network blip)",
        name.c_str(), adapter.c_str());
    const DWORD r = RunPowerShell("New-VMSwitch -Name " + PsQuote(name) + " -NetAdapterName " + PsQuote(adapter) +
                                      " -AllowManagementOS $true -ErrorAction Stop | Out-Null",
                                  120000, out);
    if (r != 0) {
        err = "could not create the Hyper-V switch on " + adapter + " (needs the Hyper-V role): " + out.substr(0, 300);
        Log("Own network: %s", err.c_str());
        return false;
    }
    vmSwitch_ = name; // ours from here on, even if HNS does not list it in time (removed at Off)
    for (int i = 0; i < 40 && !FindHnsNetwork(name, id); ++i) Sleep(500);
    if (!FindHnsNetwork(name, id)) {
        err = "the Hyper-V switch on " + adapter + " did not appear as a network";
        Log("Own network: %s; removing the switch", err.c_str());
        RunPowerShell("Remove-VMSwitch -Name " + PsQuote(name) + " -Force -ErrorAction SilentlyContinue", 120000, out);
        vmSwitch_.clear();
        return false;
    }
    network_ = id;
    haveNetwork_ = true;
    networkOurs_ = false; // the switch is ours; HNS's network goes with it
    networkAdapter_ = adapter;
    Log("Own network: Hyper-V switch '%s' is network %s", name.c_str(), GuidText(id).c_str());
    return true;
}

bool SeatCompartment::EnsureNetwork(const std::string& adapter, std::string& err)
{
    if (adapter == kNatKey) return EnsureNatNetwork(err);
    if (IsWifiAdapter(adapter)) return EnsureHyperVSwitch(adapter, err);
    const Hcn& h = Api();
    // An existing "Splitseat LAN" (a crash, or made by hand) on the same adapter is reused.
    PWSTR list = nullptr, rec = nullptr;
    if (SUCCEEDED(h.EnumNetworks(L"", &list, &rec)) && list) {
        const std::string ids = Utf8(list);
        CoTaskMemFree(list);
        for (size_t p = ids.find('"'); p != std::string::npos; p = ids.find('"', p + 1)) {
            const size_t q = ids.find('"', p + 1);
            if (q == std::string::npos) break;
            GUID id;
            if (ParseGuid(ids.substr(p + 1, q - p - 1), id)) {
                Handle net = nullptr;
                if (SUCCEEDED(h.OpenNetwork(id, &net, &rec))) {
                    PWSTR props = nullptr;
                    if (SUCCEEDED(h.QueryNetwork(net, L"", &props, &rec)) && props) {
                        const std::string j = Utf8(props);
                        CoTaskMemFree(props);
                        if (JsonString(j, "Name") == kNetworkName && JsonString(j, "Type") == "Transparent" &&
                            j.find("\"NetworkAdapterName\":\"" + JsonEscape(adapter) + "\"") != std::string::npos) {
                            network_ = id;
                            haveNetwork_ = true;
                            networkOurs_ = true;
                            networkAdapter_ = adapter;
                            h.CloseNetwork(net);
                            Log("Own network: reusing the network on %s", adapter.c_str());
                            return true;
                        }
                    }
                    h.CloseNetwork(net);
                }
            }
            p = q;
        }
    } else if (rec) CoTaskMemFree(rec);

    GUID id;
    CoCreateGuid(&id);
    const std::string settings = std::string("{\"SchemaVersion\":{\"Major\":2,\"Minor\":0},\"Name\":\"") + kNetworkName +
                                 "\",\"Type\":\"Transparent\",\"Policies\":[{\"Type\":\"NetAdapterName\",\"Settings\":{\"NetworkAdapterName\":\"" +
                                 JsonEscape(adapter) + "\"}}]}";
    Log("Own network: creating the network on %s (the adapter moves onto a virtual switch: a short network blip)", adapter.c_str());
    Handle net = nullptr;
    rec = nullptr;
    const HRESULT hr = h.CreateNetwork(id, W(settings).c_str(), &net, &rec);
    if (FAILED(hr)) {
        err = "could not create the network on " + adapter + ": " + HcnError(hr, rec);
        Log("Own network: %s", err.c_str());
        return false;
    }
    h.CloseNetwork(net);
    network_ = id;
    haveNetwork_ = true;
    networkOurs_ = true;
    networkAdapter_ = adapter;
    Log("Own network: network %s on %s", GuidText(id).c_str(), adapter.c_str());
    return true;
}

void SeatCompartment::DeleteNetwork()
{
    if (!haveNetwork_ && vmSwitch_.empty()) return;
    if (networkOurs_) {
        PWSTR rec = nullptr;
        const HRESULT hr = Api().DeleteNetwork(network_, &rec);
        Log("Own network: network on %s deleted (%s)", networkAdapter_.c_str(), HcnError(hr, rec).c_str());
    }
    if (!vmSwitch_.empty()) { // the Hyper-V switch for Wi-Fi: this PC's connection goes back onto the adapter itself
        std::string out;
        const DWORD r = RunPowerShell("Remove-VMSwitch -Name " + PsQuote(vmSwitch_) + " -Force -ErrorAction Stop", 120000, out);
        Log("Own network: Hyper-V switch '%s' removed (%lu%s%s)", vmSwitch_.c_str(), r, out.empty() ? "" : ": ", out.substr(0, 200).c_str());
        vmSwitch_.clear();
    }
    haveNetwork_ = false;
    networkOurs_ = false;
    networkAdapter_.clear();
}

bool SeatCompartment::SetUpSeat(int seat, SeatSlot& slot, std::string& err)
{
    const Hcn& h = Api();
    PWSTR rec = nullptr;
    // ---- the namespace = the compartment (ReadyOnCreate: now, not when a container starts)
    CoCreateGuid(&slot.ns);
    Handle ns = nullptr;
    HRESULT hr = h.CreateNamespace(slot.ns, L"{\"SchemaVersion\":{\"Major\":2,\"Minor\":0},\"Type\":\"Host\",\"ReadyOnCreate\":true}", &ns, &rec);
    if (FAILED(hr)) { err = "could not make its network: " + HcnError(hr, rec); return false; }
    slot.hasNs = true;
    PWSTR props = nullptr;
    if (SUCCEEDED(h.QueryNamespace(ns, L"", &props, &rec)) && props) {
        const long c = JsonNumber(Utf8(props), "CompartmentId");
        CoTaskMemFree(props);
        if (c > 1) slot.compartment = (uint32_t)c;
    }
    if (!slot.compartment) { h.CloseNamespace(ns); err = "its network has no compartment"; return false; }

    // ---- the endpoint: the seat's adapter with its own fixed MAC
    Handle net = nullptr;
    hr = h.OpenNetwork(network_, &net, &rec);
    if (FAILED(hr)) { h.CloseNamespace(ns); err = "the network is gone: " + HcnError(hr, rec); return false; }
    CoCreateGuid(&slot.ep);
    std::string name;
    {
        std::lock_guard<std::mutex> lock(mu_);
        name = seatName_[seat];
    }
    const std::string settings = "{\"SchemaVersion\":{\"Major\":2,\"Minor\":0},\"Name\":\"Splitseat " + JsonEscape(name) +
                                 "\",\"HostComputeNetwork\":\"" + GuidText(network_) + "\",\"MacAddress\":\"" + MacText(slot.mac) + "\"}";
    Handle ep = nullptr;
    hr = h.CreateEndpoint(net, slot.ep, W(settings).c_str(), &ep, &rec);
    h.CloseNetwork(net);
    if (FAILED(hr)) { h.CloseNamespace(ns); err = "could not make its adapter: " + HcnError(hr, rec); return false; }
    slot.hasEp = true;
    h.CloseEndpoint(ep);

    // ---- into the namespace, then the host attach (the adapter appears in the compartment)
    const std::string add = "{\"ResourceType\":\"Endpoint\",\"RequestType\":\"Add\",\"Settings\":{\"EndpointId\":\"" + GuidText(slot.ep) + "\"}}";
    hr = h.ModifyNamespace(ns, W(add).c_str(), &rec);
    h.CloseNamespace(ns);
    if (FAILED(hr)) { err = "could not connect its adapter: " + HcnError(hr, rec); return false; }
    PWSTR resp = nullptr;
    const std::string body = "{\"SystemType\":\"Host\",\"CompartmentId\":" + std::to_string(slot.compartment) + "}";
    hr = h.HnsCall(L"POST", W("/endpoints/" + GuidText(slot.ep) + "/attach").c_str(), W(body).c_str(), &resp);
    const std::string answer = resp ? Utf8(resp) : std::string();
    if (resp) CoTaskMemFree(resp);
    if (FAILED(hr) || answer.find("\"Success\":true") == std::string::npos) {
        err = "could not attach its adapter: " + HcnError(hr, nullptr) + " " + answer;
        return false;
    }
    Log("Own network: %s has compartment %u, adapter MAC %s", SeatLabel(seat).c_str(), slot.compartment, MacText(slot.mac).c_str());

    // ---- its DHCP client
    slot.stop = false;
    slot.nat = networkAdapter_ == kNatKey;
    slot.dhcp = slot.nat ? std::thread(NatAddressLoop, &slot, seat) : std::thread(DhcpLoop, &slot, seat);
    return true;
}

void SeatCompartment::TearDownSeat(int seat, SeatSlot& slot)
{
    const Hcn& h = Api();
    Unwatch(slot); // before the compartment goes: its deletion is not Windows' doing then
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (slot.shellJob) { CloseHandle(slot.shellJob); slot.shellJob = nullptr; } // its processes keep compartment 1; the session goes back to it too
        slot.shellPids.clear();
        for (auto& [pid, job] : slot.nestedJobs) CloseHandle(job);
        slot.nestedJobs.clear();
    }
    if (slot.dhcp.joinable()) {
        slot.stop = true;
        SetEvent(slot.wake);
        slot.dhcp.join();
    }
    // The session back in the default compartment (if it still exists). Programs it started while
    // in the seat's compartment keep that one; it goes away below, so they lose the network.
    std::set<uint32_t> sessions;
    {
        std::lock_guard<std::mutex> lock(mu_);
        sessions.swap(slot.sessions);
        slot.attachedSession = -1;
        slot.ready = false;
    }
    for (uint32_t id : sessions)
        if (GetSessionCompartmentId(id) == slot.compartment) SetSessionCompartmentId(id, DefaultCompartment());
    PWSTR rec = nullptr;
    if (slot.hasEp) {
        const HRESULT hr = h.DeleteEndpoint(slot.ep, &rec);
        if (FAILED(hr)) Log("Own network: %s: deleting its adapter: %s", SeatLabel(seat).c_str(), HcnError(hr, rec).c_str());
        slot.hasEp = false;
    }
    if (slot.hasNs) {
        rec = nullptr;
        const HRESULT hr = h.DeleteNamespace(slot.ns, &rec);
        if (FAILED(hr)) Log("Own network: %s: deleting its network: %s", SeatLabel(seat).c_str(), HcnError(hr, rec).c_str());
        slot.hasNs = false;
    }
    Log("Own network: %s's network taken down", SeatLabel(seat).c_str());
}

// What exists, one line each: "network <guid>", "namespace <guid>", "endpoint <guid>",
// "session <id> <compartment>". Read back by CleanupAfterCrash.
void SeatCompartment::SaveState()
{
    std::lock_guard<std::mutex> lock(mu_); // attachedSession (and seats_) may change on other threads
    std::ostringstream o;
    if (haveNetwork_ && networkOurs_) o << "network " << GuidText(network_) << "\n";
    if (!vmSwitch_.empty()) o << "vmswitch " << vmSwitch_ << "\n"; // the name to the end of the line
    for (auto& s : seats_) {
        if (!s) continue;
        if (s->hasEp) o << "endpoint " << GuidText(s->ep) << "\n";
        if (s->hasNs) o << "namespace " << GuidText(s->ns) << "\n";
        for (uint32_t id : s->sessions) o << "session " << id << " " << s->compartment << "\n";
    }
    const std::string text = o.str();
    if (text.empty()) DeleteFileW(Wide(StatePath()).c_str());
    else WriteFileAtomic(StatePath(), text);
}

void SeatCompartment::CleanupAfterCrash()
{
    std::string text;
    if (!ReadFileUtf8(StatePath(), text)) return;
    const Hcn& h = Api();
    if (!h.ok) return;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<std::string> lines;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) lines.push_back(l);
    // Sessions first, then endpoints, namespaces, the network.
    for (const char* kind : { "session", "endpoint", "namespace", "network" }) {
        for (auto& l : lines) {
            std::istringstream ls(l);
            std::string k, a, b;
            ls >> k >> a >> b;
            if (k != kind) continue;
            PWSTR rec = nullptr;
            GUID g;
            if (k == "session") {
                const ULONG session = strtoul(a.c_str(), nullptr, 10), comp = strtoul(b.c_str(), nullptr, 10);
                if (GetSessionCompartmentId(session) == comp) SetSessionCompartmentId(session, DefaultCompartment());
            } else if (ParseGuid(a, g)) {
                const HRESULT hr = k == "endpoint" ? h.DeleteEndpoint(g, &rec) : k == "namespace" ? h.DeleteNamespace(g, &rec) : h.DeleteNetwork(g, &rec);
                Log("Own network: removed %s %s left from an earlier run (%s)", k.c_str(), a.c_str(), HcnError(hr, rec).c_str());
            }
        }
    }
    // Last: a Hyper-V switch Splitseat made for bridging onto Wi-Fi (this PC's connection runs through it).
    for (auto& l : lines)
        if (l.rfind("vmswitch ", 0) == 0) {
            std::string out;
            const std::string name = l.substr(9);
            const DWORD r = RunPowerShell("Remove-VMSwitch -Name " + PsQuote(name) + " -Force -ErrorAction Stop", 120000, out);
            Log("Own network: removed the Hyper-V switch '%s' left from an earlier run (%lu)", name.c_str(), r);
        }
    DeleteFileW(Wide(StatePath()).c_str());
    CoUninitialize();
}
