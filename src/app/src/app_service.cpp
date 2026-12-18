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

// The service binary next to this program (the build folder, or the install itself) against the
// one Windows runs: different files = an app newer (or older) than the installed service.
std::string App::ServiceMismatch()
{
    wchar_t self[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) return "";
    std::wstring sibling = self;
    sibling = sibling.substr(0, sibling.find_last_of(L"\\/") + 1) + L"MultiseatService.exe";
    std::wstring installed;
    if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
        if (SC_HANDLE svc = OpenServiceW(scm, multiseat::kServiceName, SERVICE_QUERY_CONFIG)) {
            DWORD need = 0;
            QueryServiceConfigW(svc, nullptr, 0, &need);
            std::vector<BYTE> buf(need + 16);
            auto* qc = (QUERY_SERVICE_CONFIGW*)buf.data();
            if (QueryServiceConfigW(svc, qc, (DWORD)buf.size(), &need) && qc->lpBinaryPathName) {
                installed = qc->lpBinaryPathName;
                if (!installed.empty() && installed[0] == L'"') installed = installed.substr(1, installed.find(L'"', 1) - 1);
                else installed = installed.substr(0, installed.find(L".exe") == std::wstring::npos ? installed.size() : installed.find(L".exe") + 4);
            }
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    if (installed.empty() || _wcsicmp(installed.c_str(), sibling.c_str()) == 0) return "";
    WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
    if (!GetFileAttributesExW(sibling.c_str(), GetFileExInfoStandard, &a) || !GetFileAttributesExW(installed.c_str(), GetFileExInfoStandard, &b)) return "";
    const ULONGLONG ta = ((ULONGLONG)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
    const ULONGLONG tb = ((ULONGLONG)b.ftLastWriteTime.dwHighDateTime << 32) | b.ftLastWriteTime.dwLowDateTime;
    const bool sameSize = a.nFileSizeLow == b.nFileSizeLow && a.nFileSizeHigh == b.nFileSizeHigh;
    const ULONGLONG diff = ta > tb ? ta - tb : tb - ta;
    if (sameSize && diff < 20000000ull) return ""; // within 2 s: a copy of the same build
    return std::string("This app is from ") + Utf8(sibling.substr(0, sibling.find_last_of(L'\\'))) + ",\nbut Windows runs the service from " +
           Utf8(installed) + (ta > tb ? ", which is older" : ", which is a different build") +
           ".\nSettings the installed service does not know do nothing. To update it:\n  python scripts/setup.py install";
}

bool App::ServiceInSync() const
{
    return service_.hasConfig && service_.configText == SerializeConfig();
}

void App::PushConfigToService()
{
    if (!service_.SendConfig(SerializeConfig())) {
        MessageBoxW(hwnd_, L"Could not send the config to the service.", L"Splitseat", MB_ICONERROR);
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
        MessageBoxW(hwnd_, Wide("The service's config could not be read: " + err).c_str(), L"Splitseat", MB_ICONERROR);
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
    if (r <= 32) MessageBoxW(hwnd_, (L"Could not start " + path).c_str(), L"Splitseat", MB_ICONERROR);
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
    // An agent in the frontend's own session is the Desktop's.
    return a.session == CurrentSessionId() ? 0 : -1; // the Desktop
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
    auto sessionsText = [&rep](uint64_t mask) {
        std::string s;
        if (rep.accessSeatBits) { // bit 0 = session 0 (services), bit 1+s = seat s
            if (mask & 1) s = "services";
            for (int i = 0; i < 61; ++i)
                if ((mask >> (1 + i)) & 1) s += (s.empty() ? "" : ",") + multiseat::SeatLabel(i);
        } else {
            for (int i = 0; i < 62; ++i)
                if ((mask >> i) & 1) s += (s.empty() ? "" : ",") + std::to_string(i);
        }
        if ((mask >> 62) & 1) s += " (session 0: Splitseat only)";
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
