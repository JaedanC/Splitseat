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
    // Existing layouts predate this window: on first use, dock it next to Displays.
    if (ImGuiWindow* neighbour = ImGui::FindWindowByName("Displays"); neighbour && neighbour->DockId)
        ImGui::SetNextWindowDockID(neighbour->DockId, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Applications")) { ImGui::End(); return; }

    ImGui::SeparatorText("Steam");
    ImGui::Checkbox("Let each seat run its own Steam", &steamPerSeat_);
    ImGui::SetItemTooltip("Steam allows one Steam per PC: starting it in one Windows session shuts down the Steam of every\n"
                          "other session (through one machine-wide event). While Multiseat is on, the service gives every\n"
                          "account its own copy of that event, so each seat's Steam, and the games in that seat, see only\n"
                          "that seat's Steam. Steam itself is not modified. Off: Steam behaves as without Multiseat.");
    ImGui::TextColored(kDim, "Saved with the config; Multiseat uses it as soon as the config is applied (switching on applies it).");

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
            ImGui::TextColored(kDim, IsOn() ? (steamPerSeat_ ? "off (apply the config to turn it on)" : "off") : "Multiseat is off");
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
            ImGui::SetItemTooltip("That Steam started before Multiseat was on, so it holds Steam's machine-wide event, and other\n"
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
    ImGui::TextWrapped("Start Steam after switching Multiseat on, or close any Steam that was already running, so each "
                       "seat gets its own (the status above says when that is needed).");
    ImGui::TextWrapped("All seats use the same Steam folder and game library. Playing the same game in two seats is fine, "
                       "but avoid downloading or updating a game from two seats at once.");
    ImGui::TextWrapped("Controllers: assign each seat's gamepad to that seat (Devices), so each Steam only sees its own.");
    ImGui::End();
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
        MessageBoxW(hwnd_, L"Multiseat is running as administrator, so it cannot ask your Steam to close. Close Steam from its icon "
                           L"in the taskbar's notification area (right-click, Exit), then start it again.",
                    L"Multiseat", MB_ICONINFORMATION);
        return;
    }
    wchar_t exe[MAX_PATH] = {};
    DWORD size = sizeof(exe);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamExe", RRF_RT_REG_SZ, nullptr, exe, &size) != ERROR_SUCCESS || !exe[0]) {
        MessageBoxW(hwnd_, L"Could not find Steam. Close it from its icon in the taskbar's notification area instead.", L"Multiseat",
                    MB_ICONWARNING);
        return;
    }
    ShellExecuteW(hwnd_, nullptr, exe, L"-shutdown", nullptr, SW_SHOWNORMAL);
}
