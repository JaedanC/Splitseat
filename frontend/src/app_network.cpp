// Network window: virtual switch status, seat -> address plan, adapters, sockets.
#include "app.h"
#include "ui_common.h"

#include <shellapi.h>
#include <cstdio>

using namespace ui;

namespace {

void StatusLine(bool ok, const char* label, const char* okText, const char* badText, const ImVec4& badColor = kWarn)
{
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetFontSize() * 10.0f);
    ImGui::TextColored(ok ? kGood : badColor, "%s", ok ? okText : badText);
}

} // namespace

void App::DrawNetwork()
{
    if (!ImGui::Begin("Network")) { ImGui::End(); return; }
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

    // ------------------------------------------------------------ virtual switch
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

    if (ImGui::CollapsingHeader("Virtual switch", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (!vnics.empty())
            ImGui::TextColored(kGood, "Virtual switch in place: %zu vEthernet adapter(s) available for per-seat DHCP.", vnics.size());
        else if (hyperVRole)
            ImGui::TextColored(kWarn, "Hyper-V is enabled but no LAN-facing virtual switch exists yet.");
        else
            ImGui::TextColored(kWarn, "No virtual switch. DHCP per seat is unavailable until one is set up.");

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

        if (ImGui::TreeNode("How to set up per-seat vNICs")) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(
                "DHCP per seat needs one virtual NIC per seat, each with its own MAC, so the router hands out a separate lease. "
                "On Windows the supported way is a Hyper-V external virtual switch plus a host vNIC per seat, which needs the "
                "Hyper-V role (Windows Pro, Enterprise or Education).");
            if (wifi && wifi->up && !(wired && wired->up))
                ImGui::TextColored(kWarn,
                    "You are on Wi-Fi. A Wi-Fi client can only use its own MAC, so an external switch on Wi-Fi rewrites every "
                    "vNIC to the Wi-Fi MAC and most routers will not hand out separate leases. Use wired Ethernet for DHCP per seat.");
            ImGui::TextColored(kDim, "Without Hyper-V, use Static instead: add extra IPs to one adapter and pick one per seat.");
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

    // ------------------------------------------------------------ seat plan
    if (ImGui::CollapsingHeader("Seats -> network", ImGuiTreeNodeFlags_DefaultOpen)) {
        int sharedCount = 0;
        for (int s = 0; s < seatCount_; ++s) {
            const Seat& seat = seats_[s];
            SeatChip(seat.color);
            switch (seat.netMode) {
            case NetMode::Shared:
                ++sharedCount;
                ImGui::Text("%s: shared (PC's address)", seat.name.c_str());
                break;
            case NetMode::Static:
                ImGui::Text("%s: static %s", seat.name.c_str(), seat.staticIp.empty() ? "(none chosen)" : seat.staticIp.c_str());
                break;
            case NetMode::Dhcp: {
                const std::string vnic = seat.dhcpAdapter.empty() ? "vEthernet (" + seat.name + ") - to be created" : seat.dhcpAdapter;
                ImGui::Text("%s: DHCP via %s", seat.name.c_str(), vnic.c_str());
                if (!hyperVRole) ImGui::TextColored(kBad, "    needs the Hyper-V virtual switch (see above)");
                else if (!seat.dhcpAdapter.empty()) {
                    bool found = false;
                    for (auto* a : vnics) found |= a->name == seat.dhcpAdapter;
                    if (!found) ImGui::TextColored(kBad, "    adapter '%s' not found", seat.dhcpAdapter.c_str());
                }
                break;
            }
            }
        }
        if (sharedCount > 1)
            ImGui::TextColored(kWarn, "%d seats share the PC's address: servers on the same port will clash.", sharedCount);
        for (int a = 0; a < seatCount_; ++a)
            for (int b = a + 1; b < seatCount_; ++b)
                if (seats_[a].netMode == NetMode::Static && seats_[b].netMode == NetMode::Static &&
                    !seats_[a].staticIp.empty() && seats_[a].staticIp == seats_[b].staticIp)
                    ImGui::TextColored(kBad, "%s and %s use the same static IP.", seats_[a].name.c_str(), seats_[b].name.c_str());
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
                for (auto& ip : a.ipv4) { if (!ips.empty()) ips += ", "; ips += ip; }
                ImGui::TextUnformatted(ips.empty() ? "-" : ips.c_str());
                ImGui::TableNextColumn(); ImGui::TextUnformatted(a.mac.c_str());
            }
            ImGui::EndTable();
        }
    }

    // ------------------------------------------------------------ sockets
    if (ImGui::CollapsingHeader("Listening sockets")) {
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputTextWithHint("##sf", "filter by process, IP or port", socketFilter_, sizeof(socketFilter_));
        if (ImGui::BeginTable("socks", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                              ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 16))) {
            ImGui::TableSetupColumn("Proto", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 2.5f);
            ImGui::TableSetupColumn("Local address");
            ImGui::TableSetupColumn("Session", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 3.5f);
            ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 3.5f);
            ImGui::TableSetupColumn("Process");
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            for (auto& e : sockets_) {
                char addr[48];
                snprintf(addr, sizeof(addr), "%s:%u", e.localIp.c_str(), e.port);
                if (socketFilter_[0] && !ContainsI(addr, socketFilter_) && !ContainsI(e.process, socketFilter_)) continue;
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::TextUnformatted(e.tcp ? "TCP" : "UDP");
                ImGui::TableNextColumn(); ImGui::TextUnformatted(addr);
                ImGui::TableNextColumn(); ImGui::Text("%lu", e.session);
                ImGui::TableNextColumn(); ImGui::Text("%lu", e.pid);
                ImGui::TableNextColumn(); ImGui::TextUnformatted(e.process.c_str());
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}
