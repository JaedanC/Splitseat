// Config file: seats, device assignments and per-device policies.
//
// Plain text, one "[section]" per seat and per device, "key=value" lines.
// Every assigned device carries a description (name, kind, last location,
// model key) so it can be shown and re-matched while unplugged.
//
// Frontend preferences (auto-load, last config path) are not part of the
// config; they live in the ImGui ini via a settings handler.
#include "app.h"
#include "ui_common.h"
#include <multiseat/strings.h>

#include <imgui_internal.h> // ImGuiSettingsHandler
#include <commdlg.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace ui;
using multiseat::IdentityPolicy;
using multiseat::SharingMode;

namespace {

bool FileExists(const std::string& path)
{
    return !path.empty() && GetFileAttributesW(Wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::string FileName(const std::string& path)
{
    const size_t s = path.find_last_of("\\/");
    return s == std::string::npos ? path : path.substr(s + 1);
}

// Shows a Windows file dialog; returns the chosen UTF-8 path or "".
std::string FileDialog(HWND owner, bool save, const std::string& initial)
{
    wchar_t file[MAX_PATH] = {};
    std::wstring init = Wide(initial), dir;
    if (!init.empty()) {
        const size_t s = init.find_last_of(L"\\/");
        dir = s == std::wstring::npos ? L"" : init.substr(0, s);
        wcsncpy_s(file, init.substr(s == std::wstring::npos ? 0 : s + 1).c_str(), _TRUNCATE);
    }
    OPENFILENAMEW ofn{ sizeof(ofn) };
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Splitseat config (*.mscfg)\0*.mscfg\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    ofn.lpstrDefExt = L"mscfg";
    ofn.Flags = OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL ok = save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    return ok ? Utf8(file) : std::string();
}

} // namespace

// ============================================================== preferences

void App::RegisterSettingsHandler()
{
    ImGuiSettingsHandler h;
    h.TypeName = "Multiseat";
    h.TypeHash = ImHashStr("Multiseat");
    h.UserData = this;
    h.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char* name) -> void* {
        return strcmp(name, "Prefs") == 0 ? (void*)1 : nullptr;
    };
    h.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, void*, const char* line) {
        App* app = (App*)handler->UserData;
        if (strncmp(line, "AutoLoad=", 9) == 0) app->autoLoad_ = atoi(line + 9) != 0;
        else if (strncmp(line, "LastConfig=", 11) == 0) app->lastConfigPref_ = line + 11;
        else if (strncmp(line, "Page=", 5) == 0) app->page_ = std::clamp(atoi(line + 5), 0, (int)kPageCount - 1);
        else if (strncmp(line, "KeepAbove=", 10) == 0) app->keepAbove_ = atoi(line + 10) != 0;
        else if (strncmp(line, "LoadReport=", 11) == 0) app->showLoadReport_ = atoi(line + 11) != 0;
        else if (strncmp(line, "FrameLimit=", 11) == 0) app->frameLimit_ = std::clamp(atoi(line + 11), 0, 1000);
        else if (strncmp(line, "MainAdapter=", 12) == 0) app->mainAdapterPref_ = line + 12;
    };
    h.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf) {
        App* app = (App*)handler->UserData;
        buf->appendf("[%s][Prefs]\n", handler->TypeName);
        buf->appendf("AutoLoad=%d\n", app->autoLoad_ ? 1 : 0);
        buf->appendf("KeepAbove=%d\n", app->keepAbove_ ? 1 : 0);
        buf->appendf("LoadReport=%d\n", app->showLoadReport_ ? 1 : 0);
        buf->appendf("FrameLimit=%d\n", app->frameLimit_);
        buf->appendf("MainAdapter=%s\n", app->mainAdapterPref_.c_str());
        buf->appendf("LastConfig=%s\n\n", app->configPath_.c_str());
    };
    ImGui::AddSettingsHandler(&h);
}

std::string App::DefaultConfigPath() const
{
    // Documents default to ProgramData next to the service's active config.
    return multiseat::ProgramDataDir() + R"(\multiseat.mscfg)";
}

// ============================================================== serialize

multiseat::Config App::ToConfig() const
{
    multiseat::Config c;
    c.seatCount = seatCount_;
    for (int s = 0; s < multiseat::kMaxSeats; ++s) {
        const Seat& a = seats_[s];
        multiseat::SeatConfig& b = c.seats[s];
        b.name = a.name;
        b.account = a.account;
        b.enabled = a.enabled;
        b.netMode = a.netMode;
        b.staticIp = a.staticIp;
        b.audioOutput = a.audioOutput;
        b.mixVolume = a.mixVolume;
        b.mixPan = a.mixPan;
        b.dhcpAdapter = a.dhcpAdapter;
        b.staticAdapter = a.staticAdapter;
        b.dualStack = a.dualStack;
        b.affinity = a.affinity;
    }
    c.assigned.insert(assigned_.begin(), assigned_.end());
    c.policy.insert(policy_.begin(), policy_.end());
    c.records.insert(records_.begin(), records_.end());
    c.desks = desks_;
    c.deskDevices.insert(deskOf_.begin(), deskOf_.end());
    c.display = layout_;
    c.hotkeyViews = hotkeyViews_;
    c.hotkeyNext = hotkeyNext_;
    c.hotkeyDesk = hotkeyDesk_;
    c.steamPerSeat = steamPerSeat_;
    c.audioLatencyMs = audioLatencyMs_;
    c.signInTogether = signInTogether_;
    c.keepSignedIn = keepSignedIn_;
    c.ownNetwork = ownNetwork_;
    c.ownNetworkAdapter = ownNetworkAdapter_;
    c.ownNetworkNotify = ownNetworkNotify_;
    c.wifiBridge = wifiBridge_;
    c.ownNetworkNat = ownNetworkNat_;
    return c;
}

void App::FromConfig(const multiseat::Config& c)
{
    ResetSeats();
    seatCount_ = c.seatCount;
    for (int s = 0; s < multiseat::kMaxSeats; ++s) {
        const multiseat::SeatConfig& a = c.seats[s];
        Seat& b = seats_[s];
        b.name = a.name;
        b.account = a.account;
        b.enabled = a.enabled;
        b.netMode = a.netMode;
        b.staticIp = a.staticIp;
        b.audioOutput = a.audioOutput;
        b.mixVolume = a.mixVolume;
        b.mixPan = a.mixPan;
        b.dhcpAdapter = a.dhcpAdapter;
        b.staticAdapter = a.staticAdapter;
        b.dualStack = a.dualStack;
        b.affinity = a.affinity;
    }
    assigned_ = { c.assigned.begin(), c.assigned.end() };
    policy_ = { c.policy.begin(), c.policy.end() };
    records_ = { c.records.begin(), c.records.end() };
    desks_ = c.desks;
    deskOf_ = { c.deskDevices.begin(), c.deskDevices.end() };
    layout_ = c.display;
    hotkeyViews_ = c.hotkeyViews;
    hotkeyNext_ = c.hotkeyNext;
    hotkeyDesk_ = c.hotkeyDesk;
    steamPerSeat_ = c.steamPerSeat;
    audioLatencyMs_ = c.audioLatencyMs;
    signInTogether_ = c.signInTogether;
    keepSignedIn_ = c.keepSignedIn;
    ownNetwork_ = c.ownNetwork;
    ownNetworkAdapter_ = c.ownNetworkAdapter;
    ownNetworkNotify_ = c.ownNetworkNotify;
    wifiBridge_ = c.wifiBridge;
    ownNetworkNat_ = c.ownNetworkNat;
    selectedView_ = -1;
    LayoutChanged();
}

std::string App::SerializeConfig() const
{
    return multiseat::SerializeConfig(ToConfig());
}

void App::ResetSeats()
{
    for (int i = 0; i < multiseat::kMaxSeats; ++i) {
        seats_[i] = Seat{};
        seats_[i].name = multiseat::SeatLabel(i);
        seats_[i].account = i == 0 ? std::string() : "seat" + std::to_string(i);
        seats_[i].color = kSeatColors[i];
    }
}

bool App::ParseConfig(const std::string& text, std::string& err)
{
    multiseat::Config c;
    if (!multiseat::ParseConfig(text, c, err)) return false;
    FromConfig(c);
    return true;
}

// ============================================================== load / save

bool App::LoadConfig(const std::string& path)
{
    report_ = LoadReport{};
    report_.path = path;
    std::string text, err;
    if (!multiseat::ReadFileUtf8(path, text)) {
        report_.error = "Could not read " + path;
        openReport_ = true;
        return false;
    }
    RefreshDevices(); // match against what is plugged in right now
    if (!ParseConfig(text, err)) {
        report_.error = err;
        openReport_ = true;
        NewConfig();
        return false;
    }
    configPath_ = path;
    savedText_ = SerializeConfig(); // what the file says; automatic re-matches below show as unsaved changes

    std::vector<std::string> missing;
    for (auto& [id, seat] : assigned_)
        if (tree_.Find(id) < 0) missing.push_back(id);
    report_.restored = (int)(assigned_.size() - missing.size());
    for (auto& id : missing) {
        const auto pol = policy_.find(id);
        const bool followPort = pol != policy_.end() && pol->second.identity == IdentityPolicy::FollowPort;
        const int cand = FindRelinkCandidate(id);
        // "Follow the port" means whatever is in that port gets the seat: apply it.
        if (followPort && cand >= 0 && tree_.nodes[cand].locationPath == records_[id].location) {
            report_.remapped.push_back(DeviceLabel(id) + "  ->  " + DisplayName(cand) + "  (" + PortText(cand) + ")");
            Relink(id, tree_.nodes[cand].instanceId);
        } else {
            report_.offline.push_back(id);
        }
    }
    for (auto& [id, seat] : assigned_) RememberDevice(id);

    openReport_ = showLoadReport_ && (!report_.offline.empty() || !report_.remapped.empty());
    ImGui::MarkIniSettingsDirty();
    UpdateTitle();
    return true;
}

void App::StartupLoad()
{
    // Runs on the first frame, after ImGui has read the ini (and our prefs).
    // MultiseatFrontend.exe <file.mscfg> opens that file regardless of the auto-load setting.
    if (__argc > 1 && __wargv && FileExists(Utf8(__wargv[1]))) { LoadConfig(Utf8(__wargv[1])); return; }
    if (!autoLoad_) return;
    std::string path = lastConfigPref_;
    if (path.empty() && FileExists(DefaultConfigPath())) path = DefaultConfigPath();
    if (path.empty()) return;
    if (!FileExists(path)) {
        report_ = LoadReport{};
        report_.path = path;
        report_.error = "The last config file no longer exists. Starting with an untitled config.";
        openReport_ = true;
        return;
    }
    LoadConfig(path);
}

bool App::SaveConfig(const std::string& path)
{
    const std::string text = SerializeConfig();
    if (!multiseat::WriteFileAtomic(path, text)) {
        MessageBoxW(hwnd_, (L"Could not write " + Wide(path)).c_str(), L"Splitseat", MB_ICONERROR);
        return false;
    }
    configPath_ = path;
    savedText_ = text;
    dirty_ = false;
    ImGui::MarkIniSettingsDirty();
    UpdateTitle();
    return true;
}

void App::NewConfig()
{
    ResetSeats();
    seatCount_ = 2;
    hotkeyViews_ = multiseat::kDefaultHotkeyViews;
    hotkeyNext_ = multiseat::kDefaultHotkeyNext;
    hotkeyDesk_ = multiseat::kDefaultHotkeyDesk;
    steamPerSeat_ = true;
    audioLatencyMs_ = 250;
    signInTogether_ = true;
    keepSignedIn_ = false;
    ownNetwork_ = false;
    ownNetworkAdapter_.clear();
    ownNetworkNotify_ = true;
    wifiBridge_ = false;
    ownNetworkNat_ = false;
    assigned_.clear();
    policy_.clear();
    records_.clear();
    desks_.clear();
    deskOf_.clear();
    selected_.clear();
    configPath_.clear();
    savedText_ = SerializeConfig();
    dirty_ = false;
    ImGui::MarkIniSettingsDirty();
    UpdateTitle();
}

void App::SaveAs()
{
    const std::string path = FileDialog(hwnd_, true, configPath_.empty() ? DefaultConfigPath() : configPath_);
    if (!path.empty()) SaveConfig(path);
}

void App::OpenDialog()
{
    if (!ConfirmClose()) return;
    const std::string path = FileDialog(hwnd_, false, configPath_.empty() ? DefaultConfigPath() : configPath_);
    if (!path.empty()) LoadConfig(path);
}

bool App::ConfirmClose()
{
    dirty_ = SerializeConfig() != savedText_;
    if (!dirty_) return true;
    const std::wstring name = Wide(configPath_.empty() ? "Untitled" : FileName(configPath_));
    const int r = MessageBoxW(hwnd_, (L"Save changes to " + name + L"?").c_str(), L"Splitseat", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (r == IDCANCEL) return false;
    if (r == IDNO) return true;
    if (configPath_.empty()) SaveAs();
    else SaveConfig(configPath_);
    return !dirty_; // false if the save was cancelled or failed
}

void App::UpdateTitle()
{
    std::string t = "Splitseat - " + (configPath_.empty() ? std::string("Untitled") : FileName(configPath_)) + (dirty_ ? " *" : "");
    SetWindowTextW(hwnd_, Wide(t).c_str());
}

void App::DrawConfigReport()
{
    if (openReport_) { ImGui::OpenPopup("Configuration"); openReport_ = false; }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 26, 0), ImVec2(ImGui::GetFontSize() * 48, FLT_MAX));
    if (!ImGui::BeginPopupModal("Configuration", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;

    ImGui::TextColored(kDim, "%s", report_.path.c_str());
    if (!report_.error.empty()) {
        ImGui::TextColored(kBad, "%s", report_.error.c_str());
    } else {
        ImGui::Text("%d assigned device(s) connected and restored.", report_.restored);
        if (!report_.remapped.empty()) {
            ImGui::SeparatorText("Re-matched by port");
            ImGui::TextWrapped("These devices are set to follow their port, and a different device is now plugged in there:");
            for (auto& l : report_.remapped) ImGui::BulletText("%s", l.c_str());
        }
        if (!report_.offline.empty()) {
            ImGui::SeparatorText("Not connected");
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 46);
            ImGui::TextUnformatted("These assignments are kept and become active again when the device is plugged back in. "
                                   "You can also relink or forget them from the Device Tree.");
            ImGui::PopTextWrapPos();
            for (auto& id : report_.offline) {
                auto it = assigned_.find(id);
                if (it == assigned_.end()) continue;
                SeatChip(seats_[it->second].color);
                ImGui::Text("%s  -> %s", DeviceLabel(id).c_str(), seats_[it->second].name.c_str());
                if (FindRelinkCandidate(id) >= 0) { ImGui::SameLine(); ImGui::TextColored(kWarn, "(possible match connected)"); }
            }
        }
    }
    ImGui::Spacing();
    if (report_.error.empty()) {
        bool dontShow = !showLoadReport_;
        if (ImGui::Checkbox("Don't show this when loading a config", &dontShow)) {
            showLoadReport_ = !dontShow;
            ImGui::MarkIniSettingsDirty();
        }
        ImGui::SetItemTooltip("Options > Show missing devices when loading a config turns it back on.");
    }
    if (ImGui::Button("OK", ImVec2(ImGui::GetFontSize() * 6, 0))) ImGui::CloseCurrentPopup();
    if (report_.error.empty() && !report_.offline.empty()) {
        ImGui::SameLine();
        if (ImGui::Button("Forget disconnected devices")) {
            for (auto& id : report_.offline)
                if (tree_.Find(id) < 0) Assign(id, -1);
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::EndPopup();
}
