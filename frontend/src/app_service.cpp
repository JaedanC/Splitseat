// Frontend <-> service: config push/pull, agent list, and the per-seat ground
// truth ("Seen") that agents measure from inside each seat's session.
#include "app.h"
#include "rawinput.h"
#include "ui_common.h"

#include <imgui_internal.h> // first-use docking
#include <multiseat/input_ioctl.h>

#include <multiseat/strings.h>

#include <shellapi.h>
#include <algorithm>
#include <cstdio>
#include <map>

using namespace ui;
using multiseat::SeenKind;

// ============================================================== service menu

std::string App::ServiceStatusText() const
{
    if (!service_.Connected()) return "Service: " + service_.Status();
    std::string s = "Service: connected";
    if (service_.serviceConsoleMode) s += " (console)";
    if (service_.hasConfig) {
        char b[64];
        snprintf(b, sizeof(b), " | config rev %llu, %s", (unsigned long long)service_.configRevision, ServiceInSync() ? "in sync" : "differs");
        s += b;
    }
    return s;
}

bool App::ServiceInSync() const
{
    return service_.hasConfig && service_.configText == SerializeConfig();
}

void App::PushConfigToService()
{
    if (!service_.SendConfig(SerializeConfig())) {
        MessageBoxW(hwnd_, L"Could not send the config to the service.", L"Multiseat", MB_ICONERROR);
    }
}

void App::AutoApplyConfig(double now)
{
    if (now < nextAutoCheck_) return;
    nextAutoCheck_ = now + 0.2;
    if (!IsOn() || !service_.Connected() || !service_.hasConfig) { autoPending_.clear(); return; }
    const std::string text = SerializeConfig();
    if (text == service_.configText) { autoPending_.clear(); return; }
    if (text != autoPending_) { autoPending_ = text; autoPendingAt_ = now; return; } // still changing (typing, dragging)
    if (now - autoPendingAt_ < 0.5 || text == autoPushed_) return;                  // settle; never resend one the service refused
    if (service_.SendConfig(text)) autoPushed_ = text;
}

void App::LoadConfigFromService()
{
    if (!service_.hasConfig || !ConfirmClose()) return;
    std::string err;
    if (!ParseConfig(service_.configText, err)) {
        MessageBoxW(hwnd_, Wide("The service's config could not be read: " + err).c_str(), L"Multiseat", MB_ICONERROR);
        return;
    }
    // It is not a file: becomes an untitled document the user can Save As.
    configPath_.clear();
    savedText_ = SerializeConfig();
    dirty_ = false;
    for (auto& [id, seat] : assigned_) RememberDevice(id);
    UpdateTitle();
}

void App::LaunchSibling(const wchar_t* exe, const wchar_t* args)
{
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir = self;
    dir = dir.substr(0, dir.find_last_of(L'\\'));
    const std::wstring path = dir + L"\\" + exe;
    const auto r = (INT_PTR)ShellExecuteW(hwnd_, L"open", path.c_str(), args, dir.c_str(), SW_SHOWNORMAL);
    if (r <= 32) MessageBoxW(hwnd_, (L"Could not start " + path).c_str(), L"Multiseat", MB_ICONERROR);
}

void App::DrawServiceMenu()
{
    if (!ImGui::BeginMenu("Service")) return;
    const bool connected = service_.Connected();
    ImGui::TextDisabled("%s", ServiceStatusText().c_str());
    if (connected && !service_.serviceConfigPath.empty()) ImGui::TextDisabled("Active config: %s", service_.serviceConfigPath.c_str());
    ImGui::Separator();
    if (ImGui::MenuItem("Apply this config to the service", nullptr, false, connected && !ServiceInSync())) PushConfigToService();
    ImGui::SetItemTooltip("Sends the current seats, assignments and policies to the service, which saves them as the active config.");
    if (ImGui::MenuItem("Load the service's active config", nullptr, false, connected && service_.hasConfig && !ServiceInSync())) LoadConfigFromService();
    ImGui::Separator();
    if (ImGui::MenuItem("Start dev service (console window)", nullptr, false, !connected)) LaunchSibling(L"MultiseatService.exe", L"--console");
    ImGui::SetItemTooltip("Runs MultiseatService.exe --console: the real service logic without installing anything.");
    bool agentHere = false;
    for (auto& a : service_.agents) agentHere |= a.session == CurrentSessionId();
    if (ImGui::MenuItem("Start agent in this session", nullptr, false, connected && !agentHere)) LaunchSibling(L"MultiseatAgent.exe", nullptr);
    ImGui::SetItemTooltip("Runs MultiseatAgent.exe here so this session's ground truth shows in Assigned vs Seen.");
    ImGui::EndMenu();
}

// ============================================================== agents

int App::SeatForAgent(const AgentInfo& a) const
{
    if (auto it = agentSeatOverride_.find(a.session); it != agentSeatOverride_.end()) return it->second;
    if (a.hasSnapshot)
        for (int s = 0; s < seatCount_; ++s)
            if (!seats_[s].account.empty() && (EqualsI(a.snapshot.user, seats_[s].account) || EndsWithI(a.snapshot.user, "\\" + seats_[s].account)))
                return s;
    // An agent in the frontend's own session stands in for the "local" seat.
    return a.session == CurrentSessionId() ? localSeat_ : -1;
}

const AgentInfo* App::AgentForSeat(int seat) const
{
    for (auto& a : service_.agents)
        if (SeatForAgent(a) == seat) return &a;
    return nullptr;
}

void App::DrawAgentsTable()
{
    ImGui::SeparatorText("Seat agents");
    if (!service_.Connected()) {
        ImGui::TextColored(kDim, "Not connected to the service.");
        if (ImGui::SmallButton("Start dev service")) LaunchSibling(L"MultiseatService.exe", L"--console");
        return;
    }
    if (service_.agents.empty()) {
        ImGui::TextColored(kDim, "No agents connected. Each seat session runs one.");
        if (ImGui::SmallButton("Start agent in this session")) LaunchSibling(L"MultiseatAgent.exe", nullptr);
        return;
    }
    if (!ImGui::BeginTable("agents", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable)) return;
    ImGui::TableSetupColumn("Session", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 3.5f);
    ImGui::TableSetupColumn("User");
    ImGui::TableSetupColumn("Report", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 4.0f);
    ImGui::TableSetupColumn("Seat", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 7.0f);
    ImGui::TableHeadersRow();
    const double now = ImGui::GetTime();
    for (auto& a : service_.agents) {
        ImGui::PushID((int)a.session);
        ImGui::TableNextRow();
        ImGui::TableNextColumn(); ImGui::Text("%u%s", a.session, a.session == CurrentSessionId() ? "*" : "");
        ImGui::TableNextColumn(); ImGui::TextUnformatted(a.hasSnapshot ? a.snapshot.user.c_str() : "(waiting)");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Agent pid %u, build %s", a.pid, a.hasSnapshot ? a.snapshot.agentBuild.c_str() : "?");
        ImGui::TableNextColumn();
        if (a.hasSnapshot) ImGui::Text("%.0fs ago", a.msSinceReport / 1000.0 + (now - service_.agentsReceivedAt));
        else ImGui::TextDisabled("-");
        ImGui::TableNextColumn();
        const int seat = SeatForAgent(a);
        const bool manual = agentSeatOverride_.count(a.session) > 0;
        std::string label = seat >= 0 ? seats_[seat].name : "none";
        if (!manual) label += " (auto)";
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##seat", label.c_str())) {
            if (ImGui::Selectable("Automatic", !manual)) agentSeatOverride_.erase(a.session);
            ImGui::SetItemTooltip("Matches the agent's Windows user to a seat's account; an agent in this session stands in for the local seat.");
            if (ImGui::Selectable("None", manual && seat < 0)) agentSeatOverride_[a.session] = -1;
            for (int s = 0; s < seatCount_; ++s)
                if (ImGui::Selectable(seats_[s].name.c_str(), manual && seat == s)) agentSeatOverride_[a.session] = s;
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

// ============================================================== drivers

void App::DrawDrivers()
{
    if (ImGuiWindow* neighbour = ImGui::FindWindowByName("Network"); neighbour && neighbour->DockId)
        ImGui::SetNextWindowDockID(neighbour->DockId, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Drivers")) { ImGui::End(); return; }
    if (!service_.Connected()) {
        ImGui::TextColored(kDim, "Not connected to the service. The service's policy engine drives the drivers.");
        ImGui::End();
        return;
    }
    if (!service_.hasDriverReport) {
        ImGui::TextColored(kDim, "Waiting for the service's first driver report...");
        ImGui::End();
        return;
    }
    const multiseat::DriverReport& rep = service_.driverReport;
    ImGui::TextColored(kDim, "What the service pushed for config revision %llu, with live counters.", (unsigned long long)rep.configRevision);
    auto status = [&](const char* name, bool ok, const std::string& err) {
        ImGui::TextUnformatted(name);
        ImGui::SameLine(ImGui::GetFontSize() * 8);
        if (ok) ImGui::TextColored(kGood, "ok");
        else ImGui::TextColored(kWarn, "unavailable: %s", err.c_str());
    };
    status("Virtual input", rep.vinputOk, rep.vinputError);
    status("Input filter", rep.inputOk, rep.inputError);
    status("Access filter", rep.accessOk, rep.accessError);

    // Names for route targets.
    auto labelOf = [&](const std::string& inst) -> std::string {
        for (auto& d : rep.devices)
            if (d.instanceId == inst && !d.label.empty()) return d.label;
        return inst;
    };
    auto sessionsText = [](uint64_t mask) {
        std::string s;
        for (int i = 0; i < 62; ++i)
            if ((mask >> i) & 1) s += (s.empty() ? "" : ",") + std::to_string(i);
        if ((mask >> 62) & 1) s += " (session 0: Multiseat only)";
        return s.empty() ? std::string("none") : s;
    };

    ImGui::SeparatorText("Seats");
    if (ImGui::BeginTable("drvseats", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn("Seat");
        ImGui::TableSetupColumn("Session");
        ImGui::TableSetupColumn("Virtual keyboard");
        ImGui::TableSetupColumn("Virtual mouse");
        ImGui::TableHeadersRow();
        for (auto& s : rep.seats) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (s.seat < multiseat::kMaxSeats) SeatBadge(seats_[s.seat].name.c_str(), seats_[s.seat].color, true);
            ImGui::TableNextColumn();
            if (s.session >= 0) ImGui::Text("%d", s.session); else ImGui::TextColored(kDim, "not signed in");
            ImGui::TableNextColumn();
            ImGui::TextColored(s.keyboardInstance.empty() ? kWarn : kGood, "%s", s.keyboardInstance.empty() ? "missing" : "present");
            if (!s.keyboardInstance.empty()) ImGui::SetItemTooltip("%s", s.keyboardInstance.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(s.mouseInstance.empty() ? kWarn : kGood, "%s", s.mouseInstance.empty() ? "missing" : "present");
            if (!s.mouseInstance.empty()) ImGui::SetItemTooltip("%s", s.mouseInstance.c_str());
        }
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Filtered devices");
    static bool showAll = false;
    ImGui::Checkbox("Show every filtered stack", &showAll);
    ImGui::SetItemTooltip("By default only keyboard/mouse collections (where input is routed) are listed.");
    if (ImGui::BeginTable("drvdevs", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Device", ImGuiTableColumnFlags_WidthStretch, 2.2f);
        ImGui::TableSetupColumn("Seat", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Route", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Packets", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Access", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableHeadersRow();
        for (auto& d : rep.devices) {
            if (!showAll && !d.inputFiltered) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(d.label.empty() ? d.instanceId.c_str() : d.label.c_str());
            ImGui::SetItemTooltip("%s", d.instanceId.c_str());
            ImGui::TableNextColumn();
            if (d.seat >= 0 && d.seat < multiseat::kMaxSeats) SeatBadge(seats_[d.seat].name.c_str(), seats_[d.seat].color, !d.seatVirtual);
            else ImGui::TextDisabled("-");
            ImGui::TableNextColumn();
            if (!d.inputFiltered) ImGui::TextDisabled("-");
            else if (d.routeMode == MSIN_MODE_REDIRECT) ImGui::Text("-> %s", labelOf(d.routeTarget).c_str());
            else if (d.routeMode == MSIN_MODE_DROP) ImGui::TextColored(kWarn, "dropped");
            else ImGui::TextColored(kDim, "pass");
            ImGui::TableNextColumn();
            if (d.inputFiltered) {
                ImGui::Text("%u", d.packets);
                ImGui::SetItemTooltip("passed %u, dropped %u, redirected %u, redirect failed %u", d.passed, d.dropped, d.redirected, d.redirectFailed);
            } else {
                ImGui::TextDisabled("-");
            }
            ImGui::TableNextColumn();
            if (!d.accessFiltered) ImGui::TextDisabled("-");
            else if (!d.hasPolicy) ImGui::TextColored(kDim, "unrestricted");
            else ImGui::Text("sessions %s", sessionsText(d.allowedSessions).c_str());
            if (d.accessFiltered)
                ImGui::SetItemTooltip("user-mode opens allowed %u, denied %u%s", d.opensAllowed, d.opensDenied,
                                      d.hasPolicy ? "\nSession 0 (Windows services) is always allowed." : "");
        }
        ImGui::EndTable();
    }
    if (!rep.notes.empty()) {
        ImGui::SeparatorText("Notes");
        ImGui::PushTextWrapPos(0.0f);
        for (auto& n : rep.notes) ImGui::TextColored(kWarn, "%s", n.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
}

// ============================================================== ground truth

namespace {

struct SeenGroup {
    std::string label;
    uint32_t kinds = 0;       // bit per SeenKind
    bool ok = true;
    std::string why;
    int blocked = 0;          // HID interfaces refused
    int openable = 0;
};

const char* KindsText(uint32_t kinds)
{
    static std::string s;
    s.clear();
    auto add = [&](SeenKind k, const char* t) { if (kinds & (1u << (int)k)) { if (!s.empty()) s += ", "; s += t; } };
    add(SeenKind::RawKeyboard, "keyboard");
    add(SeenKind::RawMouse, "mouse");
    add(SeenKind::RawHid, "raw HID");
    add(SeenKind::HidInterface, "HID");
    add(SeenKind::AudioRender, "speaker");
    add(SeenKind::AudioCapture, "mic");
    return s.c_str();
}

} // namespace

void App::DrawSeenFromAgent(int seat, const AgentInfo& a)
{
    const multiseat::Snapshot& s = a.snapshot;
    ImGui::TextColored(kDim, "  agent: session %u, %s", a.session, s.user.c_str());

    // One line per physical device: everything an agent sees is grouped under
    // the device it belongs to, then judged against the routing table.
    std::map<std::string, SeenGroup> input, audio;
    int unknown = 0;
    for (auto& d : s.devices) {
        const int idx = tree_.Find(d.instanceId);
        if (idx < 0) { ++unknown; continue; }
        const bool isAudio = d.kind == SeenKind::AudioRender || d.kind == SeenKind::AudioCapture;
        const int root = PhysicalRoot(idx);
        SeenGroup& g = (isAudio ? audio : input)[tree_.nodes[root].instanceId];
        if (g.label.empty()) g.label = DisplayName(root); // the device, not one of its endpoints/interfaces
        g.kinds |= 1u << (int)d.kind;
        if (d.kind == SeenKind::HidInterface) (d.openable ? g.openable : g.blocked)++;
        // Only what the seat can actually reach counts against it.
        if (d.kind == SeenKind::HidInterface && !d.openable) continue;
        const Feed f = EffectiveFeed(idx);
        if (!f.Feeds(seat)) {
            g.ok = false;
            g.why = f.owner >= 0 ? "assigned to " + seats_[f.owner].name : "unassigned";
        } else if (f.owner != seat && g.why.empty()) {
            g.why = std::string(kModes[(int)f.mode].name) + " from " + seats_[f.owner].name;
        }
    }

    auto list = [&](const char* title, std::map<std::string, SeenGroup>& groups) {
        int leaks = 0;
        for (auto& [id, g] : groups) leaks += !g.ok;
        if (ImGui::TreeNodeEx(title, ImGuiTreeNodeFlags_DefaultOpen, "%s (%zu%s)", title, groups.size(),
                              leaks ? (", " + std::to_string(leaks) + " leaking").c_str() : "")) {
            for (auto& [id, g] : groups) {
                const std::string extra = g.blocked ? "  [" + std::to_string(g.blocked) + " blocked]" : "";
                if (g.ok) ImGui::BulletText("%s  (%s)%s%s%s", g.label.c_str(), KindsText(g.kinds), g.why.empty() ? "" : "  - ", g.why.c_str(), extra.c_str());
                else ImGui::TextColored(kBad, "  LEAK %s  (%s) - %s%s", g.label.c_str(), KindsText(g.kinds), g.why.c_str(), extra.c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", id.c_str());
            }
            ImGui::TreePop();
        }
    };
    list("Input devices", input);
    list("Audio endpoints", audio);
    if (s.xinputMask) {
        std::string slots;
        for (int i = 0; i < 4; ++i)
            if ((s.xinputMask >> i) & 1) slots += (slots.empty() ? "" : ", ") + std::to_string(i);
        ImGui::TextColored(kWarn, "  XInput slots %s visible", slots.c_str());
        ImGui::SetItemTooltip("XInput is not session-aware: every seat sees every controller until the device filter lands.");
    }
    if (!s.displays.empty() && ImGui::TreeNode("displays", "Displays (%zu)", s.displays.size())) {
        for (auto& d : s.displays) ImGui::BulletText("%s", d.c_str());
        ImGui::TreePop();
    }
    if (!s.sockets.empty() && ImGui::TreeNode("sockets", "Listening sockets (%zu)", s.sockets.size())) {
        for (auto& k : s.sockets) ImGui::BulletText("%s %s:%u  %s", k.tcp ? "TCP" : "UDP", k.localIp.c_str(), k.port, k.process.c_str());
        ImGui::TreePop();
    }
    if (unknown) ImGui::TextColored(kDim, "  %d item(s) not in this PC's device tree", unknown);
}

void App::DrawSeenLocal(int seat)
{
    ImGui::TextColored(kDim, "  no agent; raw input arriving in this session (%lu):", CurrentSessionId());
    for (auto& [h, st] : g_rawInput.devices) {
        const int idx = tree_.Find(st.instanceId);
        const Feed f = idx >= 0 ? EffectiveFeed(idx) : Feed{};
        const std::string name = idx >= 0 ? DisplayName(PhysicalRoot(idx)) : st.instanceId;
        if (f.Feeds(seat)) ImGui::BulletText("%s  %s", st.type.c_str(), name.c_str());
        else ImGui::TextColored(kBad, "  LEAK %s  %s  (%s)", st.type.c_str(), name.c_str(),
                                f.owner >= 0 ? ("assigned to " + seats_[f.owner].name).c_str() : "unassigned");
    }
    if (g_rawInput.devices.empty()) ImGui::TextColored(kDim, "  no input yet");
}
