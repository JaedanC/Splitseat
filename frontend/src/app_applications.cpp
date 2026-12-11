// Applications window: programs that need Multiseat's help to run once per seat. For now Steam
// (service/src/steam_guard.h has the details).
#include "app.h"
#include "ui_common.h"

#include <imgui_internal.h> // FindWindowByName / DockId for first-use docking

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
                          "other session (through an event every account can signal). While Multiseat is on, the service\n"
                          "closes that event to other accounts, so each seat's Steam leaves the others running.\n"
                          "Steam itself is not modified. Off: Steam behaves as without Multiseat.");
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
        case DriverReport::SteamGuarded:
            ImGui::TextColored(kGood, "on: the Steam of %s cannot be shut down by another seat's Steam", rep->steamOwner.c_str());
            break;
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
    ImGui::TextWrapped("All seats use the same Steam folder and game library. Playing the same game in two seats is fine, "
                       "but avoid downloading or updating a game from two seats at once.");
    ImGui::TextWrapped("Controllers: assign each seat's gamepad to that seat (Devices), so each Steam only sees its own.");
    ImGui::End();
}
