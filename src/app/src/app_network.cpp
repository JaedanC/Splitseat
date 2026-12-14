// Network page: each seat's own address (the seat network driver, service/src/seat_network.h),
// the virtual switch for seats with their own adapter, the PC's adapters and listening sockets.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "app.h"
#include "ui_common.h"

#include <multiseat/net_redirect.h>

#include <shellapi.h>
#include <cstdio>

using namespace ui;
using multiseat::DriverReport;

namespace {

void StatusLine(bool ok, const char* label, const char* okText, const char* badText, const ImVec4& badColor = kWarn)
{
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetFontSize() * 10.0f);
    ImGui::TextColored(ok ? kGood : badColor, "%s", ok ? okText : badText);
}

bool IsApipa(const std::string& ip) { return ip.rfind("169.254.", 0) == 0; }

// An adapter's own address (not an APIPA one): index into ipv4, -1 = none.
int MainIndex(const NetAdapter& a)
{
    for (size_t i = 0; i < a.ipv4.size(); ++i)
        if (!IsApipa(a.ipv4[i]) && i < a.prefix.size()) return (int)i;
    return -1;
}

// Adapters a seat address can go on: connected, with an address of their own, on the LAN.
bool AddressCapable(const NetAdapter& a) { return a.up && !a.defaultSwitch && MainIndex(a) >= 0; }

const char* kSharedLabel = "Shared: this PC's address";

} // namespace

// ------------------------------------------------------------------ seat address picker

void App::DrawSeatAddressStatus(int s)
{
    const Seat& seat = seats_[s];
    if (seat.netMode == NetMode::Shared) return;
    ImGui::PushTextWrapPos(0.0f);
    const DriverReport* rep = service_.Connected() && service_.hasDriverReport ? &service_.driverReport : nullptr;
    const DriverReport::SeatNet* n = nullptr;
    if (rep)
        for (auto& e : rep->seatNet)
            if (e.seat == s) n = &e;
    bool present = false;
    for (auto& a : adapters_)
        for (auto& ip : a.ipv4) present |= ip == seat.staticIp;
    if (!IsOn()) {
        if (seat.netMode == NetMode::Static && !seat.staticIp.empty() && !present)
            ImGui::TextColored(kDim, "Added to %s while Splitseat is on.", seat.staticAdapter.empty() ? "(no adapter chosen)" : seat.staticAdapter.c_str());
        else
            ImGui::TextColored(kDim, "Applies while Splitseat is on.");
    } else if (!rep) {
        ImGui::TextColored(kDim, "Not connected to the service.");
    } else if (!n) {
        if (!rep->netError.empty()) ImGui::TextColored(kBad, "%s", rep->netError.c_str());
        else ImGui::TextColored(kDim, "Applying...");
    } else if (n->state == DriverReport::NetActive) {
        const uint32_t moved = n->binds + n->connects;
        ImGui::TextColored(kGood, "On %s", n->address.c_str());
        if (moved) {
            ImGui::SameLine();
            ImGui::TextColored(kDim, "%u connection%s moved", moved, moved == 1 ? "" : "s");
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s's programs use %s%s.\n%u sockets bound and %u connections moved onto it since Splitseat was switched on%s.",
                              seat.name.c_str(), n->address.c_str(),
                              n->added ? (" (Splitseat added it to " + n->adapter + "; it goes when Splitseat is off)").c_str() : (" on " + n->adapter).c_str(),
                              n->binds, n->connects, n->errors ? (", " + std::to_string(n->errors) + " could not be moved").c_str() : "");
    } else {
        ImGui::TextColored(n->state == DriverReport::NetError ? kBad : kWarn, "%s", n->detail.c_str());
    }
    ImGui::PopTextWrapPos();
}

void App::DrawSeatAddress(Seat& seat, int s, bool compact)
{
    ImGui::PushID("seataddr");
    const std::string defaultVnic = "vEthernet (" + seat.name + ")";
    bool staticPresent = false; // the chosen address is on the PC now
    for (auto& a : adapters_)
        for (auto& ip : a.ipv4) staticPresent |= ip == seat.staticIp;

    std::string label;
    switch (seat.netMode) {
    case NetMode::Shared: label = kSharedLabel; break;
    case NetMode::Static: label = seat.staticIp.empty() ? "Own address (choose one)" : "Own address " + seat.staticIp; break;
    case NetMode::Dhcp:   label = "Own adapter: " + (seat.dhcpAdapter.empty() ? defaultVnic : seat.dhcpAdapter); break;
    }
    if (compact) {
        // A globe: green while the seat's sockets are on its own address.
        ImVec4 c = kDim;
        if (service_.Connected() && service_.hasDriverReport && seat.netMode != NetMode::Shared)
            for (auto& e : service_.driverReport.seatNet)
                if (e.seat == s) c = e.state == DriverReport::NetActive ? kGood : e.state == DriverReport::NetError ? kBad : kWarn;
        RowIcon(RowIconKind::Network, ImGui::GetColorU32(c));
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##net", label.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::Selectable(kSharedLabel, seat.netMode == NetMode::Shared)) seat.netMode = NetMode::Shared;
        ImGui::SetItemTooltip("As without Splitseat. Games on the network see this seat as the same PC as the\n"
                              "others, and servers in two seats on the same port clash.");

        ImGui::SeparatorText("Own address on this PC");
        for (auto& a : adapters_) {
            if (!AddressCapable(a)) continue;
            const int main = MainIndex(a);
            for (size_t i = 0; i < a.ipv4.size(); ++i) {
                const std::string& ip = a.ipv4[i];
                if (IsApipa(ip)) continue;
                int owner = -1;
                for (int o = 0; o < seatCount_; ++o)
                    if (o != s && seats_[o].netMode == NetMode::Static && seats_[o].staticIp == ip) owner = o;
                std::string l = ip + "   " + a.name + ((int)i == main ? " (this PC's own)" : "");
                if (owner >= 0) l += "  - " + seats_[owner].name;
                ImGui::BeginDisabled(owner >= 0);
                if (ImGui::Selectable(l.c_str(), seat.netMode == NetMode::Static && seat.staticIp == ip)) {
                    seat.netMode = NetMode::Static;
                    seat.staticIp = ip;
                    seat.staticAdapter = a.name;
                }
                ImGui::EndDisabled();
                if ((int)i == main)
                    ImGui::SetItemTooltip("The address this PC uses itself: the Desktop and every seat on Shared use it too.\n"
                                          "Usually better: a new address for this seat.");
            }
        }
        if (seat.netMode == NetMode::Static && !seat.staticIp.empty() && !staticPresent)
            ImGui::Selectable((seat.staticIp + "   added to " + (seat.staticAdapter.empty() ? "?" : seat.staticAdapter) + " while on").c_str(), true);
        if (ImGui::Selectable("New address...")) {
            newAddrSeat_ = s;
            openNewAddr_ = true;
            newAddrAdapter_.clear();
            if (seat.netMode == NetMode::Static && !seat.staticAdapter.empty()) newAddrAdapter_ = seat.staticAdapter;
            for (auto& a : adapters_) // the adapter with the router first
                if (newAddrAdapter_.empty() && AddressCapable(a) && !a.gateway.empty()) newAddrAdapter_ = a.name;
            for (auto& a : adapters_)
                if (newAddrAdapter_.empty() && AddressCapable(a)) newAddrAdapter_ = a.name;
            SuggestAddress();
        }
        ImGui::SetItemTooltip("Splitseat adds an address of your choice to an adapter while it is on.");

        ImGui::SeparatorText("Own network adapter");
        if (ImGui::Selectable("Own virtual adapter (address from the router)", seat.netMode == NetMode::Dhcp)) seat.netMode = NetMode::Dhcp;
        ImGui::SetItemTooltip("The seat gets a virtual network adapter with its own MAC, so the router sees it as\n"
                              "a device of its own and gives it an address. Needs Hyper-V and wired Ethernet:\n"
                              "see Virtual switch on the Network page.");
        ImGui::EndCombo();
    }

    if (seat.netMode == NetMode::Dhcp) {
        bool haveSwitch = false;
        for (auto& a : adapters_) haveSwitch |= a.hyperVNic && !a.defaultSwitch;
        ImGui::SetNextItemWidth(-FLT_MIN);
        const std::string vnicLabel = seat.dhcpAdapter.empty() ? defaultVnic : seat.dhcpAdapter;
        if (ImGui::BeginCombo("##vnic", vnicLabel.c_str())) {
            if (ImGui::Selectable(defaultVnic.c_str(), seat.dhcpAdapter.empty())) seat.dhcpAdapter.clear();
            for (auto& a : adapters_) {
                if (!a.hyperVNic || a.defaultSwitch || a.name == defaultVnic) continue;
                const std::string l = a.name + (a.ipv4.empty() ? "" : "  (" + a.ipv4[0] + ")");
                if (ImGui::Selectable(l.c_str(), seat.dhcpAdapter == a.name)) seat.dhcpAdapter = a.name;
            }
            ImGui::EndCombo();
        }
        // While on, the service's status below says what is missing.
        if (!IsOn()) {
            if (!hyperV_.vmmsInstalled) ImGui::TextColored(kBad, "Needs Hyper-V: see Virtual switch on the Network page.");
            else if (!haveSwitch) ImGui::TextColored(kWarn, "No virtual switch yet: see the Network page.");
        }
    }
    if (!compact && seat.netMode != NetMode::Shared) {
        ImGui::Checkbox("Dual-stack servers too", &seat.dualStack);
        ImGui::SetItemTooltip("Servers that listen on IPv6 and IPv4 at once (Java, so Minecraft; .NET \"DualMode\";\n"
                              "Godot) also move onto this seat's address, so two seats can run them on the same port.\n"
                              "Off by default: a program that opens an IPv6-only socket cannot start with it on.\n"
                              "Their outgoing IPv4 connections use the seat's address either way.");
    }
    if (compact) DrawSeatAddressStatus(s); // the Network page shows it in a column of its own
    ImGui::PopID();
}

// ------------------------------------------------------------------ "New address" popup

void App::SuggestAddress()
{
    newAddrIp_[0] = 0;
    const NetAdapter* ad = nullptr;
    for (auto& a : adapters_)
        if (a.name == newAddrAdapter_) ad = &a;
    if (!ad || MainIndex(*ad) < 0) return;
    const int mi = MainIndex(*ad);
    uint32_t base = 0;
    multiseat::ParseIpv4(ad->ipv4[mi], base);
    const int prefix = ad->prefix[mi];
    if (prefix >= 30) return;
    const uint32_t mask = multiseat::PrefixToMask(prefix);
    // Near this PC's own address: in its /24 when the network is bigger (a /16 or /20 network
    // still reads best as "the PC's .144, the seats' .201").
    const uint32_t block = prefix < 24 ? multiseat::PrefixToMask(24) : mask;
    const uint32_t blockHosts = (1u << (32 - (prefix < 24 ? 24 : prefix))) - 1;
    auto taken = [&](uint32_t ip) {
        const std::string text = multiseat::FormatIpv4(ip);
        if (text == ad->gateway) return true;
        for (auto& a : adapters_)
            for (auto& x : a.ipv4) if (x == text) return true;
        for (int o = 0; o < seatCount_; ++o)
            if (seats_[o].netMode == NetMode::Static && seats_[o].staticIp == text) return true;
        return false;
    };
    // .200 + seat and up first (outside most home routers' DHCP ranges), then the rest.
    for (uint32_t h : { 200u + (uint32_t)newAddrSeat_, 200u, 100u, 2u })
        for (uint32_t host = h; host < blockHosts; ++host) {
            const uint32_t ip = (base & block) | htonl(host);
            if ((ip & ~mask) == ~mask || (ip & ~mask) == 0) continue; // broadcast / network
            if (!taken(ip)) { snprintf(newAddrIp_, sizeof(newAddrIp_), "%s", multiseat::FormatIpv4(ip).c_str()); return; }
        }
}

void App::DrawNewAddressPopup()
{
    if (openNewAddr_) { ImGui::OpenPopup("New address"); openNewAddr_ = false; }
    if (!ImGui::BeginPopupModal("New address", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (newAddrSeat_ < 0 || newAddrSeat_ >= seatCount_) { ImGui::CloseCurrentPopup(); ImGui::EndPopup(); return; }
    Seat& seat = seats_[newAddrSeat_];
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetFontSize() * 30);
    ImGui::Text("An address of its own for %s", seat.name.c_str());
    ImGui::TextColored(kDim, "Splitseat adds it to the adapter while it is on and removes it when it is off. "
                             "This PC's own traffic keeps its usual address.");
    ImGui::Spacing();

    const NetAdapter* ad = nullptr;
    for (auto& a : adapters_)
        if (a.name == newAddrAdapter_) ad = &a;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    if (ImGui::BeginCombo("Adapter", newAddrAdapter_.empty() ? "(none connected)" : newAddrAdapter_.c_str())) {
        for (auto& a : adapters_) {
            if (!AddressCapable(a)) continue;
            const std::string l = a.name + "  (" + a.ipv4[MainIndex(a)] + ")";
            if (ImGui::Selectable(l.c_str(), a.name == newAddrAdapter_)) { newAddrAdapter_ = a.name; SuggestAddress(); }
        }
        ImGui::EndCombo();
    }
    uint32_t base = 0, mask = 0, gw = 0;
    int prefix = 0;
    if (ad && MainIndex(*ad) >= 0) {
        const int mi = MainIndex(*ad);
        multiseat::ParseIpv4(ad->ipv4[mi], base);
        prefix = ad->prefix[mi];
        mask = multiseat::PrefixToMask(prefix);
        multiseat::ParseIpv4(ad->gateway, gw);
        ImGui::TextColored(kDim, "Network %s/%d   this PC %s%s%s", multiseat::FormatIpv4(base & mask).c_str(), prefix, ad->ipv4[mi].c_str(),
                           ad->gateway.empty() ? "" : "   router ", ad->gateway.c_str());
        if (ad->wifi)
            ImGui::TextColored(kDim, "Wi-Fi: the seat shares this PC's MAC address. Most routers accept that; wired Ethernet is the safe choice.");
    }

    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16);
    ImGui::InputText("Address", newAddrIp_, sizeof(newAddrIp_), ImGuiInputTextFlags_CharsDecimal);
    const std::string text = newAddrIp_;
    uint32_t ip = 0;
    std::string problem, note;
    if (!ad) problem = "Choose an adapter.";
    else if (!multiseat::ParseIpv4(text, ip)) problem = "Not an IPv4 address (like 192.168.1.201).";
    else if ((ip & mask) != (base & mask)) problem = "Not on " + ad->name + "'s network (" + multiseat::FormatIpv4(base & mask) + "/" + std::to_string(prefix) + ").";
    else if ((ip & ~mask) == 0) problem = "That is the network's own address.";
    else if ((ip & ~mask) == ~mask) problem = "That is the network's broadcast address.";
    else if (gw && ip == gw) problem = "That is the router's address.";
    else {
        for (int o = 0; o < seatCount_; ++o)
            if (o != newAddrSeat_ && seats_[o].netMode == NetMode::Static && seats_[o].staticIp == text) problem = seats_[o].name + " uses it.";
        for (auto& a : adapters_)
            for (auto& x : a.ipv4)
                if (x == text) note = "This PC already has it (" + a.name + "): the seat uses it as it is.";
    }
    if (!problem.empty()) ImGui::TextColored(kBad, "%s", problem.c_str());
    else if (!note.empty()) ImGui::TextColored(kWarn, "%s", note.c_str());

    // Is anything on the network using it? (ARP: a device with that address answers.)
    if (problem.empty() && note.empty()) {
        int state;
        std::string mac, asked;
        {
            std::lock_guard<std::mutex> lock(arp_->mu);
            state = arp_->state;
            mac = arp_->mac;
            asked = arp_->ip;
        }
        if (asked != text && state != 1) state = 0;
        ImGui::BeginDisabled(state == 1);
        if (ImGui::Button(state == 1 ? "Asking the network..." : "Is it free?")) {
            auto check = arp_;
            {
                std::lock_guard<std::mutex> lock(check->mu);
                check->ip = text;
                check->state = 1;
                check->mac.clear();
            }
            std::thread([check, ip] {
                ULONG macBuf[2] = {};
                ULONG len = 6;
                const DWORD rc = SendARP((IPAddr)ip, 0, macBuf, &len);
                std::lock_guard<std::mutex> lock(check->mu);
                if (rc == NO_ERROR && len) {
                    const BYTE* b = (const BYTE*)macBuf;
                    char m[24];
                    snprintf(m, sizeof(m), "%02X-%02X-%02X-%02X-%02X-%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
                    check->mac = m;
                    check->state = 3;
                } else {
                    check->state = rc == ERROR_BAD_NET_NAME || rc == ERROR_GEN_FAILURE ? 2 : 4;
                    if (check->state == 4) check->mac = std::to_string(rc);
                }
            }).detach();
        }
        ImGui::EndDisabled();
        if (state >= 2) ImGui::SameLine();
        if (state == 2) ImGui::TextColored(kGood, "No device answered: it looks free.");
        else if (state == 3) ImGui::TextColored(kBad, "A device uses it (MAC %s): choose another.", mac.c_str());
        else if (state == 4) ImGui::TextColored(kWarn, "Could not ask (error %s).", mac.c_str());
    }
    ImGui::TextColored(kDim, "Choose one your router does not hand out to other devices: outside its DHCP range. "
                             "On many home routers, .200 and up are free; the router's LAN settings show the range.");
    ImGui::PopTextWrapPos();

    ImGui::Spacing();
    ImGui::BeginDisabled(!problem.empty());
    if (ImGui::Button("Use this address")) {
        seat.netMode = NetMode::Static;
        seat.staticIp = text;
        seat.staticAdapter = newAddrAdapter_;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ------------------------------------------------------------------ the page

void App::DrawNetwork()
{
    if (!ImGui::Begin("Network")) { ImGui::End(); return; }
    // Addresses come and go (Splitseat adds seat addresses while on; DHCP): keep them current.
    if (ImGui::GetTime() >= nextNetRefresh_) {
        nextNetRefresh_ = ImGui::GetTime() + 3.0;
        ips_ = EnumerateIPv4Addresses();
        adapters_ = EnumerateAdapters();
    }
    if (ImGui::Button("Refresh")) {
        ips_ = EnumerateIPv4Addresses();
        adapters_ = EnumerateAdapters();
        hyperV_ = QueryHyperV();
        sockets_ = EnumerateListeningSockets();
    }
    ImGui::SameLine();
    if (ImGui::TextLink("Open Network Connections"))
        ShellExecuteW(nullptr, L"open", L"control.exe", L"ncpa.cpl", nullptr, SW_SHOWNORMAL);
    ImGui::SetItemTooltip("Control Panel > Network and Internet > Network Connections");

    std::vector<const NetAdapter*> vnics; // usable per-seat vEthernets (not the NAT Default Switch)
    const NetAdapter* defaultSwitch = nullptr;
    const NetAdapter* wired = nullptr;
    const NetAdapter* wifi = nullptr;
    for (auto& a : adapters_) {
        if (a.hyperVNic && !a.defaultSwitch) vnics.push_back(&a);
        if (a.defaultSwitch) defaultSwitch = &a;
        if (a.ethernet && (!wired || a.up)) wired = &a;
        if (a.wifi && (!wifi || a.up)) wifi = &a;
    }
    const bool hyperVRole = hyperV_.vmmsInstalled;
    const DriverReport* rep = service_.Connected() && service_.hasDriverReport ? &service_.driverReport : nullptr;

    // ------------------------------------------------------------ seat addresses
    if (ImGui::CollapsingHeader("Seat addresses", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kDim, "Give a seat an IP address of its own on your network: games and the router see it as a PC of its own, "
                                 "and servers in two seats can use the same port. Like ForceBindIP, but nothing is injected into games: "
                                 "Windows' network stack moves the seat's connections while Splitseat is on.");
        ImGui::PopTextWrapPos();
        if (rep && !rep->netError.empty()) ImGui::TextColored(kBad, "Network driver: %s", rep->netError.c_str());

        int sharedCount = 0;
        if (ImGui::BeginTable("seataddr", 3, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Seat", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 7);
            ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 22);
            ImGui::TableSetupColumn("Now");
            ImGui::TableHeadersRow();
            for (int s = 0; s < seatCount_; ++s) {
                Seat& seat = seats_[s];
                if (seat.netMode == NetMode::Shared) ++sharedCount;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                SeatChip(seat.color);
                ImGui::TextUnformatted(seat.name.c_str());
                ImGui::TableNextColumn();
                ImGui::PushID(s);
                DrawSeatAddress(seat, s, false);
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                if (seat.netMode == NetMode::Shared) ImGui::TextColored(kDim, "This PC's address.");
                else DrawSeatAddressStatus(s);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (sharedCount > 1)
            ImGui::TextColored(kWarn, "%d seats share this PC's address: their servers on the same port clash.", sharedCount);

        if (ImGui::TreeNode("What to expect")) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::BulletText("Applies to every program of the seat's Windows account (the Desktop: whoever is signed in at the PC).");
            ImGui::BulletText("localhost (127.0.0.1) in a seat reaches that seat's own servers. Other seats' servers: "
                              "use their address.");
            ImGui::BulletText("Some UDP games cannot send to localhost from a seat (Windows refuses before Splitseat sees it). "
                              "If joining your own server through localhost fails, use the seat's address.");
            ImGui::BulletText("A seat can join another seat's server on this PC. Over TCP, that server may see this PC's own "
                              "address for it instead of the seat's.");
            ImGui::BulletText("Addresses in other networks are left alone, so ZeroTier, Hamachi or Radmin VPN keep working.");
            ImGui::BulletText("IPv6 connections keep this PC's IPv6 address.");
            ImGui::BulletText("Listening sockets below show which address each seat's servers are on.");
            ImGui::PopTextWrapPos();
            ImGui::TreePop();
        }
    }

    // ------------------------------------------------------------ virtual switch
    bool anyDhcp = false;
    for (int s = 0; s < seatCount_; ++s) anyDhcp |= seats_[s].netMode == NetMode::Dhcp;
    if (ImGui::CollapsingHeader("Virtual switch (seats with their own adapter)", anyDhcp ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
        if (!vnics.empty())
            ImGui::TextColored(kGood, "Virtual switch in place: %zu vEthernet adapter(s) available for seats.", vnics.size());
        else if (hyperVRole)
            ImGui::TextColored(kWarn, "Hyper-V is enabled but no LAN-facing virtual switch exists yet.");
        else
            ImGui::TextColored(kWarn, "No virtual switch. Seats can have an address on this PC (no Hyper-V needed), but not an adapter of their own.");

        StatusLine(hyperVRole, "Hyper-V role", hyperV_.vmmsRunning ? "enabled (vmms running)" : "enabled (vmms stopped)", "not enabled");
        StatusLine(hyperV_.vmswitchInstalled, "Virtual switch driver", "installed", "not installed");
        StatusLine(hyperV_.hypervisorRunning, "Hypervisor", "running", "not running", kDim);
        if (hyperVRole) {
            if (ImGui::TextLink("Open Hyper-V Manager")) ShellExecuteW(nullptr, L"open", L"virtmgmt.msc", nullptr, nullptr, SW_SHOWNORMAL);
        } else {
            if (ImGui::TextLink("Turn Windows features on or off")) ShellExecuteW(nullptr, L"open", L"optionalfeatures.exe", nullptr, nullptr, SW_SHOWNORMAL);
            ImGui::SetItemTooltip("Tick Hyper-V there (needs admin and a reboot), or use the commands below.");
        }
        if (hyperV_.hypervisorRunning && !hyperVRole)
            ImGui::TextColored(kDim, "The hypervisor is used by %s, which does not provide a virtual switch.",
                               hyperV_.hcsInstalled ? "WSL2 / Docker (Virtual Machine Platform) or VBS" : "VBS / Memory Integrity");

        if (!vnics.empty() || defaultSwitch) {
            if (ImGui::BeginTable("vnics", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable)) {
                ImGui::TableSetupColumn("vEthernet");
                ImGui::TableSetupColumn("IPv4");
                ImGui::TableSetupColumn("Role");
                ImGui::TableHeadersRow();
                auto row = [&](const NetAdapter& a) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(a.name.c_str());
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(a.ipv4.empty() ? "-" : a.ipv4[0].c_str());
                    ImGui::TableNextColumn();
                    if (a.defaultSwitch) { ImGui::TextColored(kDim, "NAT only, not on your LAN"); return; }
                    // A host vNIC on an external switch keeps the physical NIC's MAC by default.
                    const NetAdapter* bound = nullptr;
                    for (auto& p : adapters_)
                        if (!p.hyperVNic && !p.mac.empty() && p.mac == a.mac) bound = &p;
                    if (bound) ImGui::TextColored(kGood, "External switch on %s", bound->name.c_str());
                    else ImGui::TextWrapped("Extra vNIC (own MAC%s)", a.dhcp ? ", DHCP" : "");
                };
                for (auto* a : vnics) row(*a);
                if (defaultSwitch) row(*defaultSwitch);
                ImGui::EndTable();
            }
        }

        if (ImGui::TreeNode("How to set up an adapter per seat")) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(
                "An adapter of its own gives a seat its own MAC, so the router hands it a separate lease. "
                "On Windows the supported way is a Hyper-V external virtual switch plus a host vNIC per seat, which needs the "
                "Hyper-V role (Windows Pro, Enterprise or Education).");
            if (wifi && wifi->up && !(wired && wired->up))
                ImGui::TextColored(kWarn,
                    "You are on Wi-Fi. A Wi-Fi client can only use its own MAC, so an external switch on Wi-Fi rewrites every "
                    "vNIC to the Wi-Fi MAC and most routers will not hand out separate leases. Use wired Ethernet, or give the "
                    "seats an address on this PC instead.");
            ImGui::PopTextWrapPos();

            const std::string nic = wired ? wired->name : "Ethernet";
            std::string cmds =
                "# Elevated PowerShell\n"
                "Enable-WindowsOptionalFeature -Online -FeatureName Microsoft-Hyper-V -All   # then reboot\n"
                "New-VMSwitch -Name \"MultiseatLAN\" -NetAdapterName \"" + nic + "\" -AllowManagementOS $true\n";
            for (int s = 1; s < seatCount_; ++s)
                cmds += "Add-VMNetworkAdapter -ManagementOS -SwitchName \"MultiseatLAN\" -Name \"" + seats_[s].name + "\"\n";
            ImGui::InputTextMultiline("##cmds", cmds.data(), cmds.size() + 1,
                                      ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * (float)(4 + seatCount_)), ImGuiInputTextFlags_ReadOnly);
            if (ImGui::SmallButton("Copy commands")) ImGui::SetClipboardText(cmds.c_str());
            ImGui::TreePop();
        }
    }

    // ------------------------------------------------------------ adapters
    if (ImGui::CollapsingHeader("Adapters")) {
        if (ImGui::BeginTable("adapters", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Type");
            ImGui::TableSetupColumn("IPv4");
            ImGui::TableSetupColumn("MAC");
            ImGui::TableHeadersRow();
            for (auto& a : adapters_) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextColored(a.up ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : kDim, "%s", a.name.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s%s", a.description.c_str(), a.up ? "Up" : "Down / disconnected", a.dhcp ? ", DHCP" : ", static");
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(a.hyperVNic ? "vEthernet" : a.wifi ? "Wi-Fi" : a.ethernet ? "Ethernet" : "Virtual");
                ImGui::TableNextColumn();
                std::string ips;
                for (size_t i = 0; i < a.ipv4.size(); ++i) {
                    if (!ips.empty()) ips += ", ";
                    ips += a.ipv4[i];
                    if (i < a.prefix.size()) ips += "/" + std::to_string(a.prefix[i]);
                }
                ImGui::TextUnformatted(ips.empty() ? "-" : ips.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(a.mac.c_str());
            }
            ImGui::EndTable();
        }
    }

    // ------------------------------------------------------------ sockets
    if (ImGui::CollapsingHeader("Listening sockets")) {
        auto seatOf = [&](DWORD session) -> std::string {
            if (session == WTSGetActiveConsoleSessionId()) return seats_[0].name;
            if (rep)
                for (auto& sv : rep->seats)
                    if (sv.session == (int32_t)session && sv.seat < multiseat::kMaxSeats) return seats_[sv.seat].name;
            return session == 0 ? "(services)" : "";
        };
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##sf", "filter by seat, process, IP or port", socketFilter_, sizeof(socketFilter_));
        if (ImGui::BeginTable("socks", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                              ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 16))) {
            ImGui::TableSetupColumn("Proto", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 2.5f);
            ImGui::TableSetupColumn("Local address");
            ImGui::TableSetupColumn("Seat", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5.5f);
            ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 3.5f);
            ImGui::TableSetupColumn("Process");
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (auto& e : sockets_) {
                char addr[48];
                snprintf(addr, sizeof(addr), "%s:%u", e.localIp.c_str(), e.port);
                const std::string seat = seatOf(e.session);
                if (socketFilter_[0] && !ContainsI(addr, socketFilter_) && !ContainsI(e.process, socketFilter_) && !ContainsI(seat, socketFilter_)) continue;
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::TextUnformatted(e.tcp ? "TCP" : "UDP");
                ImGui::TableNextColumn(); ImGui::TextUnformatted(addr);
                ImGui::TableNextColumn();
                if (seat.empty()) ImGui::TextColored(kDim, "session %lu", e.session);
                else ImGui::TextUnformatted(seat.c_str());
                ImGui::TableNextColumn(); ImGui::Text("%lu", e.pid);
                ImGui::TableNextColumn(); ImGui::TextUnformatted(e.process.c_str());
            }
            ImGui::EndTable();
        }
    }
    DrawNewAddressPopup();
    ImGui::End();
}
