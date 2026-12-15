// Applications window: programs that need Multiseat's help to run once per seat. For now Steam
// (service/src/steam_guard.h has the details).
#include "app.h"
#include "ui_common.h"

#include <imgui_internal.h> // FindWindowByName / DockId for first-use docking

#include <algorithm>
#include <shellapi.h>

using namespace ui;
using multiseat::DriverReport;

void App::DrawApplications()
{
    if (!ImGui::Begin("Applications")) { ImGui::End(); return; }

    ImGui::SeparatorText("Steam");
    ImGui::Checkbox("Let each seat run its own Steam", &steamPerSeat_);
    ImGui::SetItemTooltip("Steam allows one Steam per PC: starting it in one Windows session shuts down the Steam of every\n"
                          "other session (through one machine-wide event). While Splitseat is on, the service gives every\n"
                          "account its own copy of that event, so each seat's Steam, and the games in that seat, see only\n"
                          "that seat's Steam. Steam itself is not modified. Off: Steam behaves as without Splitseat.");
    ImGui::TextColored(kDim, "Saved with the config; Splitseat uses it as soon as the config is applied (switching on applies it).");

    // Live state from the service.
    const DriverReport* rep = service_.Connected() && service_.hasDriverReport ? &service_.driverReport : nullptr;
    auto sessionName = [&](int32_t session) -> std::string {
        if ((DWORD)session == WTSGetActiveConsoleSessionId()) return seats_[0].name;
        if (rep)
            for (auto& s : rep->seats)
                if (s.session == session && s.seat < multiseat::kMaxSeats) return seats_[s.seat].name;
        return "session " + std::to_string(session);
    };
    ImGui::TextUnformatted("Status");
    ImGui::SameLine(ImGui::GetFontSize() * 7);
    if (!rep) {
        ImGui::TextColored(kDim, "not connected to the service");
    } else {
        switch (rep->steamState) {
        case DriverReport::SteamOff:
            ImGui::TextColored(kDim, IsOn() ? (steamPerSeat_ ? "off (apply the config to turn it on)" : "off") : "Splitseat is off");
            break;
        case DriverReport::SteamNotRunning:
            ImGui::TextColored(kGood, "ready: no Steam running yet");
            break;
        case DriverReport::SteamPerSeat:
            ImGui::TextColored(kGood, "on: each seat runs its own Steam");
            break;
        case DriverReport::SteamGuarded: {
            // A Steam that started before Multiseat was on holds the machine-wide event.
            ImGui::TextColored(kWarn, "partly: restart the Steam of %s", rep->steamOwner.c_str());
            ImGui::SetItemTooltip("That Steam started before Splitseat was on, so it holds Steam's machine-wide event, and other\n"
                                  "seats' Steam can only run beside it in a fragile way (its window may stop responding:\n"
                                  "\"steamwebhelper is not responding\"). Once it has closed, every seat gets its own Steam.");
            const DWORD me = CurrentSessionId();
            const bool here = std::find(rep->steamSessions.begin(), rep->steamSessions.end(), (int32_t)me) != rep->steamSessions.end();
            if (here) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Close Steam on this desktop")) CloseLocalSteam();
                ImGui::SetItemTooltip("Asks this desktop's Steam to exit (steam.exe -shutdown). Start it again once it has closed.");
            }
            break;
        }
        default:
            ImGui::TextColored(kBad, "failed: %s", rep->steamError.c_str());
            break;
        }
        ImGui::TextUnformatted("Running in");
        ImGui::SameLine(ImGui::GetFontSize() * 7);
        if (rep->steamState == DriverReport::SteamOff) {
            ImGui::TextColored(kDim, "-");
        } else if (rep->steamSessions.empty()) {
            ImGui::TextColored(kDim, "no seat");
        } else {
            std::string where;
            for (int32_t s : rep->steamSessions) where += (where.empty() ? "" : ", ") + sessionName(s);
            ImGui::TextUnformatted(where.c_str());
        }
    }

    ImGui::Spacing();
    ImGui::TextWrapped("Each seat's Steam must sign in to a different Steam account. Steam's servers allow one online "
                       "session per account: signing in to the same account in a second seat signs the first one out "
                       "(\"Session Replaced\"), and it goes offline.");
    ImGui::TextWrapped("Start Steam after switching Splitseat on, or close any Steam that was already running, so each "
                       "seat gets its own (the status above says when that is needed).");
    ImGui::TextWrapped("All seats use the same Steam folder and game library. Playing the same game in two seats is fine, "
                       "but avoid downloading or updating a game from two seats at once.");
    ImGui::TextWrapped("Controllers: assign each seat's gamepad to that seat (Devices), so each Steam only sees its own.");
    DrawSoundBlockers();
    ImGui::End();
}

namespace {
std::string Base64(const std::string& bytes)
{
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const uint32_t v = (uint8_t)bytes[i] << 16 | (uint8_t)bytes[i + 1] << 8 | (uint8_t)bytes[i + 2];
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += t[v & 63];
    }
    if (i + 1 == bytes.size()) {
        const uint32_t v = (uint8_t)bytes[i] << 16;
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += "==";
    } else if (i + 2 == bytes.size()) {
        const uint32_t v = (uint8_t)bytes[i] << 16 | (uint8_t)bytes[i + 1] << 8;
        out += t[v >> 18]; out += t[(v >> 12) & 63]; out += t[(v >> 6) & 63]; out += '=';
    }
    return out;
}
} // namespace

// Services that keep a seat's sound from starting (the service finds them: they take Windows'
// session notifications but never answer, so Remote Desktop's sound redirector never hears that a
// seat connected). Seen: the NVIDIA App's overlay (NVIDIA FrameView SDK service, FvSvc).
void App::DrawSoundBlockers()
{
    ImGui::Spacing();
    ImGui::SeparatorText("Seat sound");
    const DriverReport* rep = service_.Connected() && service_.hasDriverReport ? &service_.driverReport : nullptr;
    ImGui::PushTextWrapPos(0.0f);
    if (!rep) {
        ImGui::TextColored(kDim, "Not connected to the service.");
    } else if (rep->audioBlockers.empty()) {
        if (!IsOn()) ImGui::TextColored(kDim, "Splitseat is off.");
        else if (rep->seatsWithoutSound.empty()) ImGui::TextColored(kGood, "Every signed-in seat has its sound.");
        else ImGui::TextColored(kWarn, "A seat has no sound yet; looking for a Windows service that blocks it...");
        ImGui::TextColored(kDim, "Some services keep seats' sound from starting, such as the NVIDIA App's performance overlay "
                                 "(NVIDIA FrameView SDK service). When one does, the fix shows here.");
    } else {
        std::string who;
        for (uint8_t s : rep->seatsWithoutSound)
            if (s < seatCount_) who += (who.empty() ? "" : ", ") + seats_[s].name;
        ImGui::TextColored(kBad, "No sound in %s: a Windows service is blocking it.", who.empty() ? "a seat" : who.c_str());
        ImGui::TextUnformatted("These services take Windows' session notifications but never answer, which holds them up for "
                               "Remote Desktop's sound redirector, so it never opens the seats' sound:");
        std::string cmds = "# Elevated PowerShell: stop the services and keep them from starting again\n";
        std::string undo;
        for (auto& b : rep->audioBlockers) {
            ImGui::BulletText("%s", b.c_str());
            const size_t l = b.rfind('('), r = b.rfind(')');
            if (l == std::string::npos || r == std::string::npos || r < l + 2) continue;
            const std::string name = b.substr(l + 1, r - l - 1);
            // Not through the Service Control Manager (sc.exe, Stop-Service, WMI): it waits on the very
            // service that does not answer, so those hang. The registry and the process list do not.
            const std::string key = "'HKLM:\\SYSTEM\\CurrentControlSet\\Services\\" + name + "'";
            cmds += "Set-ItemProperty " + key + " -Name Start -Value 4   # disabled\n"
                    "$exe = [Environment]::ExpandEnvironmentVariables(((Get-ItemProperty " + key +
                    ").ImagePath -replace '^\"([^\"]+)\".*$','$1' -replace '^(\\S+?\\.exe).*$','$1'))\n"
                    "if ($exe -notmatch 'svchost') { Get-Process | Where-Object { $_.Path -eq $exe } | Stop-Process -Force }\n";
            undo += (undo.empty() ? "" : "; ") + std::string("Set-ItemProperty ") + key + " -Name Start -Value 2";
        }
        ImGui::InputTextMultiline("##blockcmds", cmds.data(), cmds.size() + 1,
                                  ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * (float)(2 + 3 * rep->audioBlockers.size())), ImGuiInputTextFlags_ReadOnly);
        if (ImGui::Button("Copy commands")) ImGui::SetClipboardText(cmds.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Run them as administrator")) {
            // PowerShell -EncodedCommand: UTF-16LE in base64, so no quoting can go wrong.
            std::string utf16;
            const std::wstring w = Wide(cmds + "Write-Host 'Done. Turn Splitseat off and on.'; Start-Sleep 4");
            for (wchar_t ch : w) { utf16 += (char)(ch & 0xFF); utf16 += (char)(ch >> 8); }
            const std::wstring args = L"-NoProfile -ExecutionPolicy Bypass -EncodedCommand " + Wide(Base64(utf16));
            ShellExecuteW(hwnd_, L"runas", L"powershell.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        }
        ImGui::SetItemTooltip("Opens PowerShell as administrator (Windows asks first) and runs the commands above.");
        ImGui::TextColored(kDim, "Then turn Splitseat off and on. To let them start again later: %s", undo.c_str());
    }
    ImGui::PopTextWrapPos();
}

// This desktop's Steam: ask it to exit with Steam's own command line, found through the path
// Steam records for the signed-in user.
void App::CloseLocalSteam()
{
    // From an elevated Multiseat, "steam.exe -shutdown" would run elevated too, and Steam treats an
    // elevated copy as a new Steam that takes over (VM-tested), instead of closing.
    HANDLE token = nullptr;
    TOKEN_ELEVATION elevation{};
    DWORD n = 0;
    const bool elevated = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) &&
                          GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &n) && elevation.TokenIsElevated;
    if (token) CloseHandle(token);
    if (elevated) {
        MessageBoxW(hwnd_, L"Splitseat is running as administrator, so it cannot ask your Steam to close. Close Steam from its icon "
                           L"in the taskbar's notification area (right-click, Exit), then start it again.",
                    L"Splitseat", MB_ICONINFORMATION);
        return;
    }
    wchar_t exe[MAX_PATH] = {};
    DWORD size = sizeof(exe);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe", RRF_RT_REG_SZ, nullptr, exe, &size) != ERROR_SUCCESS || !exe[0]) {
        MessageBoxW(hwnd_, L"Could not find Steam. Close it from its icon in the taskbar's notification area instead.", L"Splitseat",
                    MB_ICONWARNING);
        return;
    }
    ShellExecuteW(hwnd_, nullptr, exe, L"-shutdown", nullptr, SW_SHOWNORMAL);
}
