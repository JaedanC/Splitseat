// Seat network addresses (see seat_network.h).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <sddl.h>
#include <wtsapi32.h>

#include "seat_network.h"

#include <multiseat/log.h>
#include <multiseat/strings.h>

#include <cstdio>

#include <map>
#include <sstream>

using namespace multiseat;

namespace {

// ------------------------------------------------------------------ the PC's adapters

struct NetAddr {
    uint32_t ip = 0;  // network order
    int prefix = 0;
    IP_DAD_STATE dad = IpDadStatePreferred;
};
struct NetIf {
    unsigned long index = 0;
    std::string name;
    bool up = false, dhcp = false;
    std::vector<NetAddr> addrs;
    const NetAddr* Find(uint32_t ip) const
    {
        for (auto& a : addrs) if (a.ip == ip) return &a;
        return nullptr;
    }
    // Its own usable address (not an APIPA 169.254.x.x one, not one being checked).
    const NetAddr* Main() const
    {
        for (auto& a : addrs)
            if ((a.ip & 0xFFFF) != 0xFEA9 && a.dad == IpDadStatePreferred) return &a;
        return nullptr;
    }
};

std::vector<NetIf> Snapshot()
{
    std::vector<NetIf> out;
    ULONG size = 32 * 1024;
    std::vector<BYTE> buf(size);
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, (PIP_ADAPTER_ADDRESSES)buf.data(), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto* a = (PIP_ADAPTER_ADDRESSES)buf.data(); a; a = a->Next) {
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        NetIf n;
        n.index = a->IfIndex;
        n.name = Utf8(a->FriendlyName);
        n.up = a->OperStatus == IfOperStatusUp;
        n.dhcp = (a->Flags & IP_ADAPTER_DHCP_ENABLED) != 0;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            NetAddr ad;
            ad.ip = ((sockaddr_in*)u->Address.lpSockaddr)->sin_addr.s_addr;
            ad.prefix = u->OnLinkPrefixLength;
            ad.dad = u->DadState;
            n.addrs.push_back(ad);
        }
        out.push_back(std::move(n));
    }
    return out;
}

const NetIf* ByName(const std::vector<NetIf>& ifs, const std::string& name)
{
    for (auto& i : ifs) if (EqualsI(i.name, name)) return &i;
    return nullptr;
}

// The adapter that carries 'name''s addresses: the adapter itself, or, when it is bound to a
// Hyper-V external virtual switch (Own network's bridge, or one made by hand), the switch's
// "vEthernet (<name>)", which then holds the PC's address while the adapter has none.
const NetIf* CarrierByName(const std::vector<NetIf>& ifs, const std::string& name)
{
    const NetIf* a = ByName(ifs, name);
    if (a && a->Main()) return a;
    const NetIf* v = ByName(ifs, "vEthernet (" + name + ")");
    return v && v->Main() ? v : a;
}

std::string WithPrefix(uint32_t ip, int prefix) { return FormatIpv4(ip) + "/" + std::to_string(prefix); }

// ------------------------------------------------------------------ netsh

// Runs netsh with these arguments, without a window. Exit code; its output in 'out'.
DWORD Netsh(const std::wstring& args, std::string& out)
{
    out.clear();
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return GetLastError();
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(sys) + L"\\netsh.exe\" " + args;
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
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    while (!out.empty() && (out.back() == '\r' || out.back() == '\n' || out.back() == ' ')) out.pop_back();
    while (!out.empty() && (out.front() == '\r' || out.front() == '\n' || out.front() == ' ')) out.erase(out.begin());
    return code;
}

std::wstring W(const std::string& s) { return Wide(s); }

// Windows 10 2004+ lets an adapter keep DHCP while it has addresses of its own. Without it,
// adding an address turns DHCP off (and the PC's own leased address goes).
bool CoexistenceOn(unsigned long ifIndex)
{
    std::string out;
    if (Netsh(L"interface ipv4 show interface interface=" + std::to_wstring(ifIndex), out) != 0) return false;
    std::istringstream lines(out);
    for (std::string line; std::getline(lines, line);)
        if (line.find("oexistence") != std::string::npos) return line.find("enabled") != std::string::npos;
    return false; // too old a Windows to have the setting
}

// The account signed in at the PC (the console session): the Desktop's sockets.
std::string ConsoleUserSid(std::string& who)
{
    HANDLE token = nullptr;
    if (!WTSQueryUserToken(WTSGetActiveConsoleSessionId(), &token)) return {};
    std::string sid;
    BYTE buf[256];
    DWORD len = 0;
    if (GetTokenInformation(token, TokenUser, buf, sizeof(buf), &len)) {
        PSID p = ((TOKEN_USER*)buf)->User.Sid;
        wchar_t* text = nullptr;
        if (ConvertSidToStringSidW(p, &text)) { sid = Utf8(text); LocalFree(text); }
        wchar_t name[256], domain[256];
        DWORD nl = 256, dl = 256;
        SID_NAME_USE use;
        if (LookupAccountSidW(nullptr, p, name, &nl, domain, &dl, &use)) who = Utf8(name);
    }
    CloseHandle(token);
    return sid;
}

std::string StatePath() { return ProgramDataDir() + "\\net_state.txt"; }

} // namespace

// ------------------------------------------------------------------ SeatNetwork

void SeatNetwork::SaveState() const
{
    std::string text;
    for (auto& a : added_) text += "addr " + std::to_string(a.ifIndex) + " " + a.ip + "\n";
    if (text.empty()) DeleteFileW(Wide(StatePath()).c_str());
    else WriteFileAtomic(StatePath(), text);
}

void SeatNetwork::RemoveAddress(const Added& a)
{
    std::string out;
    const DWORD rc = Netsh(L"interface ipv4 delete address name=" + std::to_wstring(a.ifIndex) + L" address=" + W(a.ip) + L" store=active", out);
    if (rc == 0) Log("Seat network: removed %s (interface %lu)", a.ip.c_str(), a.ifIndex);
    else Log("Seat network: could not remove %s (interface %lu): %s", a.ip.c_str(), a.ifIndex, out.c_str());
}

void SeatNetwork::CleanupAfterCrash()
{
    std::string text;
    if (!ReadFileUtf8(StatePath(), text)) return;
    std::istringstream lines(text);
    for (std::string kind; lines >> kind;) {
        Added a;
        if (kind == "addr" && lines >> a.ifIndex >> a.ip) {
            std::string out;
            Netsh(L"interface ipv4 delete address name=" + std::to_wstring(a.ifIndex) + L" address=" + W(a.ip) + L" store=active", out);
            Log("Seat network: removed %s left from an earlier run (%s)", a.ip.c_str(), out.c_str());
        }
    }
    DeleteFileW(Wide(StatePath()).c_str());
}

void SeatNetwork::Stop()
{
    redirect_.Close();
    for (auto& a : added_) RemoveAddress(a);
    added_.clear();
    SaveState();
    driverStarted_ = false;
    nextDriverTry_ = 0;
}

void SeatNetwork::Apply(const Config& cfg, DriverReport& rep)
{
    std::vector<NetIf> ifs = Snapshot();
    std::vector<NetSeatRule> rules;
    std::set<Added> keep, toAdd;
    std::map<std::string, int> sidSeat;
    std::map<uint32_t, int> ipSeat;
    std::vector<uint32_t> local;
    for (auto& i : ifs)
        for (auto& a : i.addrs) local.push_back(a.ip);

    struct Pending { size_t report; Added add; unsigned long ifIndex; bool dhcp; std::string adapter; };
    std::vector<Pending> pending;

    for (int s = 0; s < cfg.seatCount && s < kMaxSeats; ++s) {
        const SeatConfig& sc = cfg.seats[s];
        // Own network seats are not this class's (no WFP rules): see SeatCompartment.
        if (!sc.enabled || sc.netMode == NetMode::Shared || sc.netMode == NetMode::Own) continue;
        DriverReport::SeatNet n;
        n.seat = (uint8_t)s;
        auto fail = [&](uint8_t state, const std::string& why) { n.state = state; n.detail = why; };

        // ---- which address
        uint32_t ip = 0;
        int prefix = 0;
        if (sc.netMode == NetMode::Static) {
            if (sc.staticIp.empty()) fail(DriverReport::NetError, "no address chosen");
            else if (!ParseIpv4(sc.staticIp, ip)) fail(DriverReport::NetError, "'" + sc.staticIp + "' is not an IPv4 address");
            else {
                const NetIf* holder = nullptr;
                const NetAddr* addr = nullptr;
                for (auto& i : ifs)
                    if ((addr = i.Find(ip)) != nullptr) { holder = &i; break; }
                if (holder) {
                    prefix = addr->prefix;
                    n.adapter = holder->name;
                    const Added key{ holder->index, sc.staticIp };
                    if (added_.count(key)) { keep.insert(key); n.added = true; }
                    if (addr->dad == IpDadStateDuplicate)
                        fail(DriverReport::NetError, "another device on the network already uses " + sc.staticIp + ": choose another address");
                    else if (addr->dad != IpDadStatePreferred)
                        fail(DriverReport::NetWaiting, "checking that " + sc.staticIp + " is free on the network");
                } else if (sc.staticAdapter.empty()) {
                    fail(DriverReport::NetError, "this PC has no address " + sc.staticIp + ": choose the adapter to add it to");
                } else if (const NetIf* to = CarrierByName(ifs, sc.staticAdapter); !to) {
                    fail(DriverReport::NetError, "no adapter '" + sc.staticAdapter + "' on this PC");
                } else if (!to->up || !to->Main()) {
                    n.adapter = to->name;
                    fail(DriverReport::NetWaiting, "'" + to->name + "' is not connected");
                } else {
                    const NetAddr* base = to->Main();
                    const uint32_t mask = PrefixToMask(base->prefix);
                    n.adapter = to->name;
                    prefix = base->prefix;
                    if ((ip & mask) != (base->ip & mask))
                        fail(DriverReport::NetError, sc.staticIp + " is not in " + to->name + "'s network (" +
                                                         WithPrefix(base->ip & mask, base->prefix) + ")");
                    else {
                        fail(DriverReport::NetWaiting, "adding " + sc.staticIp + " to " + to->name);
                        pending.push_back({ rep.seatNet.size(), Added{ to->index, sc.staticIp }, to->index, to->dhcp, to->name });
                    }
                }
            }
        } else { // Dhcp: the seat's own vNIC
            const std::string name = sc.dhcpAdapter.empty() ? "vEthernet (" + sc.name + ")" : sc.dhcpAdapter;
            n.adapter = name;
            const NetIf* vnic = ByName(ifs, name);
            if (!vnic) fail(DriverReport::NetError, "no adapter '" + name + "': create the seat's virtual adapter (Network page)");
            else if (!vnic->up) fail(DriverReport::NetWaiting, "'" + name + "' is not connected");
            else if (const NetAddr* a = vnic->Main()) { ip = a->ip; prefix = a->prefix; }
            else fail(DriverReport::NetWaiting, "waiting for the router to give '" + name + "' an address");
        }
        if (ip && prefix) n.address = WithPrefix(ip, prefix);
        if (ip) {
            auto [it, fresh] = ipSeat.emplace(ip, s);
            if (!fresh) fail(DriverReport::NetError, "same address as " + SeatLabel(it->second));
        }

        // ---- whose sockets
        std::string sid, err;
        if (s == 0) {
            // While a seat signs in, Splitseat disconnects the console for a moment (and the PC may
            // sit at its sign-in screen): keep the last account signed in at the PC until another
            // one signs in.
            std::string who;
            sid = ConsoleUserSid(who);
            if (!sid.empty()) desktopSid_ = sid;
            else sid = desktopSid_;
            if (sid.empty() && n.detail.empty()) fail(DriverReport::NetWaiting, "nobody is signed in at the PC");
        } else if (sc.account.empty()) {
            if (n.state != DriverReport::NetError) fail(DriverReport::NetError, "the seat has no Windows account");
        } else if ((sid = AccountSid(sc.account, &err)).empty()) {
            if (n.state != DriverReport::NetError) fail(DriverReport::NetError, err);
        }
        if (!sid.empty()) {
            auto [it, fresh] = sidSeat.emplace(sid, s);
            if (!fresh) { fail(DriverReport::NetError, "same Windows account as " + SeatLabel(it->second) + ": both cannot have their own address"); sid.clear(); }
        }

        if (n.detail.empty() && ip && !sid.empty()) {
            NetSeatRule r;
            r.seat = s;
            r.sid = sid;
            r.ipv4 = ip;
            r.mask = PrefixToMask(prefix);
            r.dualStack = sc.dualStack;
            r.local = local;
            rules.push_back(r);
            n.state = DriverReport::NetActive;
        }
        rep.seatNet.push_back(n);
    }

    // ---- addresses: add what is missing, remove what we added and nobody wants now
    for (auto& p : pending) toAdd.insert(p.add);
    for (auto it = added_.begin(); it != added_.end();) {
        if (!keep.count(*it) && !toAdd.count(*it)) { RemoveAddress(*it); it = added_.erase(it); SaveState(); }
        else ++it;
    }
    for (auto& p : pending) {
        DriverReport::SeatNet& n = rep.seatNet[p.report];
        if (p.dhcp && !CoexistenceOn(p.ifIndex)) {
            std::string out;
            Netsh(L"interface ipv4 set interface interface=" + std::to_wstring(p.ifIndex) + L" dhcpstaticipcoexistence=enabled", out);
            if (!CoexistenceOn(p.ifIndex)) {
                // Never add the address then: Windows would switch DHCP off on the adapter.
                n.state = DriverReport::NetError;
                n.detail = p.adapter + " gets its address by DHCP, and this Windows cannot add one next to it (needs Windows 10 2004 or later): "
                           "pick an address it already has, or give it a fixed address";
                Log("Seat network: DHCP/static coexistence on %s not possible: %s", p.adapter.c_str(), out.c_str());
                continue;
            }
            // Left on at Off: harmless (it only allows both), and switching it off again with
            // addresses of the user's own on the adapter could take DHCP away.
            Log("Seat network: DHCP/static coexistence switched on for %s", p.adapter.c_str());
        }
        uint32_t ip = 0, mask = 0;
        ParseIpv4(p.add.ip, ip);
        for (auto& i : ifs)
            if (i.index == p.ifIndex && i.Main()) mask = PrefixToMask(i.Main()->prefix);
        std::string out;
        const DWORD rc = Netsh(L"interface ipv4 add address name=" + std::to_wstring(p.ifIndex) + L" address=" + W(p.add.ip) +
                                   L" mask=" + W(FormatIpv4(mask)) + L" store=active skipassource=true", out);
        if (rc == 0) {
            added_.insert(p.add);
            SaveState();
            n.added = true;
            n.detail = "checking that " + p.add.ip + " is free on the network";
            Log("Seat network: added %s to %s for %s", p.add.ip.c_str(), p.adapter.c_str(), SeatLabel(n.seat).c_str());
        } else {
            n.state = DriverReport::NetError;
            n.detail = "could not add " + p.add.ip + " to " + p.adapter + ": " + out;
            Log("Seat network: adding %s to %s failed (%lu): %s", p.add.ip.c_str(), p.adapter.c_str(), rc, out.c_str());
        }
    }

    // ---- the driver and its rules
    if (rules.empty() && rep.seatNet.empty()) {
        redirect_.Apply({}); // nobody has an address of their own
        return;
    }
    if (!driverStarted_ && GetTickCount64() >= nextDriverTry_) {
        driverStarted_ = redirect_.StartDriver();
        driverError_ = driverStarted_ ? std::string() : redirect_.LastError();
        if (!driverStarted_) { nextDriverTry_ = GetTickCount64() + 30000; Log("Seat network: %s", driverError_.c_str()); }
        else redirect_.ResetStats();
    }
    if (!driverStarted_) {
        rep.netError = driverError_;
        for (auto& n : rep.seatNet)
            if (n.state == DriverReport::NetActive) { n.state = DriverReport::NetError; n.detail = driverError_; }
        return;
    }
    if (!(rules == redirect_.Applied())) {
        if (redirect_.Apply(rules)) {
            for (auto& r : rules) Log("Seat network: %s's sockets on %s", SeatLabel(r.seat).c_str(), FormatIpv4(r.ipv4).c_str());
        } else {
            rep.netError = redirect_.LastError();
            Log("Seat network: %s", rep.netError.c_str());
            for (auto& n : rep.seatNet)
                if (n.state == DriverReport::NetActive) { n.state = DriverReport::NetError; n.detail = rep.netError; }
            return;
        }
    }
    MSNET_STATS st{};
    if (redirect_.Stats(st))
        for (auto& n : rep.seatNet)
            if (n.seat < MSNET_MAX_SEATS) {
                n.binds = (uint32_t)st.Seats[n.seat].Binds;
                n.connects = (uint32_t)st.Seats[n.seat].Connects;
                n.errors = (uint32_t)st.Seats[n.seat].Errors;
            }
}
