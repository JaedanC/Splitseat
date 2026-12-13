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

    ImGuiID dockspace = ImGui::DockSpaceOverViewport();
    if (resetLayout_ || ImGui::DockBuilderGetNode(dockspace)->IsLeafNode()) {
        BuildDefaultLayout(dockspace);
        resetLayout_ = false;
    }

    DrawMenuBar();
    DrawShortcutsPopup();
    DrawViewsToast();
    UpdateHotkeys();
    notice_.Update(IsOn() && (service_.Connected() || (compositor_ && compositor_->Connected())), ViewsHidden(), hotkeyViews_, now,
                   [this] { if (ViewsHidden()) ToggleViews(); });
    UpdateViewNotices(now);
    AutoApplyConfig(now);
    DrawSeats();
    DrawDeviceTree();
    DrawInspector();
    DrawAssignedVsSeen();
    DrawInputMonitor();
    DrawDisplays(); // keep each dock group's windows contiguous so a saved tab selection survives reloads
    DrawVirtualInput();
    DrawSessions();
    DrawObjects();
    DrawNetwork();
    DrawApplications();
    DrawDrivers();
    DrawConfigReport();
    DrawMonitorIdentify();
    if (showDemo_) ImGui::ShowDemoWindow(&showDemo_);
}

void App::BuildDefaultLayout(ImGuiID dockspace)
{
    ImGui::DockBuilderRemoveNode(dockspace);
    ImGui::DockBuilderAddNode(dockspace, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(dockspace, ImGui::GetMainViewport()->WorkSize);

    ImGuiID left, rest, right, center, bottom;
    ImGui::DockBuilderSplitNode(dockspace, ImGuiDir_Left, 0.40f, &left, &rest);
    ImGui::DockBuilderSplitNode(rest, ImGuiDir_Right, 0.40f, &right, &center);
    ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.42f, &bottom, &center);
    ImGuiID leftBottom;
    ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.30f, &leftBottom, &left);

    ImGui::DockBuilderDockWindow("Device Tree", left);
    ImGui::DockBuilderDockWindow("Device Inspector", leftBottom);
    ImGui::DockBuilderDockWindow("Seats", center);
    ImGui::DockBuilderDockWindow("Assigned vs Seen", bottom);
    ImGui::DockBuilderDockWindow("Input Monitor", bottom);
    ImGui::DockBuilderDockWindow("Displays", center);
    ImGui::DockBuilderDockWindow("Virtual Input", bottom);
    ImGui::DockBuilderDockWindow("Sessions", right);
    ImGui::DockBuilderDockWindow("Global Objects", right);
    ImGui::DockBuilderDockWindow("Network", right);
    ImGui::DockBuilderDockWindow("Applications", right);
    ImGui::DockBuilderDockWindow("Drivers", right);
    ImGui::DockBuilderFinish(dockspace);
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
        if (ImGui::MenuItem("Identify monitors")) IdentifyMonitors();
        if (ImGui::MenuItem("Reset layout")) resetLayout_ = true;
        ImGui::MenuItem("ImGui demo", nullptr, &showDemo_);
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Seats")) {
        int extra = seatCount_ - 1;
        ImGui::SetNextItemWidth(120);
        if (ImGui::SliderInt("Seats besides the Desktop", &extra, 0, multiseat::kMaxSeats - 1)) seatCount_ = extra + 1;
        ImGui::SetItemTooltip("The Desktop is this PC's own desktop (it is always there). Seats are extra sessions,\n"
                              "each with its own Windows account, shown on the monitors.");
        if (ImGui::MenuItem("Shortcuts...")) openShortcuts_ = true;
        if (ImGui::MenuItem("Clear all assignments")) { assigned_.clear(); records_.clear(); }
        ImGui::EndMenu();
    }
    DrawServiceMenu();
    ImGui::Dummy(ImVec2(ImGui::GetFontSize(), 0));
    DrawPowerSwitch();
    DrawScreensSwitch();
    DrawFocusSwitch();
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
        if (!svc) ImGui::TextDisabled("The Multiseat service is not running,\nso the PC's accounts cannot be listed.");
        ImGui::Separator();
        if (ImGui::Selectable("New account...")) { newAccountSeat_ = s; openNewAccountPopup_ = true; }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("The Windows account this seat signs in as. Each seat needs its own account\n"
                          "(not the one you use on this PC): it gets its own desktop, files and game logins.");
    if (!svc) {
        ImGui::TextColored(kDim, "Start the Multiseat service to check the account and store its password.");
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
    if (!ok) ImGui::TextColored(kDim, "Multiseat needs it to sign this seat in by itself.");
    if (!acct->canSignIn) ImGui::TextColored(kDim, "Setting the password also allows %s to sign in to a seat.", acct->name.c_str());
}

void App::DrawAccountPopups()
{
    if (openPasswordPopup_) { ImGui::OpenPopup("Seat password"); openPasswordPopup_ = false; accountPopupError_.clear(); }
    if (openNewAccountPopup_) { ImGui::OpenPopup("New seat account"); openNewAccountPopup_ = false; accountPopupError_.clear(); }
    auto wipe = [&] { SecureZeroMemory(pwBuf_, sizeof(pwBuf_)); SecureZeroMemory(pw2Buf_, sizeof(pw2Buf_)); };
    const char* privacy = "Windows checks the password first. Multiseat then keeps it as a Windows secret only the\n"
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
            else if (!service_.Connected()) accountPopupError_ = "The Multiseat service is not running.";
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

void App::DrawSeats()
{
    if (!ImGui::Begin("Seats")) { ImGui::End(); return; }

    if (pairingSeat_ >= 0) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.25f, 0.20f, 0.05f, 1));
        ImGui::BeginChild("pairing", ImVec2(0, ImGui::GetFrameHeightWithSpacing() * 1.6f), ImGuiChildFlags_Borders);
        ImGui::TextColored(seats_[pairingSeat_].color, "Pairing %s:", seats_[pairingSeat_].name.c_str());
        ImGui::SameLine();
        ImGui::Text("press a key or click on the device you want for this seat.");
        ImGui::SameLine();
        if (ImGui::SmallButton("Cancel")) pairingSeat_ = -1;
        ImGui::EndChild();
        ImGui::PopStyleColor();
    } else if (!pairingResult_.empty()) {
        ImGui::TextColored(kSeatColors[2], "Paired: %s", pairingResult_.c_str());
    }

    // Seat audio: how far behind the seats' sound may run (every seat).
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
    ImGui::SliderInt("Seat sound delay", &audioLatencyMs_, 60, 1000, "%d ms", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetItemTooltip("The most sound Multiseat keeps queued for a seat's output; anything later is skipped, so the\n"
                          "seat's sound stays this close to live. Windows sends a seat's sound in blocks of about 186 ms,\n"
                          "so below about 200 ms it turns choppy. Lower = less lag (games), higher = smoother.\n"
                          "Hover a seat's Sound line for what it actually queues.");

    const int cpuCount = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    const float cardW = std::max(260.0f, (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x * (seatCount_ - 1)) / seatCount_);

    for (int s = 0; s < seatCount_; ++s) {
        Seat& seat = seats_[s];
        if (s > 0) ImGui::SameLine();
        ImGui::PushID(s);
        ImGui::PushStyleColor(ImGuiCol_Border, seat.color);
        ImGui::BeginChild("card", ImVec2(cardW, 0), ImGuiChildFlags_Borders);
        ImGui::PopStyleColor();

        SeatChip(seat.color);
        ImGui::TextColored(seat.color, "%s", seat.name.c_str());
        if (s > 0) {
            ImGui::SameLine();
            ImGui::Checkbox("Enabled", &seat.enabled);
        }

        // Session: match the seat's account against logged-on sessions.
        const SessionInfo* sess = nullptr;
        for (auto& si : sessions_) {
            const std::string u = ToUpper(si.user);
            const std::string a = "\\" + ToUpper(seat.account);
            if (u.size() >= a.size() && u.compare(u.size() - a.size(), a.size(), a) == 0) sess = &si;
        }
        if (s == 0) {
            // The Desktop: this PC's own desktop, whoever is signed in at the console.
            sess = nullptr;
            const DWORD console = WTSGetActiveConsoleSessionId();
            for (auto& si : sessions_) if (si.id == console) sess = &si;
            ImGui::TextWrapped("This PC's own desktop: whoever is signed in here, with this window. Use it to run "
                               "Multiseat, or to play too. It needs no account; Multiseat never signs it in or out.");
            ImGui::TextColored(kDim, "%s shows or hides the seat screens: while hidden, every keyboard and mouse types here.", hotkeyViews_.c_str());
        } else {
            DrawSeatAccount(seat, s);
        }
        if (sess) ImGui::Text("Session: %lu (%s, %s)", sess->id, sess->station.c_str(), sess->state.c_str());
        else ImGui::TextColored(kDim, "Session: not logged on");
        // Where the seat's sound goes. A seat with seat audio (service/src/seat_audio.h) has its
        // own sound device, which Multiseat plays on the output assigned to the seat; the Desktop,
        // and seats without it, play on Windows' default output (one setting for the whole PC).
        if (ImGui::GetTime() >= nextOutputCheck_) {
            nextOutputCheck_ = ImGui::GetTime() + 2.0;
            defaultOutput_ = audio::DefaultOutputName();
        }
        const multiseat::DriverReport::SeatAudioStatus* own = nullptr;
        if (service_.Connected() && service_.hasDriverReport)
            for (auto& a : service_.driverReport.seatAudio)
                if (a.seat == s && (!own || a.state == "playing")) own = &a; // the lossless channel and the lossy one
        bool noSound = false;
        if (service_.Connected() && service_.hasDriverReport)
            for (uint8_t n : service_.driverReport.seatsWithoutSound) noSound |= n == s;
        if (!own && noSound) {
            const auto& blockers = service_.driverReport.audioBlockers;
            ImGui::TextColored(kBad, "Sound: not connected%s", blockers.empty() ? "" : " (a service is blocking it)");
            if (ImGui::BeginItemTooltip()) {
                ImGui::TextUnformatted("This seat is signed in but Windows never opened its sound channel: Remote Desktop's\n"
                                       "redirector (UmRdpService) did not hear that the seat connected.");
                if (!blockers.empty()) {
                    ImGui::Separator();
                    ImGui::TextUnformatted("These services accept Windows' session notifications but do not answer, which holds\n"
                                           "the notifications up for the redirector:");
                    for (auto& b : blockers) ImGui::BulletText("%s", b.c_str());
                    ImGui::TextUnformatted("Fix: end or restart it (as administrator), then turn Multiseat off and on. For example:\n"
                                           "  Stop-Process -Id ((((sc.exe queryex FvSvc) | Select-String 'PID') -split ':')[1].Trim()) -Force\n"
                                           "If it keeps coming back, disable it (NVIDIA FrameView SDK service: part of the NVIDIA\n"
                                           "App's performance overlay).");
                } else {
                    ImGui::TextColored(kDim, "Looking for a service that blocks it...");
                }
                ImGui::EndTooltip();
            }
        } else if (own) {
            const std::string where = !own->output.empty() ? own->output : own->error.empty() ? "(nothing played yet)" : own->error;
            ImGui::TextColored(own->error.empty() ? kGood : kWarn, "Sound: %s", where.c_str());
            if (ImGui::BeginItemTooltip()) {
                ImGui::TextUnformatted("This seat has its own sound device (its only one, and its default). Multiseat plays it on\n"
                                       "the output of a sound device assigned to the seat, or on Windows' default output if none is.");
                std::string assigned;
                for (auto& o : service_.driverReport.seatOutputs)
                    if (o.seat == s) assigned += (assigned.empty() ? "" : ", ") + o.name;
                ImGui::Text("Assigned outputs: %s", assigned.empty() ? "none" : assigned.c_str());
                ImGui::Text("State: %s%s%s", own->state.c_str(), own->format.empty() ? "" : ", ", own->format.c_str());
                if (own->state == "playing") ImGui::Text("Delay now: about %u ms (setting %d ms)", own->queuedMs, audioLatencyMs_);
                if (own->droppedMs) ImGui::Text("Skipped to stay within the delay: %u ms in total", own->droppedMs);
                ImGui::EndTooltip();
            }
        } else {
            ImGui::TextColored(s == 0 ? kDim : kWarn, "Sound: %s", defaultOutput_.empty() ? "(no output device)" : defaultOutput_.c_str());
            ImGui::SetItemTooltip(s == 0 ? "The Desktop plays on Windows' default output device." :
                                           "This seat plays on Windows' default output device, which is one setting for the whole PC:\n"
                                           "changing it in any seat changes it for all of them (seat audio is off or not started).");
        }

        // Seat audio: which output of the seat's sound devices it plays on.
        if (s > 0) {
            std::vector<std::pair<std::string, std::string>> outs; // endpoint instance ID, name
            for (auto& [id, owner] : assigned_) {
                if (owner != s) continue;
                const int idx = tree_.Find(id);
                if (idx >= 0)
                    for (int e : RenderEndpoints(idx)) outs.push_back({ tree_.nodes[e].instanceId, tree_.nodes[e].name });
            }
            std::string current = "Automatic (headphones, then speakers)";
            for (auto& [inst, name] : outs)
                if (EqualsI(inst, seat.audioOutput)) current = name;
            if (!seat.audioOutput.empty() && current.rfind("Automatic", 0) == 0) current = "(chosen output is not connected)";
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##soundout", current.c_str())) {
                if (ImGui::Selectable("Automatic (headphones, then speakers)", seat.audioOutput.empty())) seat.audioOutput.clear();
                if (outs.empty()) ImGui::TextColored(kDim, "Assign a sound device to this seat to choose one of its outputs.");
                for (auto& [inst, name] : outs)
                    if (ImGui::Selectable(name.c_str(), EqualsI(inst, seat.audioOutput))) seat.audioOutput = ToUpper(inst);
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Which output this seat's sound plays on: one of the sound devices assigned to it.\n"
                                  "Automatic: headphones first, then speakers, then the others (a monitor's HDMI or\n"
                                  "DisplayPort audio, digital outputs). If the chosen one is unplugged, Automatic applies.");
        }

        DrawSeatNetwork(seat, s);

        // CPU affinity
        if (ImGui::TreeNode("cpu", "CPU affinity (%s)", seat.affinity ? "custom" : "all cores")) {
            for (int c = 0; c < std::min(cpuCount, 64); ++c) {
                if (c % 8) ImGui::SameLine();
                bool on = seat.affinity == 0 || (seat.affinity >> c) & 1;
                char lbl[8];
                snprintf(lbl, sizeof(lbl), "%d", c);
                if (ImGui::Checkbox(lbl, &on)) {
                    uint64_t all = cpuCount >= 64 ? ~0ull : ((1ull << cpuCount) - 1);
                    uint64_t m = seat.affinity ? seat.affinity : all;
                    m = on ? (m | (1ull << c)) : (m & ~(1ull << c));
                    seat.affinity = (m == all) ? 0 : m;
                }
            }
            ImGui::TreePop();
        }

        if (ImGui::Button(pairingSeat_ == s ? "Waiting for input..." : "Pair device", ImVec2(-FLT_MIN, 0))) {
            pairingSeat_ = (pairingSeat_ == s) ? -1 : s;
            pairingStart_ = ImGui::GetTime();
            pairingResult_.clear();
            g_rawInput.pressPending = false;
        }

        // Devices this seat owns, then devices other seats share into it.
        std::vector<std::string> ids;
        for (auto& [id, owner] : assigned_) ids.push_back(id);
        std::sort(ids.begin(), ids.end(), [&](const std::string& a, const std::string& b) { return DeviceLabel(a) < DeviceLabel(b); });

        std::string toRemove, toUnshare;
        auto deviceRow = [&](const std::string& id, const Feed& f, bool owned) {
            ImGui::PushID(id.c_str());
            if (ImGui::SmallButton("x")) (owned ? toRemove : toUnshare) = id;
            ImGui::SetItemTooltip(owned ? "Unassign from this seat" : "Stop sharing this device with this seat");
            ImGui::SameLine();
            const int idx = tree_.Find(id);
            if (idx < 0) ImGui::PushStyleColor(ImGuiCol_Text, kDim);
            const std::string label = DeviceLabel(id) + (idx < 0 ? "  (not connected)" : "");
            if (ImGui::Selectable(label.c_str(), selected_ == id)) selected_ = id;
            if (idx < 0) ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                if (idx < 0) ImGui::SetTooltip("%s\nStill assigned; becomes active again when plugged back in.", id.c_str());
                else if (!tree_.nodes[idx].children.empty()) ImGui::SetTooltip("%s\nEverything plugged into this follows the same seat and mode.", id.c_str());
            }
            // Controllers in it (itself, or each one of an assigned wireless adapter): their player
            // number as this seat's games see it.
            if (idx >= 0 && service_.Connected() && service_.hasDriverReport) {
                for (const auto& g : service_.driverReport.gamepads) {
                    const int gi = tree_.Find(g.instanceId);
                    if (gi < 0 || g.seat != s) continue;
                    bool under = false;
                    for (int p = gi; p >= 0 && !under; p = tree_.nodes[p].parent) under = p == idx;
                    if (!under) continue;
                    ImGui::Indent(ImGui::GetFrameHeight());
                    const std::string who = gi == idx ? "" : DisplayName(gi) + ": ";
                    if (g.needsReconnect) {
                        ImGui::TextColored(kWarn, "%sswitch it off and on to bring it to %s", who.c_str(), seat.name.c_str());
                        ImGui::SetItemTooltip("It was already connected when Multiseat turned on, so it still reaches every seat.\n"
                                              "Hold its Xbox button until it turns off, then press it again: it reconnects as %s's only.",
                                              seat.name.c_str());
                    } else {
                        if (g.player) ImGui::TextColored(kGood, "%splayer %d in %s", who.c_str(), g.player, seat.name.c_str());
                        else ImGui::TextColored(kDim, "%sno player number yet", who.c_str());
                        // Windows starts GameInput's helper only in the Desktop's session, and its
                        // session-0 service may not read a seat's controllers (it would hand them to
                        // whatever has focus, in any seat).
                        const char* gameInput = s == 0 ? "" :
                            "\n\nApps that read controllers through Windows' GameInput (browsers' gamepad pages,\n"
                            "some Microsoft Store / Game Pass games) see no controllers in a seat. XInput games do.";
                        if (g.player) ImGui::SetItemTooltip("What XInput games in %s see. Each seat numbers its own controllers from player 1.%s", seat.name.c_str(), gameInput);
                        else ImGui::SetItemTooltip("The first game (or Steam) in %s that looks for controllers gives it one, from player 1.%s", seat.name.c_str(), gameInput);
                    }
                    ImGui::Unindent(ImGui::GetFrameHeight());
                }
            }
            // Mode line under the name: what this device does for this seat.
            const ModeInfo& m = kModes[(int)f.mode];
            if (owned && f.mode != SharingMode::Exclusive) {
                std::string also;
                for (int o = 0; o < seatCount_; ++o)
                    if (o != s && f.Feeds(o)) also += (also.empty() ? "" : ", ") + seats_[o].name;
                ImGui::Indent(ImGui::GetFrameHeight());
                if (m.shares) ImGui::TextColored(also.empty() ? kWarn : kDim, "%s%s%s", m.name, also.empty() ? ": no other seat picked" : " -> ", also.c_str());
                else ImGui::TextColored(kDim, "%s (real device)", m.name);
                ImGui::Unindent(ImGui::GetFrameHeight());
            } else if (!owned) {
                ImGui::Indent(ImGui::GetFrameHeight());
                ImGui::TextColored(seats_[f.owner].color, "%s from %s", m.name, seats_[f.owner].name.c_str());
                ImGui::Unindent(ImGui::GetFrameHeight());
            }
            ImGui::PopID();
        };

        ImGui::SeparatorText("Owned devices");
        ImGui::BeginChild("devs", ImVec2(0, 0), ImGuiChildFlags_Borders);
        int owned = 0, shared = 0;
        for (auto& id : ids) {
            const Feed f = FeedFor(id);
            if (f.owner == s) { deviceRow(id, f, true); ++owned; }
        }
        if (owned == 0) ImGui::TextColored(kDim, "Drag devices or hubs here,\nor use Pair device.");
        for (auto& id : ids) {
            const Feed f = FeedFor(id);
            if (f.owner == s || !f.Feeds(s)) continue;
            if (shared++ == 0) { ImGui::Spacing(); ImGui::SeparatorText("Shared with this seat"); }
            deviceRow(id, f, false);
        }
        if (!toRemove.empty()) Assign(toRemove, -1);
        if (!toUnshare.empty()) policy_[toUnshare].sharedSeats &= (uint8_t)~(1u << s);
        ImGui::EndChild();
        DeviceDropTarget(s);

        ImGui::EndChild();
        DeviceDropTarget(s);
        ImGui::PopID();
    }
    DrawAccountPopups();
    ImGui::End();
}

void App::DrawSeatNetwork(Seat& seat, int s)
{
    const std::string defaultVnic = "vEthernet (" + seat.name + ")";
    std::string label;
    switch (seat.netMode) {
    case NetMode::Shared: label = "Shared (PC's address)"; break;
    case NetMode::Dhcp:   label = "DHCP via " + (seat.dhcpAdapter.empty() ? defaultVnic : seat.dhcpAdapter); break;
    case NetMode::Static: label = seat.staticIp.empty() ? "Static (choose an address)" : "Static " + seat.staticIp; break;
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##net", label.c_str())) {
        if (ImGui::Selectable("Shared (PC's address)", seat.netMode == NetMode::Shared)) seat.netMode = NetMode::Shared;
        ImGui::SetItemTooltip("Uses the PC's normal address. Servers on the same port clash between seats.");
        if (ImGui::Selectable("DHCP (own virtual NIC)", seat.netMode == NetMode::Dhcp)) seat.netMode = NetMode::Dhcp;
        ImGui::SetItemTooltip("The seat gets its own vNIC and MAC, so the router gives it its own lease.\nNeeds a Hyper-V virtual switch: see the Network tab.");
        ImGui::SeparatorText("Static");
        for (auto& a : ips_) {
            if (a.ip.rfind("127.", 0) == 0) continue;
            const std::string l = a.ip + "  (" + a.adapter + ")";
            if (ImGui::Selectable(l.c_str(), seat.netMode == NetMode::Static && seat.staticIp == a.ip)) {
                seat.netMode = NetMode::Static;
                seat.staticIp = a.ip;
            }
        }
        ImGui::EndCombo();
    }

    if (seat.netMode == NetMode::Dhcp) {
        bool haveSwitch = false;
        for (auto& a : adapters_) haveSwitch |= a.hyperVNic && !a.defaultSwitch;
        ImGui::SetNextItemWidth(-FLT_MIN);
        const std::string vnicLabel = seat.dhcpAdapter.empty() ? "New: " + defaultVnic : seat.dhcpAdapter;
        if (ImGui::BeginCombo("##vnic", vnicLabel.c_str())) {
            if (ImGui::Selectable(("New: " + defaultVnic).c_str(), seat.dhcpAdapter.empty())) seat.dhcpAdapter.clear();
            for (auto& a : adapters_) {
                if (!a.hyperVNic || a.defaultSwitch) continue;
                const std::string l = a.name + (a.ipv4.empty() ? "" : "  (" + a.ipv4[0] + ")");
                if (ImGui::Selectable(l.c_str(), seat.dhcpAdapter == a.name)) seat.dhcpAdapter = a.name;
            }
            ImGui::EndCombo();
        }
        if (!hyperV_.vmmsInstalled) ImGui::TextColored(kBad, "Needs Hyper-V (see Network tab)");
        else if (!haveSwitch) ImGui::TextColored(kWarn, "No virtual switch yet (see Network tab)");
    } else if (seat.netMode == NetMode::Static && !seat.staticIp.empty()) {
        bool present = false;
        for (auto& a : ips_) present |= a.ip == seat.staticIp;
        if (!present) ImGui::TextColored(kWarn, "%s is not configured on any adapter", seat.staticIp.c_str());
    }
    (void)s;
}

void App::DrawInspector()
{
    if (!ImGui::Begin("Device Inspector")) { ImGui::End(); return; }
    const int idx = tree_.Find(selected_);
    if (idx < 0) {
        ImGui::TextColored(kDim, "Select a device in the tree.");
        ImGui::End();
        return;
    }
    const DeviceNode& n = tree_.nodes[idx];
    ImGui::TextWrapped("%s", DisplayName(idx).c_str());
    DrawIdentifyControls(idx);


    ImGui::SeparatorText("Seat and sharing");
    const Feed f = EffectiveFeed(idx);
    ImGui::PushTextWrapPos(0.0f);
    // What the assignment means while Multiseat is on (keyboards and mice: where they type).
    auto meaning = [&](int owner) {
        if (owner < 0)
            return std::string("Unassigned: a keyboard or mouse types into the ") + seats_[0].name +
                   "; any other device (a gamepad, say) can be used from every seat. Assign it to give it to one seat only.";
        if (owner == 0)
            return "Assigned to the " + seats_[0].name + ": it types into the " + seats_[0].name + ", and only the " + seats_[0].name +
                   " can use it (no seat sees it).";
        return "Assigned to " + seats_[owner].name + ": as soon as Multiseat is on it works only in " + seats_[owner].name +
               " and stops moving the " + seats_[0].name + "'s cursor. If the " + seats_[0].name + " is left without a keyboard or mouse, " +
               hotkeyViews_ + " on any keyboard hides the seat screens and sends everything to it, and " + hotkeyNext_ +
               " lends every keyboard and mouse to one seat at a time.";
    };
    if (f.owner < 0) {
        ImGui::TextColored(kDim, "%s", meaning(-1).c_str());
    } else if (f.inherited) {
        ImGui::TextColored(seats_[f.owner].color, "%s, %s", seats_[f.owner].name.c_str(), kModes[(int)f.mode].name);
        ImGui::TextColored(kDim, "Inherited from %s. Seat and sharing mode are set there.", DeviceLabel(f.fromId).c_str());
        if (ImGui::SmallButton("Edit on parent")) selected_ = f.fromId;
    } else {
        SeatBadge(seats_[f.owner].name.c_str(), seats_[f.owner].color, true);
        ImGui::SameLine();
        ImGui::TextUnformatted("owns this device");
        ImGui::TextColored(kDim, "%s", meaning(f.owner).c_str());

        DevicePolicy& pol = policy_[n.instanceId];
        const uint32_t kinds = DeviceKinds(idx);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        if (ImGui::BeginCombo("Sharing mode", kModes[(int)pol.mode].name)) {
            for (int m = 0; m < IM_ARRAYSIZE(kModes); ++m) {
                // Only offer modes that make sense for this device (keep the current one visible regardless).
                if (!(kModes[m].kinds & kinds) && m != (int)pol.mode) continue;
                if (ImGui::Selectable(kModes[m].name, m == (int)pol.mode)) pol.mode = (SharingMode)m;
                if (ImGui::BeginItemTooltip()) {
                    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28);
                    ImGui::TextUnformatted(kModes[m].summary);
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }
            }
            ImGui::EndCombo();
        }
        const ModeInfo& mi = kModes[(int)pol.mode];
        ImGui::TextColored(kDim, "%s", mi.summary);
        if (!(mi.kinds & kinds)) ImGui::TextColored(kWarn, "%s does not apply to this kind of device.", mi.name);

        if (mi.shares) {
            ImGui::Text("Also feeds:");
            int picked = 0;
            for (int s = 0; s < seatCount_; ++s) {
                if (s == f.owner) continue;
                ImGui::SameLine();
                bool on = (pol.sharedSeats >> s) & 1;
                picked += on;
                ImGui::PushStyleColor(ImGuiCol_CheckMark, seats_[s].color);
                if (ImGui::Checkbox(seats_[s].name.c_str(), &on)) pol.sharedSeats = (uint8_t)(on ? pol.sharedSeats | (1 << s) : pol.sharedSeats & ~(1 << s));
                ImGui::PopStyleColor();
            }
            if (!picked) ImGui::TextColored(kWarn, "Pick at least one other seat; until then it behaves like Exclusive.");
            if (pol.mode == SharingMode::Kvm) ImGui::TextColored(kDim, "The switch hotkey is configured in a later milestone.");
            if (pol.mode == SharingMode::SplitKeys) ImGui::TextColored(kDim, "The key map editor is not built yet; until then every key goes to the owner.");
        }
    }
    ImGui::PopTextWrapPos();

    ImGui::SeparatorText("Identity");
    DevicePolicy& pol = policy_[n.instanceId];
    int ident = (int)pol.identity;
    ImGui::RadioButton("Follow device (serial)", &ident, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Follow port (location path)", &ident, 1);
    pol.identity = (IdentityPolicy)ident;
    if (pol.identity == IdentityPolicy::FollowDevice && !n.hasSerial && n.instanceId.rfind("USB\\VID_", 0) == 0)
        ImGui::TextColored(kBad, "This device has no serial; it will be re-identified if moved to another port.");
    ImGui::TextColored(kDim, "Policy is held locally until the service (milestone 5) is running.");

    if (ImGui::CollapsingHeader("Device details", ImGuiTreeNodeFlags_DefaultOpen)) {
        // Label column sized to its text; the value column takes the rest so wrapping has room.
        if (ImGui::BeginTable("props", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
            auto row = [](const char* k, const std::string& v) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn(); ImGui::TextColored(kDim, "%s", k);
                ImGui::TableNextColumn(); ImGui::TextWrapped("%s", v.empty() ? "-" : v.c_str());
            };
            row("Kind", DeviceKindName(n.kind));
            row("Name (driver)", n.name);
            row("Product (USB)", n.product);
            row("VID:PID", n.vidPid);
            row("Port", PortText(idx));
            row("Instance ID", n.instanceId);
            row("Class", n.className);
            row("Service", n.service);
            row("Location path", n.locationPath);
            row("Container ID", n.containerId);
            row("Identity", n.hasSerial ? "serial number (stable on any port)" : "no serial: instance ID depends on hub/port");
            ImGui::EndTable();
        }
    }
    ImGui::End();
}

void App::DrawAssignedVsSeen()
{
    if (!ImGui::Begin("Assigned vs Seen")) { ImGui::End(); return; }
    ImGui::TextWrapped("Assigned = routing table. Seen = ground truth measured from inside each seat's session by its agent "
                       "(what it can enumerate and open). Anything a seat can reach but is not fed is a leak (red). "
                       "Until the drivers exist, every seat reaches every device.");
    ImGui::SetNextItemWidth(160);
    std::string localLabel = seats_[localSeat_].name;
    if (ImGui::BeginCombo("This session's probe stands in for", localLabel.c_str())) {
        for (int s = 0; s < seatCount_; ++s)
            if (ImGui::Selectable(seats_[s].name.c_str(), localSeat_ == s)) localSeat_ = s;
        ImGui::EndCombo();
    }

    if (ImGui::BeginTable("avs", seatCount_, ImGuiTableFlags_Borders | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY)) {
        for (int s = 0; s < seatCount_; ++s) ImGui::TableSetupColumn(seats_[s].name.c_str());
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();
        ImGui::TableNextRow();
        for (int s = 0; s < seatCount_; ++s) {
            ImGui::TableNextColumn();
            ImGui::PushID(s);
            ImGui::TextColored(seats_[s].color, "Assigned (effective)");
            int shown = 0;
            for (size_t i = 0; i < tree_.nodes.size(); ++i) {
                const DeviceNode& d = tree_.nodes[i];
                const bool endpoint = d.kind == DeviceKind::Keyboard || d.kind == DeviceKind::Mouse || d.kind == DeviceKind::Gamepad ||
                                      d.kind == DeviceKind::Audio || d.kind == DeviceKind::Monitor;
                if (!endpoint) continue;
                const Feed f = EffectiveFeed((int)i);
                if (!f.Feeds(s)) continue;
                if (f.owner == s) ImGui::BulletText("%s %s", KindIcon(d.kind), d.name.c_str());
                else ImGui::BulletText("%s %s  (%s from %s)", KindIcon(d.kind), d.name.c_str(), kModes[(int)f.mode].name, seats_[f.owner].name.c_str());
                ++shown;
            }
            if (!shown) ImGui::TextColored(kDim, "  nothing");

            ImGui::Spacing();
            ImGui::TextColored(seats_[s].color, "Seen");
            const AgentInfo* agent = service_.Connected() ? AgentForSeat(s) : nullptr;
            if (agent && agent->hasSnapshot) DrawSeenFromAgent(s, *agent);
            else if (agent) ImGui::TextColored(kDim, "  agent connected, waiting for its first report");
            else if (s == localSeat_) DrawSeenLocal(s);
            else ImGui::TextColored(kDim, "  no agent for this seat (see Sessions)");
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::End();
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
