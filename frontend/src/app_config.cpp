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

#include <imgui_internal.h> // ImGuiSettingsHandler
#include <commdlg.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <sstream>

using namespace ui;
using multiseat::IdentityPolicy;
using multiseat::SharingMode;

namespace {

constexpr int kConfigVersion = 1;
const char* kModeTokens[] = { "exclusive", "broadcast", "kvm", "split-keys", "split-screen", "mix", "fan-out", "passthrough" };

std::wstring Wide(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

bool FileExists(const std::string& path)
{
    return !path.empty() && GetFileAttributesW(Wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool ReadFile(const std::string& path, std::string& out)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, Wide(path).c_str(), L"rb") != 0 || !f) return false;
    char buf[4096];
    size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

bool WriteFile(const std::string& path, const std::string& text)
{
    const std::wstring w = Wide(path);
    const size_t slash = w.find_last_of(L"\\/");
    if (slash != std::wstring::npos) SHCreateDirectoryExW(nullptr, w.substr(0, slash).c_str(), nullptr);
    // Write to a temp file then swap, so a crash mid-save never truncates the config.
    const std::wstring tmp = w + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    return ok && MoveFileExW(tmp.c_str(), w.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

std::string FileName(const std::string& path)
{
    const size_t s = path.find_last_of("\\/");
    return s == std::string::npos ? path : path.substr(s + 1);
}

std::string Trim(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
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
    ofn.lpstrFilter = L"Multiseat config (*.mscfg)\0*.mscfg\0All files (*.*)\0*.*\0";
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
    };
    h.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf) {
        App* app = (App*)handler->UserData;
        buf->appendf("[%s][Prefs]\n", handler->TypeName);
        buf->appendf("AutoLoad=%d\n", app->autoLoad_ ? 1 : 0);
        buf->appendf("LastConfig=%s\n\n", app->configPath_.c_str());
    };
    ImGui::AddSettingsHandler(&h);
}

std::string App::DefaultConfigPath() const
{
    // Design notes: config lives in ProgramData (the service will own it later).
    wchar_t pd[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH)) wcscpy_s(pd, LR"(C:\ProgramData)");
    return Utf8(pd) + R"(\Multiseat\multiseat.mscfg)";
}

// ============================================================== serialize

std::string App::SerializeConfig() const
{
    std::ostringstream o;
    o << "# Multiseat configuration\n";
    o << "version=" << kConfigVersion << "\n";
    o << "seats=" << seatCount_ << "\n";

    for (int s = 0; s < multiseat::kMaxSeats; ++s) {
        const Seat& seat = seats_[s];
        o << "\n[seat " << (s + 1) << "]\n";
        o << "name=" << seat.name << "\n";
        o << "account=" << seat.account << "\n";
        o << "enabled=" << (seat.enabled ? 1 : 0) << "\n";
        o << "network=" << (seat.netMode == NetMode::Dhcp ? "dhcp" : seat.netMode == NetMode::Static ? "static" : "shared") << "\n";
        if (!seat.staticIp.empty()) o << "static_ip=" << seat.staticIp << "\n";
        if (!seat.dhcpAdapter.empty()) o << "dhcp_adapter=" << seat.dhcpAdapter << "\n";
        char aff[32];
        snprintf(aff, sizeof(aff), "0x%llX", (unsigned long long)seat.affinity);
        o << "affinity=" << aff << "\n";
    }

    // Every device with an assignment or a non-default policy, sorted for stable diffs.
    std::map<std::string, int> ids;
    for (auto& [id, seat] : assigned_) ids[id] = seat + 1;
    for (auto& [id, pol] : policy_)
        if (!pol.IsDefault()) ids.try_emplace(id, 0);
    for (auto& [id, seat1] : ids) {
        o << "\n[device " << id << "]\n";
        o << "seat=" << seat1 << "\n";
        if (auto r = records_.find(id); r != records_.end()) {
            o << "name=" << r->second.name << "\n";
            if (!r->second.kind.empty()) o << "kind=" << r->second.kind << "\n";
            if (!r->second.location.empty()) o << "location=" << r->second.location << "\n";
            if (!r->second.hardwareKey.empty()) o << "hardware=" << r->second.hardwareKey << "\n";
            o << "serial=" << (r->second.hasSerial ? 1 : 0) << "\n";
        }
        if (auto p = policy_.find(id); p != policy_.end() && !p->second.IsDefault()) {
            o << "mode=" << kModeTokens[(int)p->second.mode] << "\n";
            o << "identity=" << (p->second.identity == IdentityPolicy::FollowPort ? "port" : "device") << "\n";
            if (p->second.sharedSeats) o << "shared_seats=" << (int)p->second.sharedSeats << "\n";
        }
    }
    return o.str();
}

void App::ResetSeats()
{
    for (int i = 0; i < multiseat::kMaxSeats; ++i) {
        seats_[i] = Seat{};
        seats_[i].name = "Seat " + std::to_string(i + 1);
        seats_[i].account = "seat" + std::to_string(i + 1);
        seats_[i].color = kSeatColors[i];
    }
}

bool App::ParseConfig(const std::string& text, std::string& err)
{
    if (text.find("version=") == std::string::npos) { err = "Not a Multiseat config (no version line)."; return false; }
    ResetSeats();
    assigned_.clear();
    policy_.clear();
    records_.clear();
    seatCount_ = 2;

    enum { None, SeatSec, DeviceSec } section = None;
    int seatIdx = -1;
    std::string dev;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            const std::string head = line.substr(1, line.size() - 2);
            if (head.rfind("seat ", 0) == 0) {
                section = SeatSec;
                seatIdx = atoi(head.c_str() + 5) - 1;
                if (seatIdx < 0 || seatIdx >= multiseat::kMaxSeats) section = None;
            } else if (head.rfind("device ", 0) == 0) {
                section = DeviceSec;
                dev = ToUpper(Trim(head.substr(7)));
            } else {
                section = None; // unknown section: skip (newer file)
            }
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = Trim(line.substr(0, eq)), val = Trim(line.substr(eq + 1));

        if (section == None) {
            if (key == "version" && atoi(val.c_str()) > kConfigVersion) { err = "Config was written by a newer version."; return false; }
            if (key == "seats") seatCount_ = std::clamp(atoi(val.c_str()), 1, multiseat::kMaxSeats);
        } else if (section == SeatSec) {
            Seat& s = seats_[seatIdx];
            if (key == "name") s.name = val;
            else if (key == "account") s.account = val;
            else if (key == "enabled") s.enabled = val != "0";
            else if (key == "network") s.netMode = val == "dhcp" ? NetMode::Dhcp : val == "static" ? NetMode::Static : NetMode::Shared;
            else if (key == "static_ip") s.staticIp = val;
            else if (key == "dhcp_adapter") s.dhcpAdapter = val;
            else if (key == "affinity") s.affinity = strtoull(val.c_str(), nullptr, 0);
        } else if (section == DeviceSec && !dev.empty()) {
            DeviceRecord& r = records_[dev];
            if (key == "seat") {
                const int s1 = atoi(val.c_str());
                if (s1 >= 1 && s1 <= multiseat::kMaxSeats) assigned_[dev] = s1 - 1;
            }
            else if (key == "name") r.name = val;
            else if (key == "kind") r.kind = val;
            else if (key == "location") r.location = val;
            else if (key == "hardware") r.hardwareKey = val;
            else if (key == "serial") r.hasSerial = val != "0";
            else if (key == "mode") {
                for (int m = 0; m < IM_ARRAYSIZE(kModeTokens); ++m)
                    if (val == kModeTokens[m]) policy_[dev].mode = (SharingMode)m;
            }
            else if (key == "identity") policy_[dev].identity = val == "port" ? IdentityPolicy::FollowPort : IdentityPolicy::FollowDevice;
            else if (key == "shared_seats") policy_[dev].sharedSeats = (uint8_t)atoi(val.c_str());
        }
    }
    // Records only matter for assigned devices.
    for (auto it = records_.begin(); it != records_.end();)
        it = assigned_.count(it->first) ? std::next(it) : records_.erase(it);
    return true;
}

// ============================================================== load / save

bool App::LoadConfig(const std::string& path)
{
    report_ = LoadReport{};
    report_.path = path;
    std::string text, err;
    if (!ReadFile(path, text)) {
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

    openReport_ = !report_.offline.empty() || !report_.remapped.empty();
    ImGui::MarkIniSettingsDirty();
    UpdateTitle();
    return true;
}

void App::StartupLoad()
{
    // Runs on the first frame, after ImGui has read the ini (and our prefs).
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
    if (!WriteFile(path, text)) {
        MessageBoxW(hwnd_, (L"Could not write " + Wide(path)).c_str(), L"Multiseat", MB_ICONERROR);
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
    assigned_.clear();
    policy_.clear();
    records_.clear();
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
    const int r = MessageBoxW(hwnd_, (L"Save changes to " + name + L"?").c_str(), L"Multiseat", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (r == IDCANCEL) return false;
    if (r == IDNO) return true;
    if (configPath_.empty()) SaveAs();
    else SaveConfig(configPath_);
    return !dirty_; // false if the save was cancelled or failed
}

void App::UpdateTitle()
{
    std::string t = "Multiseat - " + (configPath_.empty() ? std::string("Untitled") : FileName(configPath_)) + (dirty_ ? " *" : "");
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
