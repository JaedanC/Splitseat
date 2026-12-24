#include "app.h"
#include "audio_probe.h"
#include "rawinput.h"
#include "ui_common.h"

#include <imgui_internal.h> // DockBuilder API
#include <algorithm>
#include <cstdio>
#include <set>

using multiseat::IdentityPolicy;
using multiseat::SharingMode;

using namespace ui;


// ============================================================== lifecycle

void App::Init(HWND hwnd, ID3D11Device* device, ID3D11DeviceContext* context)
{
    hwnd_ = hwnd;
    d3dDevice_ = device;
    d3dContext_ = context;
    ResetSeats();
    RegisterSettingsHandler(); // before the first NewFrame reads the ini
    g_rawInput.Register(hwnd);
    RefreshDevices();
    RefreshSystem();
    savedText_ = SerializeConfig();
    UpdateTitle();
}

void App::RefreshSystem()
{
    sessions_ = EnumerateSessions();
    ips_ = EnumerateIPv4Addresses();
    adapters_ = EnumerateAdapters();
    hyperV_ = QueryHyperV();
    sockets_ = EnumerateListeningSockets();
    EnumerateObjectDirectory(L"\\BaseNamedObjects", globalObjects_, globalObjectsErr_);
    EnumerateObjectDirectory(L"\\Sessions\\" + std::to_wstring(CurrentSessionId()) + L"\\BaseNamedObjects",
                             sessionObjects_, sessionObjectsErr_);
}

void App::Frame()
{
    const double now = ImGui::GetTime();
    service_.Poll(now);
    if (now >= nextSystemRefresh_) {
        sessions_ = EnumerateSessions();
        nextSystemRefresh_ = now + 3.0;
    }
    if (!startupDone_) { startupDone_ = true; StartupLoad(); }
    if (devicesChanged_ && now - devicesChangedAt_ > 0.75) { devicesChanged_ = false; RefreshDevices(); }
    if (now >= nextDirtyCheck_) {
        nextDirtyCheck_ = now + 0.5;
        const bool d = SerializeConfig() != savedText_;
        if (d != dirty_) { dirty_ = d; UpdateTitle(); }
    }
    UpdatePairing();
    UpdateActivity(now);

    DrawMenuBar();
    DrawShell();
    DrawShortcutsPopup();
    DrawViewsToast();
    UpdateHotkeys();
    notice_.Update(IsOn() && (service_.Connected() || (compositor_ && compositor_->Connected())), ViewsHidden(), hotkeyViews_, now,
                   [this] { if (ViewsHidden()) ToggleViews(); });
    UpdateViewNotices(now);
    AutoApplyConfig(now);
    PollCompositor();
    // Only the page shown submits its windows: the others stay docked in their pages' hidden
    // dockspaces (a window submitted into a dockspace that was never shown would float).
    switch (page_) {
    case kPageRoom: DrawRoom(); DrawDeviceWindow(); break;
    case kPageScreens: DrawDisplays(); break;
    case kPageNetwork: DrawNetwork(); break;
    case kPageApps: DrawApplications(); break;
    case kPageAbout: DrawAbout(); break;
    default:
        DrawDeviceTree();
        DrawInspector();
        DrawSeatDropTargets();
        DrawVirtualInput();
        DrawInputMonitor();
        DrawDrivers();
        DrawSessions();
        DrawObjects();
        break;
    }
    DrawConfigReport();
    DrawMonitorIdentify();
    if (showDemo_) ImGui::ShowDemoWindow(&showDemo_);
}

// ============================================================== model

void App::UpdatePairing()
{
    if (pairingSeat_ < 0) {
        g_rawInput.pressPending = false;
        return;
    }
    if (!g_rawInput.pressPending) return;
    g_rawInput.pressPending = false;
    if (ImGui::GetTime() - pairingStart_ < 0.25) return; // ignore the click that started pairing

    const std::string id = g_rawInput.lastPressInstanceId;
    int idx = tree_.Find(id);
    if (idx < 0) { RefreshDevices(); idx = tree_.Find(id); }
    const std::string target = idx >= 0 ? tree_.nodes[PhysicalRoot(idx)].instanceId : id;
    Assign(target, pairingSeat_);
    pairingResult_ = DeviceLabel(target) + " -> " + seats_[pairingSeat_].name;
    selected_ = target;
    pairingSeat_ = -1;
}

// ============================================================== views

void App::DrawMenuBar()
{
    if (!ImGui::BeginMainMenuBar()) return;
    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("New config", "Ctrl+N") && ConfirmClose()) NewConfig();
        if (ImGui::MenuItem("Open config...", "Ctrl+O")) OpenDialog();
        if (ImGui::MenuItem("Save", "Ctrl+S")) { if (configPath_.empty()) SaveAs(); else SaveConfig(configPath_); }
        if (ImGui::MenuItem("Save as...", "Ctrl+Shift+S")) SaveAs();
        if (ImGui::MenuItem("Auto-load last config on startup", nullptr, &autoLoad_)) ImGui::MarkIniSettingsDirty();
        if (!configPath_.empty()) ImGui::TextDisabled("Current: %s", configPath_.c_str());
        ImGui::Separator();
        if (ImGui::MenuItem("Refresh devices", "F5")) RefreshDevices();
        if (ImGui::MenuItem("Refresh system probes")) RefreshSystem();
        ImGui::Separator();
        if (ImGui::MenuItem("Exit")) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Keep this window above seat screens", nullptr, &keepAbove_)) {
            editorSent_ = (HWND)-1; // re-sent to the compositor
            ImGui::MarkIniSettingsDirty();
        }
        ImGui::SetItemTooltip("While seat screens are shown, this window stays on top of them, so a seat screen\n"
                              "can never cover it. Off: it stacks like any other window.");
        if (ImGui::MenuItem("Identify monitors")) IdentifyMonitors();
        if (ImGui::MenuItem("Reset layout")) resetLayout_ = true;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Options")) {
        if (ImGui::MenuItem("Shortcuts...")) openShortcuts_ = true;
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        ImGui::SliderInt("Seat sound delay", &audioLatencyMs_, 60, 1000, "%d ms", ImGuiSliderFlags_AlwaysClamp);
        ImGui::SetItemTooltip("The most sound Splitseat keeps queued for a seat's output; anything later is skipped, so the\n"
                              "seat's sound stays this close to live. Windows sends a seat's sound in blocks of about 186 ms,\n"
                              "so below about 200 ms it turns choppy. Lower = less lag (games), higher = smoother.");
        if (ImGui::MenuItem("Show missing devices when loading a config", nullptr, &showLoadReport_)) ImGui::MarkIniSettingsDirty();
        if (ImGui::BeginMenu("Frame rate")) {
            static const int kRates[] = { 30, 60, 120, 0 };
            for (int r : kRates) {
                char label[48];
                if (r) snprintf(label, sizeof(label), "At most %d a second", r);
                else snprintf(label, sizeof(label), "Match the monitor (vsync)");
                if (ImGui::MenuItem(label, nullptr, frameLimit_ == r)) { frameLimit_ = r; ImGui::MarkIniSettingsDirty(); }
            }
            ImGui::EndMenu();
        }
        ImGui::SetItemTooltip("How often this window redraws. Lower saves GPU and battery; matching the monitor is smoothest\n"
                              "(240 frames a second on a 240 Hz monitor). Seat screens are not affected: the compositor\n"
                              "draws those.");
        ImGui::SetItemTooltip("After opening a config: which assigned devices are not plugged in (and any re-matched by port).");
        ImGui::Separator();
        ImGui::MenuItem("Sign seats in together", nullptr, &signInTogether_);
        ImGui::SetItemTooltip("Windows only lets a seat sign in while nobody else is active, so the Desktop is\n"
                              "disconnected for a moment (a blink) while each seat signs in.\n"
                              "On: every seat signs in during one blink. Off: one blink per seat.");
        ImGui::MenuItem("Keep seats signed in when stopped", nullptr, &keepSignedIn_);
        ImGui::SetItemTooltip("Turning Splitseat off disconnects the seat sessions instead of signing them out.\n"
                              "The next start only reconnects them, with no blink, and seats come back as they were.\n"
                              "While off, they keep running (and using memory), and games left running in them\n"
                              "may still read controllers. Restarting Windows signs them out.");
        const bool off = service_.Connected() && service_.active == 0;
        if (ImGui::MenuItem("Sign seats out now", nullptr, false, off)) service_.SendSignOutSeats();
        ImGui::SetItemTooltip(off ? "Signs every seat session out (closing whatever runs in them)."
                                  : "Turn Splitseat off first.");
        ImGui::Separator();
        if (ImGui::MenuItem("Clear all assignments")) { assigned_.clear(); records_.clear(); deskOf_.clear(); }
        ImGui::EndMenu();
    }
    DrawServiceMenu();
    if (ImGui::IsKeyPressed(ImGuiKey_F5)) RefreshDevices();
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_N) && ConfirmClose()) NewConfig();
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O)) OpenDialog();
    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_S)) SaveAs();
    else if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_S)) { if (configPath_.empty()) SaveAs(); else SaveConfig(configPath_); }

    // Right side: service + session status
    char status[256];
    // This window's own frame rate (at most 60): makes a slow-down visible and measurable.
    snprintf(status, sizeof(status), "UI %.0f fps   |   Session %lu   |   %s", ImGui::GetIO().Framerate, CurrentSessionId(), ServiceStatusText().c_str());
    float w = ImGui::CalcTextSize(status).x + 20;
    ImGui::SameLine(ImGui::GetWindowWidth() - w);
    const ImVec4 statusColor = !service_.Connected() ? kDim : ServiceInSync() ? kGood : kWarn;
    ImGui::TextColored(statusColor, "%s", status);
    if (ImGui::IsItemHovered() && service_.Connected() && !ServiceInSync())
        ImGui::SetTooltip("The service's active config differs from this one. Use the Service menu to apply or load.");
    if (!service_.lastError.empty() && ImGui::GetTime() - service_.lastErrorAt < 8.0 && service_.lastErrorAt >= service_.lastAckAt) {
        ImGui::SameLine(ImGui::GetWindowWidth() - w - ImGui::CalcTextSize(service_.lastError.c_str()).x - 40);
        ImGui::TextColored(kBad, "%s", service_.lastError.c_str());
    } else if (!service_.lastAck.empty() && ImGui::GetTime() - service_.lastAckAt < 6.0) {
        ImGui::SameLine(ImGui::GetWindowWidth() - w - ImGui::CalcTextSize(service_.lastAck.c_str()).x - 40);
        ImGui::TextColored(kGood, "%s", service_.lastAck.c_str());
    }
    ImGui::EndMainMenuBar();
}

static bool SameUser(const std::string& a, const std::string& b)
{
    auto user = [](const std::string& s) { const size_t k = s.find_last_of('\\'); return k == std::string::npos ? s : s.substr(k + 1); };
    return EqualsI(user(a), user(b));
}

// Seats 2-4: which account the seat signs in as, and its stored password.
void App::DrawSeatAccount(Seat& seat, int s)
{
    const bool svc = service_.Connected() && service_.hasSeatAccounts;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Account");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##account", seat.account.empty() ? "(none)" : seat.account.c_str())) {
        for (auto& a : service_.localAccounts)
            if (ImGui::Selectable(a.name.c_str(), SameUser(a.name, seat.account))) seat.account = a.name;
        if (!svc) ImGui::TextDisabled("The Splitseat service is not running,\nso the PC's accounts cannot be listed.");
        ImGui::Separator();
        if (ImGui::Selectable("New account...")) { newAccountSeat_ = s; openNewAccountPopup_ = true; }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("The Windows account this seat signs in as. Each seat needs its own account\n"
                          "(not the one you use on this PC): it gets its own desktop, files and game logins.");
    if (!svc) {
        ImGui::TextColored(kDim, "Start the Splitseat service to check the account and store its password.");
        return;
    }
    if (!service_.accountsProblem.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(kWarn, "Seat accounts and passwords can't be set here: %s.", service_.accountsProblem.c_str());
        ImGui::PopTextWrapPos();
        return;
    }
    const LocalAccount* acct = nullptr;
    for (auto& a : service_.localAccounts)
        if (SameUser(a.name, seat.account)) acct = &a;
    if (seat.account.empty()) {
        ImGui::TextColored(kWarn, "Pick an account for this seat, or create one.");
        return;
    }
    if (!acct) {
        ImGui::TextColored(kWarn, "There is no account called %s on this PC.", seat.account.c_str());
        if (ImGui::SmallButton("Create it...")) {
            newAccountSeat_ = s;
            openNewAccountPopup_ = true;
            snprintf(nameBuf_, sizeof(nameBuf_), "%s", seat.account.c_str());
        }
        return;
    }
    const bool stored = service_.passwordStored[s];
    const std::string& storedFor = service_.passwordAccount[s];
    const bool ok = stored && (storedFor.empty() || SameUser(storedFor, seat.account));
    if (ok) ImGui::TextColored(kGood, "Password stored");
    else if (stored) ImGui::TextColored(kWarn, "The stored password is for %s", storedFor.c_str());
    else ImGui::TextColored(kWarn, "No password stored");
    ImGui::SameLine();
    if (ImGui::SmallButton(ok ? "Change..." : "Set password...")) { passwordSeat_ = s; openPasswordPopup_ = true; }
    if (!ok) ImGui::TextColored(kDim, "Splitseat needs it to sign this seat in by itself.");
    if (!acct->canSignIn) ImGui::TextColored(kDim, "Setting the password also allows %s to sign in to a seat.", acct->name.c_str());
}

void App::DrawAccountPopups()
{
    if (openPasswordPopup_) { ImGui::OpenPopup("Seat password"); openPasswordPopup_ = false; accountPopupError_.clear(); }
    if (openNewAccountPopup_) { ImGui::OpenPopup("New seat account"); openNewAccountPopup_ = false; accountPopupError_.clear(); }
    auto wipe = [&] { SecureZeroMemory(pwBuf_, sizeof(pwBuf_)); SecureZeroMemory(pw2Buf_, sizeof(pw2Buf_)); };
    const char* privacy = "Windows checks the password first. Splitseat then keeps it as a Windows secret only the\n"
                          "system can read, and uses it only to sign this seat in. It is never shown or put in a config file.";

    if (ImGui::BeginPopupModal("Seat password", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const int s = std::clamp(passwordSeat_, 1, multiseat::kMaxSeats - 1);
        const std::string account = seats_[s].account;
        ImGui::Text("Password of %s (%s)", account.c_str(), seats_[s].name.c_str());
        ImGui::TextColored(kDim, "%s", privacy);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(260);
        const bool enter = ImGui::InputText("Password", pwBuf_, sizeof(pwBuf_), ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button("Store") || enter) {
            if (!pwBuf_[0]) accountPopupError_ = "Type the password first.";
            else {
                service_.SendSeatPassword(s, account, pwBuf_);
                wipe();
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (service_.passwordStored[s] && ImGui::Button("Forget the stored one")) { service_.SendSeatPassword(s, account, ""); wipe(); ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) { wipe(); ImGui::CloseCurrentPopup(); }
        if (!accountPopupError_.empty()) ImGui::TextColored(kBad, "%s", accountPopupError_.c_str());
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopupModal("New seat account", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const int s = std::clamp(newAccountSeat_, 1, multiseat::kMaxSeats - 1);
        ImGui::Text("A new local Windows account for %s", seats_[s].name.c_str());
        ImGui::TextColored(kDim, "A normal (not administrator) account, allowed to sign in to a seat. Needs an\n"
                                 "administrator: this program elevated, or signed in here as one.");
        ImGui::TextColored(kDim, "%s", privacy);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(260);
        ImGui::InputText("Name", nameBuf_, sizeof(nameBuf_));
        ImGui::SetNextItemWidth(260);
        ImGui::InputText("Password", pwBuf_, sizeof(pwBuf_), ImGuiInputTextFlags_Password);
        ImGui::SetNextItemWidth(260);
        const bool enter = ImGui::InputText("Password again", pw2Buf_, sizeof(pw2Buf_), ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button("Create") || enter) {
            if (!nameBuf_[0]) accountPopupError_ = "Give the account a name.";
            else if (!pwBuf_[0]) accountPopupError_ = "A seat's account needs a password.";
            else if (strcmp(pwBuf_, pw2Buf_) != 0) accountPopupError_ = "The two passwords are different.";
            else if (!service_.Connected()) accountPopupError_ = "The Splitseat service is not running.";
            else {
                service_.SendCreateAccount(s, nameBuf_, pwBuf_);
                seats_[s].account = nameBuf_;
                wipe();
                nameBuf_[0] = 0;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape)) { wipe(); ImGui::CloseCurrentPopup(); }
        if (!accountPopupError_.empty()) ImGui::TextColored(kBad, "%s", accountPopupError_.c_str());
        ImGui::EndPopup();
    }
}

namespace {
// After a slider: right-click or double-click puts it back to 'def'. Clearing the active item
// stops a double-click's second press from dragging the value straight back to the mouse.
void ResetOnClick(int& v, int def)
{
    if (!ImGui::IsItemHovered()) return;
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        v = def;
        if (ImGui::IsItemActive()) ImGui::ClearActiveID();
    }
}
} // namespace

void App::DrawSeatSound(int s)
{
    // One row: where the seat's sound plays. A seat with seat audio (service/src/seat_audio.h)
    // has its own sound device, which Splitseat plays on an output of a sound device assigned to
    // the seat; the Desktop, and a seat with no sound device, play on Windows' default output (one
    // setting for the whole PC).
    Seat& seat = seats_[s];
    if (ImGui::GetTime() >= nextOutputCheck_) {
        nextOutputCheck_ = ImGui::GetTime() + 2.0;
        defaultOutput_ = audio::DefaultOutputName();
    }
    const multiseat::DriverReport::SeatAudioStatus* own = nullptr;
    bool noSound = false;
    if (service_.Connected() && service_.hasDriverReport) {
        for (auto& a : service_.driverReport.seatAudio)
            if (a.seat == s && (!own || a.state == "playing")) own = &a; // the lossless channel and the lossy one
        for (uint8_t n : service_.driverReport.seatsWithoutSound) noSound |= n == s;
    }
    const bool playing = own && own->state == "playing";
    RowIcon(RowIconKind::Sound, ImGui::GetColorU32(playing ? kGood : kDim));
    const std::string windowsDefault = defaultOutput_.empty() ? "no output device" : defaultOutput_;

    // The outputs of the sound devices given to this seat, then those of speakers other seats
    // share with it (Mix), which it plays on only if it has none of its own (or chose one).
    std::vector<std::pair<std::string, std::string>> outs; // endpoint instance ID, name
    bool onShared = false; // it has a shared output: show its volume and balance there
    if (s > 0) {
        for (auto& [id, owner] : assigned_) {
            if (owner != s) continue;
            const int idx = tree_.Find(id);
            if (idx >= 0)
                for (int e : RenderEndpoints(idx)) {
                    const Feed f = EffectiveFeed(e);
                    if (f.owner != s) continue;
                    outs.push_back({ tree_.nodes[e].instanceId, tree_.nodes[e].name });
                    onShared |= f.mode == multiseat::SharingMode::Mix && (f.seats & ~(1ull << s)) != 0;
                }
        }
        for (auto& [id, owner] : assigned_) {
            if (owner == s) continue;
            const int idx = tree_.Find(id);
            if (idx >= 0)
                for (int e : RenderEndpoints(idx)) {
                    const Feed f = EffectiveFeed(e);
                    if (f.mode != multiseat::SharingMode::Mix || !f.Feeds(s) || f.owner == s) continue;
                    outs.push_back({ tree_.nodes[e].instanceId, tree_.nodes[e].name + " (shared with " + seats_[f.owner].name + ")" });
                    onShared = true;
                }
        }
    }

    std::string playsOn;            // the endpoint this seat plays on ("" = Windows' default output)
    std::string playsOnName = windowsDefault;
    if (s == 0) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kDim, "%s", windowsDefault.c_str());
        ImGui::SetItemTooltip("The Desktop plays on Windows' default output device.");
    } else if (outs.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kDim, "Drag a sound device here");
        ImGui::SetItemTooltip("Until then %s plays on Windows' default output (%s), which is one setting for the\n"
                              "whole PC: changing it in any seat changes it for every seat.", seat.name.c_str(), windowsDefault.c_str());
    } else {
        std::string chosen;
        for (auto& [inst, name] : outs)
            if (EqualsI(inst, seat.audioOutput)) chosen = name;
        // What it says: the output chosen, else the only one, else the one playing now.
        std::string label = !chosen.empty() ? chosen : outs.size() == 1 ? outs[0].second
                          : own && !own->output.empty() ? own->output : outs[0].second;
        if (!seat.audioOutput.empty() && chosen.empty()) label = "Chosen output unplugged: " + label;
        playsOn = outs[0].first;
        playsOnName = outs[0].second;
        for (auto& [inst, name] : outs)
            if (!chosen.empty() ? EqualsI(inst, seat.audioOutput)
                                : outs.size() > 1 && own && !own->output.empty() && name.rfind(own->output, 0) == 0) {
                playsOn = inst;
                playsOnName = name;
                break;
            }
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##soundout", label.c_str())) {
            if (outs.size() > 1 || !seat.audioOutput.empty())
                if (ImGui::Selectable("Automatic: headphones first, then speakers", seat.audioOutput.empty())) seat.audioOutput.clear();
            for (auto& [inst, name] : outs)
                if (ImGui::Selectable(name.c_str(), EqualsI(inst, seat.audioOutput))) seat.audioOutput = ToUpper(inst);
            ImGui::EndCombo();
        }
        if (ImGui::BeginItemTooltip()) {
            ImGui::TextUnformatted("Which output this seat's sound plays on: one of the sound devices given to it.");
            if (own) {
                ImGui::Text("Now: %s%s%s", own->state.c_str(), own->format.empty() ? "" : ", ", own->format.c_str());
                if (playing) ImGui::Text("Delay now: about %u ms (Options > Seat sound delay: %d ms)", own->queuedMs, audioLatencyMs_);
                if (own->droppedMs) ImGui::Text("Skipped to stay within the delay: %u ms in total", own->droppedMs);
            }
            ImGui::EndTooltip();
        }
        // Speakers shared with other seats (Mix): this seat's volume and balance on them, which
        // scale its sound before the device's own volume (below).
        if (onShared) {
            const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            ImGui::SetNextItemWidth(half);
            ImGui::SliderInt("##mixvol", &seat.mixVolume, 0, 100, "Seat volume %d%%");
            ResetOnClick(seat.mixVolume, 100);
            ImGui::SetItemTooltip("%s's own volume on speakers it shares with other seats: it scales only %s's sound,\n"
                                  "before the device's volume below (Seat 50%% on a device at 80%% plays at 40%%).\n"
                                  "Right-click or double-click: 100%%.", seat.name.c_str(), seat.name.c_str());
            ImGui::SameLine();
            ImGui::SetNextItemWidth(-FLT_MIN);
            char fmt[48];
            if (seat.mixPan == 0) snprintf(fmt, sizeof(fmt), "Balance: both");
            else snprintf(fmt, sizeof(fmt), "Balance: %d%%%% %s", std::abs(seat.mixPan), seat.mixPan < 0 ? "left" : "right");
            ImGui::SliderInt("##mixpan", &seat.mixPan, -100, 100, fmt);
            ResetOnClick(seat.mixPan, 0);
            ImGui::SetItemTooltip("Which speaker %s's sound comes from when it shares speakers: all the way left, both, or all the\n"
                                  "way right (e.g. one seat left, the other right). Right-click or double-click: both.", seat.name.c_str());
        }
    }

    // The device's own volume (Windows' volume for that output): one setting for everything that
    // plays on it, so every seat sharing the device shows and moves the same slider.
    {
        bool muted = false;
        const float level = audio::OutputVolume(playsOn, &muted);
        if (level >= 0) {
            int pct = (int)std::lround(level * 100.0f);
            char fmt[64];
            snprintf(fmt, sizeof(fmt), muted ? "Device volume: muted" : "Device volume %%d%%%%");
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::PushID(s);
            if (ImGui::SliderInt("##devvol", &pct, 0, 100, fmt)) audio::SetOutputVolume(playsOn, pct / 100.0f);
            if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) audio::SetOutputMute(playsOn, !muted);
            ImGui::PopID();
            ImGui::SetItemTooltip("Windows' volume for %s: one setting for everything that plays on it, so it moves\n"
                                  "for every seat that shares it.%s Right-click: mute or unmute.", playsOnName.c_str(),
                                  onShared ? "\nWhat you hear from this seat: its seat volume times this." : "");
        }
    }

    // Only when something is wrong.
    if (!own && noSound && s > 0) {
        const auto& blockers = service_.driverReport.audioBlockers;
        ImGui::TextColored(kBad, "No sound%s", blockers.empty() ? "" : ": a Windows service is blocking it");
        const bool clicked = ImGui::IsItemClicked();
        if (!blockers.empty()) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Fix...") || clicked) page_ = kPageApps;
        }
        if (ImGui::BeginItemTooltip()) {
            ImGui::TextUnformatted("This seat is signed in but Windows never opened its sound channel: Remote Desktop's\n"
                                   "redirector (UmRdpService) did not hear that the seat connected.");
            if (!blockers.empty()) {
                ImGui::Separator();
                ImGui::TextUnformatted("These services accept Windows' session notifications but do not answer, which holds\n"
                                       "the notifications up for the redirector:");
                for (auto& b : blockers) ImGui::BulletText("%s", b.c_str());
                ImGui::TextUnformatted("Fix: the Apps page has the commands to stop and disable it (click).");
            } else {
                ImGui::TextColored(kDim, "Looking for a service that blocks it...");
            }
            ImGui::EndTooltip();
        }
    } else if (own && !own->error.empty()) {
        ImGui::TextColored(kWarn, "Sound: %s", own->error.c_str());
    }
}

void App::DrawInputMonitor()
{
    if (!ImGui::Begin("Input Monitor")) { ImGui::End(); return; }
    const double now = ImGui::GetTime();
    ImGui::TextColored(kDim, "Raw Input (RIDEV_INPUTSINK) in this session. Each row is one physical device stack.");
    if (ImGui::BeginTable("raw", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable,
                          ImVec2(0, ImGui::GetContentRegionAvail().y * 0.5f))) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 12);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 70);
        ImGui::TableSetupColumn("Device", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Events", ImGuiTableColumnFlags_WidthFixed, 60);
        ImGui::TableSetupColumn("Last event", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (auto& [h, st] : g_rawInput.devices) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            // Activity light fades over half a second.
            float a = (float)std::max(0.0, 1.0 - (now - st.lastEventTime) * 2.0);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + 6, p.y + ImGui::GetTextLineHeight() * 0.5f), 4,
                                                        ImGui::GetColorU32(ImVec4(0.3f, 1.0f, 0.3f, 0.15f + 0.85f * a)));
            ImGui::TableNextColumn(); ImGui::TextUnformatted(st.type.c_str());
            ImGui::TableNextColumn();
            int idx = tree_.Find(st.instanceId);
            int seat = idx >= 0 ? EffectiveSeat(idx) : -1;
            if (seat >= 0) SeatChip(seats_[seat].color);
            ImGui::TextUnformatted(idx >= 0 ? tree_.nodes[idx].name.c_str() : st.instanceId.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", st.instanceId.c_str());
            if (ImGui::IsItemClicked() && idx >= 0) selected_ = tree_.nodes[PhysicalRoot(idx)].instanceId;
            ImGui::TableNextColumn(); ImGui::Text("%llu", (unsigned long long)st.events);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(st.last.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::SeparatorText("Event log");
    ImGui::SameLine();
    if (ImGui::SmallButton("Clear")) g_rawInput.log.clear();
    ImGui::BeginChild("log", ImVec2(0, 0), ImGuiChildFlags_Borders);
    // Only the visible lines are laid out (up to RawInputMonitor::kLogLines are kept).
    ImGuiListClipper clipper;
    clipper.Begin((int)g_rawInput.log.size());
    while (clipper.Step())
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) ImGui::TextUnformatted(g_rawInput.log[(size_t)i].c_str());
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::End();
}

void App::DrawSessions()
{
    if (!ImGui::Begin("Sessions")) { ImGui::End(); return; }
    ImGui::TextColored(kDim, "Windows sessions (WTSEnumerateSessions). Each seat will be one interactive session.");
    const DWORD cur = CurrentSessionId();
    if (ImGui::BeginTable("sess", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 30);
        ImGui::TableSetupColumn("Station");
        ImGui::TableSetupColumn("User");
        ImGui::TableSetupColumn("State");
        ImGui::TableHeadersRow();
        for (auto& s : sessions_) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (s.id == cur) ImGui::TextColored(kSeatColors[0], "%lu*", s.id); else ImGui::Text("%lu", s.id);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(s.station.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(s.user.empty() ? "-" : s.user.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(s.state.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::TextColored(kDim, "* this frontend's session");
    DrawAgentsTable();
    ImGui::End();
}

void App::DrawObjects()
{
    if (!ImGui::Begin("Global Objects")) { ImGui::End(); return; }
    if (ImGui::Button("Refresh")) {
        EnumerateObjectDirectory(L"\\BaseNamedObjects", globalObjects_, globalObjectsErr_);
        EnumerateObjectDirectory(L"\\Sessions\\" + std::to_wstring(CurrentSessionId()) + L"\\BaseNamedObjects", sessionObjects_, sessionObjectsErr_);
    }
    ImGui::SameLine();
    static const char* kTypes[] = { "All", "Mutant", "Event", "Semaphore", "Section", "ALPC Port", "SymbolicLink" };
    ImGui::SetNextItemWidth(110);
    ImGui::Combo("##type", &objectTypeFilter_, kTypes, IM_ARRAYSIZE(kTypes));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##of", "filter by name", objectFilter_, sizeof(objectFilter_));

    // Names present in both namespaces are worth a look: a Global\ single-instance
    // check in one seat will block the same game in every other seat.
    std::set<std::string> sessionNames;
    for (auto& o : sessionObjects_) sessionNames.insert(o.name);

    auto list = [&](const char* id, const std::vector<NamedObject>& objs, const std::string& err, bool global) {
        if (!err.empty()) { ImGui::TextColored(kBad, "%s", err.c_str()); return; }
        if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable)) return;
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 90);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        for (auto& o : objs) {
            if (objectTypeFilter_ && o.type != kTypes[objectTypeFilter_]) continue;
            if (!ContainsI(o.name, objectFilter_)) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (global && sessionNames.count(o.name)) ImGui::TextColored(kSeatColors[1], "%s", o.name.c_str());
            else ImGui::TextUnformatted(o.name.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(o.type.c_str());
        }
        ImGui::EndTable();
    };

    if (ImGui::BeginTabBar("ns")) {
        char t1[64], t2[96];
        snprintf(t1, sizeof(t1), "Global\\ (%zu)###g", globalObjects_.size());
        snprintf(t2, sizeof(t2), "Session %lu Local\\ (%zu)###s", CurrentSessionId(), sessionObjects_.size());
        if (ImGui::BeginTabItem(t1)) {
            ImGui::TextColored(kDim, "\\BaseNamedObjects: shared by every session. Orange = same name also exists in this session.");
            list("global", globalObjects_, globalObjectsErr_, true);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(t2)) {
            ImGui::TextColored(kDim, "Private to this session: isolated per seat for free.");
            list("session", sessionObjects_, sessionObjectsErr_, false);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}
