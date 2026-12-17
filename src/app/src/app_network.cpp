// Network page: each seat's own address (the seat network driver, service/src/seat_network.h),
// the virtual switch for seats with their own adapter, the PC's adapters and listening sockets.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include "app.h"
#include "ui_common.h"

#include <imgui_internal.h> // MarkIniSettingsDirty
#include <multiseat/net_redirect.h>

#include <shellapi.h>
#include <algorithm>
#include <cstdio>
#include <set>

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

const char* kOwnNetworkTip =
    "The seat gets a network of its own, like a separate PC: its own adapter on the LAN with its own\n"
    "address from the router, its own localhost (127.0.0.1) and its own ports, so two seats can both\n"
    "host on the same port and a game can join its own server through localhost.\n"
    "Needs wired Ethernet (or bridging over Wi-Fi, experimental) and the Windows feature \"Containers\".\n"
    "The first time a game hosts, Windows\n"
    "asks to allow it through the firewall: approve it (Public networks) with an administrator's login.";

const ImVec4 kPanel = { 0.13f, 0.14f, 0.17f, 1 };
ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }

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

// The "own address on this PC" choices: the PC's addresses (one a seat may take) and New address.
void App::DrawAddressMenuItems(Seat& seat, int s)
{
    bool staticPresent = false; // the chosen address is on the PC now
    for (auto& a : adapters_)
        for (auto& ip : a.ipv4) staticPresent |= ip == seat.staticIp;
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
    if (ImGui::Selectable("New address...")) OpenNewAddress(s);
    ImGui::SetItemTooltip("Splitseat adds an address of your choice to an adapter while it is on.");
}

void App::OpenNewAddress(int s)
{
    const Seat& seat = seats_[s];
    newAddrSeat_ = s;
    openNewAddr_ = true;
    newAddrAdapter_.clear();
    if (seat.netMode == NetMode::Static && !seat.staticAdapter.empty()) newAddrAdapter_ = seat.staticAdapter;
    if (newAddrAdapter_.empty())
        if (const NetAdapter* m = MainAdapter()) newAddrAdapter_ = m->name; // this PC's main adapter first
    for (auto& a : adapters_)
        if (newAddrAdapter_.empty() && AddressCapable(a)) newAddrAdapter_ = a.name;
    SuggestAddress();
}

// A seat with an adapter of its own: which vEthernet, and what is missing for it.
void App::DrawAdapterPicker(Seat& seat)
{
    const std::string defaultVnic = "vEthernet (" + seat.name + ")";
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
    // While on, the service's status says what is missing.
    if (!IsOn()) {
        if (!hyperV_.vmmsInstalled) ImGui::TextColored(kBad, "Needs Hyper-V: see Virtual switch on the Network page.");
        else if (!haveSwitch) ImGui::TextColored(kWarn, "No virtual switch yet: see the Network page.");
    }
}

// The Room page's network row: one combo with every choice.
void App::DrawSeatAddress(Seat& seat, int s)
{
    ImGui::PushID("seataddr");
    const std::string defaultVnic = "vEthernet (" + seat.name + ")";
    std::string label;
    switch (seat.netMode) {
    case NetMode::Shared: label = kSharedLabel; break;
    case NetMode::Static: label = seat.staticIp.empty() ? "Own address (choose one)" : "Own address " + seat.staticIp; break;
    case NetMode::Dhcp:   label = "Own adapter: " + (seat.dhcpAdapter.empty() ? defaultVnic : seat.dhcpAdapter); break;
    case NetMode::Own:    label = "Own network"; break;
    }
    // A globe: green while the seat's sockets are on its own address.
    RowIcon(RowIconKind::Network, ImGui::GetColorU32(NetColor(s)));
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##net", label.c_str(), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::Selectable(kSharedLabel, seat.netMode == NetMode::Shared)) seat.netMode = NetMode::Shared;
        ImGui::SetItemTooltip("As without Splitseat. Games on the network see this seat as the same PC as the\n"
                              "others, and servers in two seats on the same port clash.");
        ImGui::SeparatorText("Own address on this PC");
        DrawAddressMenuItems(seat, s);
        ImGui::SeparatorText("Own network adapter");
        if (ImGui::Selectable("Own virtual adapter (address from the router)", seat.netMode == NetMode::Dhcp)) seat.netMode = NetMode::Dhcp;
        ImGui::SetItemTooltip("The seat gets a virtual network adapter with its own MAC, so the router sees it as\n"
                              "a device of its own and gives it an address. Needs Hyper-V and wired Ethernet\n"
                              "(or bridging over Wi-Fi, experimental):\n"
                              "see Virtual switch on the Network page.");
        if (ownNetwork_ && s > 0) {
            ImGui::SeparatorText("Own network");
            ImGui::BeginDisabled(!OwnNetworkUsable());
            if (ImGui::Selectable("Own network (own address, own localhost)", seat.netMode == NetMode::Own)) seat.netMode = NetMode::Own;
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("%s", kOwnNetworkTip);
        }
        ImGui::EndCombo();
    }
    if (seat.netMode == NetMode::Dhcp) DrawAdapterPicker(seat);
    DrawSeatAddressStatus(s);
    ImGui::PopID();
}

// Green while the seat's sockets are on its own address, amber while waiting, red on an error.
ImVec4 App::NetColor(int s) const
{
    if (seats_[s].netMode == NetMode::Shared || !service_.Connected() || !service_.hasDriverReport) return kDim;
    for (auto& e : service_.driverReport.seatNet)
        if (e.seat == s) return e.state == DriverReport::NetActive ? kGood : e.state == DriverReport::NetError ? kBad : kWarn;
    return kDim;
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

// The adapter this PC reaches the network through: connected, with an address and a router.
// The one chosen on the This PC box (Network page), else: a real Ethernet or Wi-Fi adapter with a
// router before virtual ones (ZeroTier, VPNs, Hyper-V), then anything with a router, then anything.
const NetAdapter* App::MainAdapter() const
{
    if (!mainAdapterPref_.empty())
        for (auto& a : adapters_)
            if (a.name == mainAdapterPref_ && AddressCapable(a)) return &a;
    for (auto& a : adapters_)
        if (AddressCapable(a) && !a.gateway.empty() && (a.ethernet || a.wifi)) return &a;
    for (auto& a : adapters_)
        if (AddressCapable(a) && !a.gateway.empty()) return &a;
    for (auto& a : adapters_)
        if (AddressCapable(a)) return &a;
    return nullptr;
}

// What address a seat is seen with, as shown big on its column and in the picture.
std::string App::SeatAddressText(int s) const
{
    const Seat& seat = seats_[s];
    const NetAdapter* main = MainAdapter();
    switch (seat.netMode) {
    case NetMode::Shared: return main ? main->ipv4[MainIndex(*main)] : "this PC's";
    case NetMode::Static: return seat.staticIp.empty() ? "no address yet" : seat.staticIp;
    case NetMode::Dhcp: {
        const std::string vnic = seat.dhcpAdapter.empty() ? "vEthernet (" + seat.name + ")" : seat.dhcpAdapter;
        for (auto& a : adapters_)
            if (a.name == vnic && MainIndex(a) >= 0) return a.ipv4[MainIndex(a)];
        return "from the router";
    }
    case NetMode::Own: {
        if (!ownNetwork_) return "own network (switched off)";
        if (service_.Connected() && service_.hasDriverReport)
            for (auto& e : service_.driverReport.seatNet) {
                if (e.seat != s) continue;
                if (!e.address.empty()) return e.address.substr(0, e.address.find('/'));
                // Not on its own network (an error, or Splitseat is off): it uses this PC's address.
                if (e.state == DriverReport::NetError || !IsOn())
                    return (main ? main->ipv4[MainIndex(*main)] : std::string("this PC's")) + " (shared for now)";
            }
        if (!IsOn()) return (main ? main->ipv4[MainIndex(*main)] : std::string("this PC's")) + " (shared while off)";
        return ownNetworkNat_ ? "from Splitseat's NAT" : "from the router";
    }
    }
    return "";
}

// Router - this PC - a seat each: how the seats look to the network. Returns its height.
float App::DrawNetworkPicture(float W)
{
    const float fs = ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 o = ImGui::GetCursorScreenPos();
    const NetAdapter* main = MainAdapter();
    const float boxH = fs * 2.7f, busGap = fs * 1.5f, pillH = fs * 2.7f;
    const float H = boxH + busGap + pillH;
    auto box = [&](ImVec2 a, float w, float h, const ImVec4& border, const char* top, const std::string& bottom, const ImVec4& bottomCol) {
        dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), Col(kPanel), fs * 0.4f);
        dl->AddRect(a, ImVec2(a.x + w, a.y + h), Col(border), fs * 0.4f, 0, 1.5f);
        dl->PushClipRect(a, ImVec2(a.x + w, a.y + h), true);
        dl->AddText(ImVec2(a.x + fs * 0.6f, a.y + fs * 0.35f), IM_COL32_WHITE, top);
        dl->AddText(ImVec2(a.x + fs * 0.6f, a.y + fs * 1.35f), Col(bottomCol), bottom.c_str());
        dl->PopClipRect();
    };

    // The seats along the bottom, in the same slots as their columns below when they fit in a row.
    const float gap = fs * 0.7f;
    const int n = seatCount_;
    const float slot = (W + gap) / n;
    const float pillW = std::min(slot - gap, fs * 13);
    const float busY = o.y + boxH + busGap * 0.5f;
    std::vector<float> centers;
    for (int s = 0; s < n; ++s) centers.push_back(o.x + slot * s + (slot - gap) * 0.5f);

    // This PC above the middle of the seats, the router to its left.
    const float pcW = std::min(fs * 16, W * 0.4f), routerW = std::min(fs * 10, W * 0.25f);
    const float mid = (centers.front() + centers.back()) * 0.5f;
    const float pcX = std::clamp(mid - pcW * 0.5f, o.x + routerW + fs * 2, o.x + W - pcW);
    const float routerX = pcX - fs * 2 - routerW;
    const ImU32 wire = Col(kDim, 0.8f);
    dl->AddLine(ImVec2(routerX + routerW, o.y + boxH * 0.5f), ImVec2(pcX, o.y + boxH * 0.5f), wire, 2.0f);
    box(ImVec2(routerX, o.y), routerW, boxH, kDim, "Router", main && !main->gateway.empty() ? main->gateway : "none found", kDim);
    box(ImVec2(pcX, o.y), pcW, boxH, ImVec4(0.85f, 0.86f, 0.88f, 1), main ? ("This PC: " + main->name).c_str() : "This PC",
        main ? main->ipv4[MainIndex(*main)] : "not connected", main ? kGood : kBad);
    {
        // Click: which adapter is "this PC's" (where Shared seats are, and new addresses go first).
        const ImVec2 back = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(pcX, o.y));
        if (ImGui::InvisibleButton("##mainadapter", ImVec2(pcW, boxH))) ImGui::OpenPopup("mainadapter");
        if (ImGui::IsItemHovered()) dl->AddRect(ImVec2(pcX, o.y), ImVec2(pcX + pcW, o.y + boxH), IM_COL32_WHITE, fs * 0.4f, 0, 2.5f);
        ImGui::SetItemTooltip("This PC's network: click to choose the adapter (Ethernet, Wi-Fi, ZeroTier...)");
        if (ImGui::BeginPopup("mainadapter")) {
            ImGui::TextColored(kDim, "This PC's network");
            if (ImGui::Selectable("Automatic (Ethernet or Wi-Fi with a router)", mainAdapterPref_.empty())) {
                mainAdapterPref_.clear();
                ImGui::MarkIniSettingsDirty();
            }
            for (auto& a : adapters_) {
                if (!AddressCapable(a)) continue;
                const std::string l = a.name + "   " + a.ipv4[MainIndex(a)] + (a.gateway.empty() ? "   (no router)" : "");
                if (ImGui::Selectable(l.c_str(), mainAdapterPref_ == a.name)) {
                    mainAdapterPref_ = a.name;
                    ImGui::MarkIniSettingsDirty();
                }
                ImGui::SetItemTooltip("%s", a.description.c_str());
            }
            ImGui::EndPopup();
        }
        ImGui::SetCursorScreenPos(back);
    }

    // The bus from this PC to every seat.
    const float pcC = pcX + pcW * 0.5f;
    dl->AddLine(ImVec2(pcC, o.y + boxH), ImVec2(pcC, busY), wire, 2.0f);
    dl->AddLine(ImVec2(std::min(centers.front(), pcC), busY), ImVec2(std::max(centers.back(), pcC), busY), wire, 2.0f);
    for (int s = 0; s < n; ++s) {
        const Seat& seat = seats_[s];
        const float cx = centers[s];
        const bool own = seat.netMode != NetMode::Shared;
        dl->AddLine(ImVec2(cx, busY), ImVec2(cx, o.y + H - pillH), own ? Col(seat.color) : wire, own ? 2.5f : 1.5f);
        const ImVec2 a(cx - pillW * 0.5f, o.y + H - pillH);
        const ImVec4 c = NetColor(s);
        std::string bottom = SeatAddressText(s);
        if (!own) bottom += "  (shared)";
        box(a, pillW, pillH, seat.color, seat.name.c_str(), bottom, own ? (c.x == kDim.x && c.y == kDim.y ? ImVec4(1, 1, 1, 0.85f) : c) : kDim);
    }
    ImGui::Dummy(ImVec2(W, H));
    ImGui::SetItemTooltip("How the network sees the seats. Seats on Shared use this PC's address; a seat with an address of\n"
                          "its own looks like a PC of its own to games and the router. Green: in use now.");
    return H;
}

// A seat's column: how it is seen on the network, the three ways to choose, and its servers.
void App::DrawNetSeatColumn(int s, float width)
{
    const float fs = ImGui::GetFontSize();
    Seat& seat = seats_[s];
    ImGui::PushID(s);
    ImGui::PushStyleColor(ImGuiCol_Border, seat.color);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, fs * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.5f);
    ImGui::BeginChild("netseat", ImVec2(width, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::PushTextWrapPos(0.0f);
    const float inner = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // ---- name, then the address it is seen with (big)
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = fs * 1.7f;
        dl->AddRectFilled(ImVec2(p.x, p.y + h * 0.5f - fs * 0.35f), ImVec2(p.x + fs * 0.7f, p.y + h * 0.5f + fs * 0.35f), Col(seat.color), fs * 0.15f);
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f);
        dl->AddText(ImVec2(p.x + fs * 1.1f, p.y + (h - ImGui::GetFontSize()) * 0.5f), IM_COL32_WHITE, seat.name.c_str());
        ImGui::PopFont();
        const char* kind = seat.netMode == NetMode::Shared ? "shared" : seat.netMode == NetMode::Static ? "own address"
                         : seat.netMode == NetMode::Own ? "own network" : "own adapter";
        dl->AddText(ImVec2(p.x + inner - ImGui::CalcTextSize(kind).x, p.y + (h - fs) * 0.5f), Col(NetColor(s)), kind);
        ImGui::Dummy(ImVec2(inner, h));
    }
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.45f);
    const std::string addr = SeatAddressText(s);
    ImGui::TextColored(seat.netMode == NetMode::Shared ? kDim : ImVec4(1, 1, 1, 1), "%s", addr.c_str());
    ImGui::PopFont();
    if (seat.netMode == NetMode::Shared) ImGui::SetItemTooltip("This PC's own address: every seat on Shared uses it too.");
    ImGui::Spacing();

    // ---- three ways: shared, an address on this PC, an adapter of its own
    {
        static const char* const names[] = { "Shared", "Own address", "Own adapter" };
        static const NetMode modes[] = { NetMode::Shared, NetMode::Static, NetMode::Dhcp };
        static const char* const tips[] = {
            "As without Splitseat: the seat uses this PC's address. Games on the network see it as the\n"
            "same PC as the others, and servers in two seats on the same port clash.",
            "Splitseat gives the seat an address of its own on this PC's adapter while it is on: games and\n"
            "the router see it as a PC of its own. No extra hardware or Hyper-V needed.",
            "The seat gets a virtual network adapter with its own MAC, so the router gives it an address\n"
            "of its own. Needs Hyper-V and wired Ethernet, or bridging over Wi-Fi (experimental)\n"
            "(Virtual switch, on the right).",
        };
        // Own network: a fourth choice, only while it is switched on (Network details) and not for
        // the Desktop, which stays in this PC's own network stack.
        const bool four = ownNetwork_ && s > 0;
        const int count = four ? 4 : 3;
        const float bw = (inner - 2.0f * (count - 1)) / count;
        for (int i = 0; i < count; ++i) {
            if (i) ImGui::SameLine(0, 2.0f);
            if (i == 3) {
                const bool on = seat.netMode == NetMode::Own;
                const ImVec4 c = seat.color;
                ImGui::BeginDisabled(!OwnNetworkUsable() && !on);
                ImGui::PushStyleColor(ImGuiCol_Button, on ? ImVec4(c.x * 0.45f, c.y * 0.45f, c.z * 0.45f, 1) : ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on ? ImVec4(c.x * 0.55f, c.y * 0.55f, c.z * 0.55f, 1) : ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered));
                ImGui::PushStyleColor(ImGuiCol_Text, on ? ImVec4(1, 1, 1, 1) : ImVec4(0.75f, 0.76f, 0.78f, 1));
                if (ImGui::Button("Own network", ImVec2(bw, fs * 1.9f)) && !on) seat.netMode = NetMode::Own;
                ImGui::PopStyleColor(3);
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("%s", OwnNetworkUsable() ? kOwnNetworkTip : ownNetSupport_.reason.c_str());
                break;
            }
            const bool on = seat.netMode == modes[i];
            const ImVec4 c = seat.color;
            ImGui::PushStyleColor(ImGuiCol_Button, on ? ImVec4(c.x * 0.45f, c.y * 0.45f, c.z * 0.45f, 1) : ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, on ? ImVec4(c.x * 0.55f, c.y * 0.55f, c.z * 0.55f, 1) : ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered));
            ImGui::PushStyleColor(ImGuiCol_Text, on ? ImVec4(1, 1, 1, 1) : ImVec4(0.75f, 0.76f, 0.78f, 1));
            if (ImGui::Button(names[i], ImVec2(bw, fs * 1.9f)) && !on) {
                seat.netMode = modes[i];
                if (modes[i] == NetMode::Static && seat.staticIp.empty()) OpenNewAddress(s); // nothing chosen yet: suggest one
            }
            ImGui::PopStyleColor(3);
            ImGui::SetItemTooltip("%s", tips[i]);
        }
    }
    ImGui::Spacing();

    // ---- what the chosen way needs
    ImGui::PushID("seataddr");
    if (seat.netMode == NetMode::Shared) {
        ImGui::TextColored(kDim, "Uses this PC's address. Servers in two seats on the same port clash.");
    } else if (seat.netMode == NetMode::Static) {
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##addr", seat.staticIp.empty() ? "Choose an address" : (seat.staticIp + "  on " + seat.staticAdapter).c_str(),
                              ImGuiComboFlags_HeightLarge)) {
            DrawAddressMenuItems(seat, s);
            ImGui::EndCombo();
        }
    } else if (seat.netMode == NetMode::Own) {
        if (!ownNetwork_) ImGui::TextColored(kWarn, "Own network is switched off (Network details): the seat uses this PC's address (Shared).");
        else DrawSeatAddressStatus(s);
    } else {
        DrawAdapterPicker(seat);
    }
    if (seat.netMode == NetMode::Static || seat.netMode == NetMode::Dhcp) {
        DrawSeatAddressStatus(s);
        ImGui::Checkbox("Dual-stack servers too", &seat.dualStack);
        ImGui::SetItemTooltip("Servers that listen on IPv6 and IPv4 at once (Java, so Minecraft; .NET \"DualMode\";\n"
                              "Godot) also move onto this seat's address, so two seats can run them on the same port.\n"
                              "Off by default: a program that opens an IPv6-only socket cannot start with it on.\n"
                              "Their outgoing IPv4 connections use the seat's address either way.");
    }
    ImGui::PopID();

    // ---- its servers: what it listens on (from this PC's socket table)
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    DWORD session = 0;
    if (s == 0) session = WTSGetActiveConsoleSessionId();
    else if (service_.Connected() && service_.hasDriverReport)
        for (auto& sv : service_.driverReport.seats)
            if (sv.seat == s && sv.session > 0) session = (DWORD)sv.session;
    RowIcon(RowIconKind::Network, ImGui::GetColorU32(kDim));
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kDim, "Servers");
    if (!session) {
        ImGui::TextColored(kDim, "Not signed in.");
    } else {
        std::set<std::string> seen;
        int shown = 0, more = 0;
        for (auto& e : sockets_) {
            if (e.session != session || e.localIp.rfind("127.", 0) == 0) continue;
            char line[160];
            snprintf(line, sizeof(line), "%s %u  %s", e.tcp ? "TCP" : "UDP", e.port, e.process.c_str());
            if (!seen.insert(line).second) continue;
            if (shown >= 6) { ++more; continue; }
            ++shown;
            ImGui::TextUnformatted(line);
            if (e.localIp != "0.0.0.0") {
                ImGui::SameLine();
                ImGui::TextColored(kDim, "on %s", e.localIp.c_str());
            }
        }
        if (!shown) ImGui::TextColored(kDim, "Nothing listening.");
        if (more) ImGui::TextColored(kDim, "and %d more (Listening sockets, on the right)", more);
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::PopID();
}

void App::DrawNetwork()
{
    // Addresses come and go (Splitseat adds seat addresses while on; DHCP): keep them current.
    if (ImGui::GetTime() >= nextNetRefresh_) {
        nextNetRefresh_ = ImGui::GetTime() + 3.0;
        ips_ = EnumerateIPv4Addresses();
        adapters_ = EnumerateAdapters();
        sockets_ = EnumerateListeningSockets();
    }
    DrawNetworkDetails();
    if (!ImGui::Begin("Network")) { ImGui::End(); DrawNewAddressPopup(); return; }
    const float fs = ImGui::GetFontSize();
    const float W = ImGui::GetContentRegionAvail().x;
    const DriverReport* rep = service_.Connected() && service_.hasDriverReport ? &service_.driverReport : nullptr;

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "Give a seat an address of its own: games and the router see it as a PC of its own, and servers in two "
                             "seats can use the same port. Nothing is injected into games: Windows' network stack moves the seat's "
                             "connections while Splitseat is on.");
    ImGui::PopTextWrapPos();
    if (rep && !rep->netError.empty()) ImGui::TextColored(kBad, "Network driver: %s", rep->netError.c_str());
    int sharedCount = 0;
    for (int s = 0; s < seatCount_; ++s) sharedCount += seats_[s].netMode == NetMode::Shared;
    if (sharedCount > 1)
        ImGui::TextColored(kDim, "%d seats share this PC's address: fine for playing; two servers on the same port need their own addresses.", sharedCount);
    ImGui::Dummy(ImVec2(0, fs * 0.3f));

    // ---- the picture, then a column per seat (wrapping into rows like the Room page)
    const float gap = fs * 0.7f;
    const int perRow = std::clamp((int)((W + gap) / (fs * 15 + gap)), 1, std::max(1, seatCount_));
    DrawNetworkPicture(W);
    ImGui::Dummy(ImVec2(0, fs * 0.4f));
    const float colW = (W - gap * (perRow - 1)) / perRow;
    for (int s = 0; s < seatCount_; ++s) {
        if (s % perRow) ImGui::SameLine(0, gap);
        DrawNetSeatColumn(s, colW);
    }
    DrawNewAddressPopup();
    ImGui::End();
}

// wifi_bridge: one setting for both ways of giving a seat its own MAC on the LAN (Own network's
// bridge and the Own adapter vEthernets), shown in both sections.
void App::DrawWifiBridgeOption()
{
    ImGui::Checkbox("Bridge seats over Wi-Fi too (experimental)", &wifiBridge_);
    ImGui::SetItemTooltip("A Wi-Fi client may only use its own MAC, so Hyper-V rewrites the seats' MACs to the Wi-Fi\n"
                          "adapter's. Whether the router still gives each seat its own address depends on the router\n"
                          "(UniFi and many others do; some give every seat the same one, or none).\n"
                          "Wired Ethernet is the safe choice. Turning this on moves the Wi-Fi connection onto a\n"
                          "virtual switch while seats use it (a short drop of this PC's network).");
}

// Own network can be chosen: switched on and supported by this PC.
bool App::OwnNetworkUsable()
{
    if (!ownNetChecked_) { ownNetSupport_ = multiseat::CheckOwnNetworkSupport(); ownNetChecked_ = true; }
    return ownNetwork_ && ownNetSupport_.available;
}

// Network details: the Own network switch, whether this PC supports it, and the adapter seats are
// bridged onto. Off by default; off changes nothing about the other modes.
void App::DrawOwnNetworkSettings()
{
    if (!ownNetChecked_) { ownNetSupport_ = multiseat::CheckOwnNetworkSupport(); ownNetChecked_ = true; }
    bool anyOwn = false;
    for (int s = 1; s < seatCount_; ++s) anyOwn |= seats_[s].netMode == NetMode::Own;
    if (!ImGui::CollapsingHeader("Own network (preview)", ownNetwork_ || anyOwn ? ImGuiTreeNodeFlags_DefaultOpen : 0)) return;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "A seat with its own network is like a separate PC: its own adapter and address from the router, "
                             "its own localhost and its own ports. Seats on Shared, Own address or Own adapter are not affected.");
    StatusLine(ownNetSupport_.available, "This PC", "supports it", "not supported");
    if (!ownNetSupport_.available) {
        ImGui::TextColored(kWarn, "%s", ownNetSupport_.reason.c_str());
        if (ImGui::TextLink("Turn Windows features on or off")) ShellExecuteW(nullptr, L"open", L"optionalfeatures.exe", nullptr, nullptr, SW_SHOWNORMAL);
        ImGui::SetItemTooltip("Tick \"Containers\" there (needs admin and a restart).");
        ImGui::SameLine();
        if (ImGui::TextLink("Check again")) ownNetChecked_ = false;
    }
    // Turning it on needs support; turning it off is always possible.
    ImGui::BeginDisabled(!ownNetSupport_.available && !ownNetwork_);
    ImGui::Checkbox("Offer Own network for seats", &ownNetwork_);
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Off: no seat uses it (a seat set to Own network acts as Shared) and Splitseat makes no network\n"
                          "compartments at all.");
    if (ownNetwork_) {
        // How seats reach the network: bridged onto the LAN (each a device of its own there), or
        // NAT behind this PC (any connection, Wi-Fi too; not reachable from other PCs).
        int type = ownNetworkNat_ ? 1 : 0;
        ImGui::RadioButton("Bridged onto the LAN", &type, 0);
        ImGui::SetItemTooltip("Each seat is a device of its own on your network: its own address from the router, reachable\n"
                              "from other PCs (LAN games). Needs wired Ethernet (Wi-Fi: experimental, depends on the router).");
        ImGui::SameLine();
        ImGui::RadioButton("NAT behind this PC", &type, 1);
        ImGui::SetItemTooltip("Each seat gets a private address behind this PC (172.31.250.x), like a VM on Hyper-V's\n"
                              "Default Switch. Works on any connection, Wi-Fi included. Each seat still has its own\n"
                              "localhost and its own ports, and the internet; but other PCs cannot reach a seat's server.");
        ownNetworkNat_ = type == 1;
    }
    if (ownNetwork_ && ownNetworkNat_) {
        ImGui::TextColored(kDim, "Seats are behind this PC on 172.31.250.x: own localhost, own ports and internet; other PCs on "
                                 "the LAN cannot see their servers.");
    } else if (ownNetwork_) {
        // The adapter seats are bridged onto: wired, or Wi-Fi when wifi_bridge allows it (Hyper-V
        // rewrites the seats' MACs there; the router may or may not give them their own leases).
        ImGui::SetNextItemWidth(-FLT_MIN);
        const std::string cur = ownNetworkAdapter_.empty() ? wifiBridge_ ? "Choose the adapter seats join the LAN through" : "Choose the wired adapter seats join the LAN through" : "Through: " + ownNetworkAdapter_;
        if (ImGui::BeginCombo("##ownnetadapter", cur.c_str())) {
            for (auto& a : adapters_) {
                if (a.defaultSwitch || !(a.ethernet || a.wifi || a.hyperVNic)) continue;
                const bool usable = !a.wifi || wifiBridge_;
                const std::string l = a.name + (a.wifi ? (wifiBridge_ ? "   (Wi-Fi: experimental)" : "   (Wi-Fi: turn on bridging over Wi-Fi)") : "") +
                                      (a.up ? "" : "   (disconnected)");
                ImGui::BeginDisabled(!usable);
                if (ImGui::Selectable(l.c_str(), ownNetworkAdapter_ == a.name)) ownNetworkAdapter_ = a.name;
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("%s", a.description.c_str());
            }
            ImGui::EndCombo();
        }
        DrawWifiBridgeOption();
        bool onWifi = false;
        for (auto& a : adapters_) onWifi |= a.wifi && a.name == ownNetworkAdapter_;
        if (onWifi)
            ImGui::TextColored(kWarn, "Seats join the LAN over Wi-Fi (experimental): if a seat gets no address, or the same one as "
                                      "another seat, the router does not support it. Wired Ethernet is the safe choice.");
        else
            ImGui::TextColored(kDim, "Wired Ethernet is the safe choice: over Wi-Fi it depends on the router.");
    }
    if (ownNetwork_) {
        ImGui::Checkbox("Repair seats' localhost at once (Windows notification)", &ownNetworkNotify_);
        ImGui::SetItemTooltip("When a Store / packaged app (Windows Terminal, Notepad...) closes in a seat, Windows wrongly deletes\n"
                              "the seat's network compartment, taking its localhost (127.0.0.1) with it. Splitseat restores it.\n"
                              "On: Windows tells Splitseat at once (restored within milliseconds; a 10 s check as a backstop).\n"
                              "Off: Splitseat checks every second (localhost can be gone for up to a second).");
    }
    if (anyOwn && !OwnNetworkUsable())
        ImGui::TextColored(kWarn, "Seats set to Own network use this PC's address (Shared) while it is off or unsupported.");
    ImGui::PopTextWrapPos();
}

// The right panel: what to expect, the virtual switch, the adapters and every listening socket.
void App::DrawNetworkDetails()
{
    if (!ImGui::Begin("Network details")) { ImGui::End(); return; }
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

    // ------------------------------------------------------------ what to expect
    if (ImGui::CollapsingHeader("What to expect", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::PushTextWrapPos(0.0f);
        auto bullet = [](const char* t) { ImGui::Bullet(); ImGui::TextWrapped("%s", t); };
        bullet("Applies to every program of the seat's Windows account (the Desktop: whoever is signed in at the PC).");
        bullet("localhost (127.0.0.1) in a seat reaches that seat's own servers. Other seats' servers: use their address.");
        bullet("Some UDP games cannot send to localhost from a seat (Windows refuses before Splitseat sees it). "
                          "If joining your own server through localhost fails, use the seat's address.");
        bullet("A seat can join another seat's server on this PC. Over TCP, that server may see this PC's own "
                          "address for it instead of the seat's.");
        bullet("Addresses in other networks are left alone, so ZeroTier, Hamachi or Radmin VPN keep working.");
        bullet("IPv6 connections keep this PC's IPv6 address.");
        ImGui::PopTextWrapPos();
    }

    DrawOwnNetworkSettings();

    // ------------------------------------------------------------ virtual switch
    bool anyDhcp = false;
    for (int s = 0; s < seatCount_; ++s) anyDhcp |= seats_[s].netMode == NetMode::Dhcp;
    if (ImGui::CollapsingHeader("Virtual switch (seats with their own adapter)", anyDhcp ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
        ImGui::PushTextWrapPos(0.0f);
        if (!vnics.empty())
            ImGui::TextColored(kGood, "Virtual switch in place: %zu vEthernet adapter(s) available for seats.", vnics.size());
        else if (hyperVRole)
            ImGui::TextColored(kWarn, "Hyper-V is enabled but no LAN-facing virtual switch exists yet.");
        else
            ImGui::TextColored(kWarn, "No virtual switch. Seats can have an address on this PC (no Hyper-V needed), but not an adapter of their own.");
        ImGui::PopTextWrapPos();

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
            const bool wifiOnly = wifi && wifi->up && !(wired && wired->up);
            if (wifiOnly && !wifiBridge_)
                ImGui::TextColored(kWarn,
                    "You are on Wi-Fi. A Wi-Fi client can only use its own MAC, so an external switch on Wi-Fi rewrites every "
                    "vNIC to the Wi-Fi MAC; whether the router still hands out separate leases depends on the router. Use wired "
                    "Ethernet, turn on bridging over Wi-Fi below to try it, or give the seats an address on this PC instead.");
            else if (wifiOnly)
                ImGui::TextColored(kWarn, "Bridging over Wi-Fi (experimental): the commands below use the Wi-Fi adapter. If seats get "
                                          "no address, or all the same one, the router does not support it.");
            DrawWifiBridgeOption();
            ImGui::PopTextWrapPos();

            const std::string nic = wired ? wired->name : (wifiOnly && wifiBridge_) ? wifi->name : "Ethernet";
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
        for (auto& a : adapters_) {
            ImGui::TextColored(a.up ? ImGui::GetStyleColorVec4(ImGuiCol_Text) : kDim, "%s", a.name.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s%s\nMAC %s", a.description.c_str(), a.up ? "Up" : "Down / disconnected",
                                                          a.dhcp ? ", DHCP" : ", static", a.mac.c_str());
            ImGui::SameLine();
            std::string ips;
            for (size_t i = 0; i < a.ipv4.size(); ++i) {
                if (!ips.empty()) ips += ", ";
                ips += a.ipv4[i];
                if (i < a.prefix.size()) ips += "/" + std::to_string(a.prefix[i]);
            }
            ImGui::TextColored(kDim, "%s  %s", a.hyperVNic ? "vEthernet" : a.wifi ? "Wi-Fi" : a.ethernet ? "Ethernet" : "Virtual",
                               ips.empty() ? "-" : ips.c_str());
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
        if (ImGui::BeginTable("socks", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                              ImVec2(0, std::max(ImGui::GetTextLineHeightWithSpacing() * 8, ImGui::GetContentRegionAvail().y)))) {
            ImGui::TableSetupColumn("Proto", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 2.5f);
            ImGui::TableSetupColumn("Local address");
            ImGui::TableSetupColumn("Seat", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5.5f);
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
                ImGui::TableNextColumn();
                ImGui::Text("%s", e.process.c_str());
                ImGui::SetItemTooltip("PID %lu", e.pid);
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}
