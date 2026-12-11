// Virtual Input window: create, remove and drive the virtual keyboards and
// mice of the Multiseat virtual input driver (drivers/vinput).
//
// Two traps shape the design:
//  - Clicking a button focuses the frontend, so keystrokes would land in the
//    frontend itself; and a virtual click lands under the cursor, i.e. on the
//    button just pressed, which would click it again. So keyboard actions and
//    mouse clicks/scrolls fire after a countdown, giving you time to put the
//    focus and cursor where you want them. Direction buttons move live.
//  - Typing takes time, so actions run on a worker thread with its own driver
//    handle; the worker never touches ImGui.
#include "app.h"
#include "ui_common.h"

#include <imgui_internal.h> // FindWindowByName / DockId for first-use docking
#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <cstdio>

using namespace ui;
using multiseat::VInputClient;
using multiseat::VInputState;

namespace {
// The seats' own keyboard/mouse: index 91 + seat (PolicyEngine::kSeatDeviceIndexBase in the
// service), created and removed by the service while Multiseat is on.
constexpr ULONG kSeatDeviceIndexBase = 91;
bool IsSeatDevice(const MSVI_DEVICE_INFO& d) { return d.Index >= kSeatDeviceIndexBase && d.Index < kSeatDeviceIndexBase + multiseat::kMaxSeats; }
} // namespace

namespace {

double SteadyNow()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool IsElevated()
{
    HANDLE token = nullptr;
    TOKEN_ELEVATION elevation{};
    DWORD len = 0;
    bool elevated = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &len)) elevated = elevation.TokenIsElevated != 0;
        CloseHandle(token);
    }
    return elevated;
}

std::wstring ExeDir()
{
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir = self;
    return dir.substr(0, dir.find_last_of(L'\\'));
}

// The driver package next to the tools, or in the build tree (build\<preset>\bin -> build\drivers\<Config>).
std::wstring FindDriverInf()
{
    const std::wstring dir = ExeDir();
    const std::wstring candidates[] = {
        dir + L"\\MultiseatVInput\\MultiseatVInput.inf",
        dir + L"\\..\\..\\drivers\\Debug\\MultiseatVInput\\MultiseatVInput.inf",
        dir + L"\\..\\..\\drivers\\Release\\MultiseatVInput\\MultiseatVInput.inf",
        dir + L"\\..\\..\\..\\drivers\\Debug\\MultiseatVInput\\MultiseatVInput.inf",
    };
    for (auto& c : candidates)
        if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return c;
    return {};
}

const char* KindName(ULONG kind) { return kind == MSVI_KIND_KEYBOARD ? "keyboard" : "mouse"; }

} // namespace

App::~App()
{
    StopVInputWorker();
    StopTestSources(); // the compositor keeps running; it belongs to the console, not the editor
}

void App::StopVInputWorker()
{
    vinputCancel_ = true;
    if (vinputWorker_.joinable()) vinputWorker_.join();
    vinputCancel_ = false;
}

void App::RefreshVInput(bool force)
{
    const double now = ImGui::GetTime();
    if (!force && now < vinputNextRefresh_) return;
    vinputNextRefresh_ = now + (vinputState_ == VInputState::Ready ? 1.0 : 3.0);
    if (!vinput_.IsOpen()) vinputState_ = vinput_.Open();
    if (vinputState_ != VInputState::Ready) { vinputDevices_.clear(); return; }
    if (!vinput_.List(vinputDevices_)) {
        // The driver went away (uninstalled, device disabled): reopen next time.
        vinput_.Close();
        vinputState_ = VInputState::NotInstalled;
        vinputDevices_.clear();
    }
    bool selectedExists = false;
    for (auto& d : vinputDevices_) selectedExists |= d.Id == vinputSelected_;
    if (!selectedExists) vinputSelected_ = vinputDevices_.empty() ? 0 : vinputDevices_.front().Id;
}

void App::QueueVInputAction(const std::string& what, double delaySeconds, std::function<bool(VInputClient&)> fn)
{
    if (vinputBusy_) return;
    if (vinputWorker_.joinable()) vinputWorker_.join(); // previous action finished (busy is false)
    vinputBusy_ = true;
    vinputCancel_ = false;
    vinputRunAt_ = SteadyNow() + delaySeconds;
    {
        std::lock_guard<std::mutex> lock(vinputStatusMutex_);
        vinputStatus_ = what + "...";
    }
    vinputWorker_ = std::thread([this, what, fn]() {
        while (!vinputCancel_ && SteadyNow() < vinputRunAt_) Sleep(20);
        std::string result;
        if (vinputCancel_) {
            result = what + ": cancelled";
        } else {
            VInputClient worker; // own handle: never share the UI thread's client
            if (worker.Open() != VInputState::Ready) result = what + ": " + worker.LastError();
            else result = fn(worker) ? what + ": done" : what + ": " + worker.LastError();
        }
        {
            std::lock_guard<std::mutex> lock(vinputStatusMutex_);
            vinputStatus_ = result;
        }
        vinputBusy_ = false;
    });
}

int App::FindVirtualDeviceNode(const MSVI_DEVICE_INFO& d) const
{
    // VHF\HID_DEVICE_SYSTEM_VHF\1&xxxx&n&KBD01
    char tag[16];
    snprintf(tag, sizeof(tag), "&%s%02lu", d.Kind == MSVI_KIND_KEYBOARD ? "KBD" : "MOU", d.Index);
    for (size_t i = 0; i < tree_.nodes.size(); ++i) {
        const std::string& id = tree_.nodes[i].instanceId;
        if (id.rfind("VHF\\", 0) == 0 && id.size() > strlen(tag) && id.compare(id.size() - strlen(tag), strlen(tag), tag) == 0) return (int)i;
    }
    return -1;
}

void App::DrawVirtualInput()
{
    // Existing layouts predate this window: on first use, dock it next to Assigned vs Seen
    // instead of letting it float.
    if (ImGuiWindow* neighbour = ImGui::FindWindowByName("Assigned vs Seen"); neighbour && neighbour->DockId)
        ImGui::SetNextWindowDockID(neighbour->DockId, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Virtual Input")) { ImGui::End(); return; }
    RefreshVInput(false);
    const bool elevated = IsElevated();

    // ------------------------------------------------------------ driver status
    if (vinputState_ != VInputState::Ready) {
        if (vinputState_ == VInputState::AccessDenied || (!elevated && vinputState_ != VInputState::NotInstalled)) {
            ImGui::TextColored(kWarn, "The virtual input driver only accepts Administrators.");
        } else {
            ImGui::TextColored(kWarn, "The Multiseat virtual input driver is not installed.");
            ImGui::TextWrapped("It is a test-signed kernel driver: install it on a test machine with test signing on "
                               "(see drivers/README.md), not on your everyday PC.");
        }
        if (!elevated) {
            if (ImGui::Button("Restart as administrator") && ConfirmClose()) {
                wchar_t self[MAX_PATH] = {};
                GetModuleFileNameW(nullptr, self, MAX_PATH);
                const auto r = (INT_PTR)ShellExecuteW(hwnd_, L"runas", self, nullptr, ExeDir().c_str(), SW_SHOWNORMAL);
                if (r > 32) {
                    savedText_ = SerializeConfig(); // already confirmed: do not ask again on close
                    PostMessageW(hwnd_, WM_CLOSE, 0, 0);
                }
            }
        } else if (vinputState_ == VInputState::NotInstalled) {
            const std::wstring inf = FindDriverInf();
            if (inf.empty()) {
                ImGui::TextColored(kDim, "No driver package found next to the tools or in build\\drivers\\. Build it with python build.py.");
            } else {
                ImGui::TextColored(kDim, "Package: %s", Utf8(inf).c_str());
                if (ImGui::Button("Install driver")) {
                    bool reboot = false;
                    std::string err;
                    if (VInputClient::InstallDriver(inf, reboot, err)) {
                        vinputError_ = reboot ? "Installed; a reboot is required." : "";
                        RefreshDevices();
                    } else {
                        vinputError_ = err;
                    }
                    RefreshVInput(true);
                }
            }
        }
        if (!vinputError_.empty()) ImGui::TextColored(kBad, "%s", vinputError_.c_str());
        ImGui::End();
        return;
    }

    // ------------------------------------------------------------ devices
    ImGui::SeparatorText("Virtual devices");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4);
    ImGui::InputInt("##index", &vinputNewIndex_, 0);
    vinputNewIndex_ = std::clamp(vinputNewIndex_, 0, (int)kSeatDeviceIndexBase - 1);
    ImGui::SetItemTooltip("Index 0-%lu: part of the device's identity (KBD01, MOU02...), stable across re-creation.\n"
                          "%lu and up are the seats' own devices.", kSeatDeviceIndexBase - 1, kSeatDeviceIndexBase);
    ImGui::SameLine();
    auto create = [&](ULONG kind) {
        const ULONG id = vinput_.Create(kind, (ULONG)vinputNewIndex_);
        vinputError_ = id ? "" : vinput_.LastError();
        if (id) { vinputSelected_ = id; ++vinputNewIndex_; }
        RefreshVInput(true);
        devicesChanged_ = true; // the device tree picks up the new HID device shortly
        devicesChangedAt_ = ImGui::GetTime();
    };
    if (ImGui::Button("+ Keyboard")) create(MSVI_KIND_KEYBOARD);
    ImGui::SameLine();
    if (ImGui::Button("+ Mouse")) create(MSVI_KIND_MOUSE);
    ImGui::SameLine();
    ImGui::BeginDisabled(vinputDevices_.empty());
    if (ImGui::Button("Remove all")) {
        // Only the test devices: the seats' own ones are Multiseat's (it would recreate them).
        vinputError_.clear();
        for (auto& d : vinputDevices_)
            if (!IsSeatDevice(d) && !vinput_.Destroy(d.Id)) vinputError_ = vinput_.LastError();
        RefreshVInput(true);
    }
    ImGui::EndDisabled();

    ULONG toRemove = 0;
    if (vinputDevices_.empty()) ImGui::TextColored(kDim, "None yet. Each one appears to Windows as a separate HID keyboard or mouse.");
    for (auto& d : vinputDevices_) {
        ImGui::PushID((int)d.Id);
        const bool seatDevice = IsSeatDevice(d);
        if (seatDevice) {
            ImGui::BeginDisabled();
            ImGui::SmallButton("x");
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Multiseat's own: this seat's session uses it as its keyboard/mouse, and the devices\n"
                                  "assigned to the seat type into it. It exists while Multiseat is on and the seat is\n"
                                  "enabled; turning Multiseat off removes it.");
        } else if (ImGui::SmallButton("x")) {
            toRemove = d.Id;
        }
        ImGui::SameLine();
        const int node = FindVirtualDeviceNode(d);
        char label[128];
        if (seatDevice)
            snprintf(label, sizeof(label), "%s %s's %s (Multiseat's own)   (id %lu)", d.Kind == MSVI_KIND_KEYBOARD ? "[KBD]" : "[MOU]",
                     multiseat::SeatLabel((int)(d.Index - kSeatDeviceIndexBase)).c_str(), KindName(d.Kind), d.Id);
        else
            snprintf(label, sizeof(label), "%s Multiseat virtual %s %02lu   (id %lu)", d.Kind == MSVI_KIND_KEYBOARD ? "[KBD]" : "[MOU]",
                     KindName(d.Kind), d.Index, d.Id);
        if (ImGui::Selectable(label, vinputSelected_ == d.Id)) {
            vinputSelected_ = d.Id;
            if (node >= 0) selected_ = tree_.nodes[node].instanceId; // shows it in the Device Inspector
        }
        if (node >= 0) {
            ImGui::SameLine();
            DrawFeedBadges(node);
        }
        ImGui::PopID();
    }
    if (toRemove) {
        vinputError_ = vinput_.Destroy(toRemove) ? "" : vinput_.LastError();
        RefreshVInput(true);
    }
    if (!vinputError_.empty()) ImGui::TextColored(kBad, "%s", vinputError_.c_str());

    const MSVI_DEVICE_INFO* sel = nullptr;
    for (auto& d : vinputDevices_)
        if (d.Id == vinputSelected_) sel = &d;
    if (!sel) { ImGui::End(); return; }
    const ULONG id = sel->Id;

    // ------------------------------------------------------------ pending action
    ImGui::SeparatorText(sel->Kind == MSVI_KIND_KEYBOARD ? "Keyboard" : "Mouse");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8);
    ImGui::SliderFloat("Countdown", &vinputDelay_, 0.0f, 10.0f, "%.0f s");
    ImGui::SetItemTooltip("Keyboard actions, clicks and scrolls wait this long so you can click into the target window\n"
                          "and move the cursor off this panel first.");
    {
        std::string status;
        {
            std::lock_guard<std::mutex> lock(vinputStatusMutex_);
            status = vinputStatus_;
        }
        if (vinputBusy_) {
            const double left = vinputRunAt_ - SteadyNow();
            if (left > 0) ImGui::TextColored(kWarn, "%s in %.1f s: focus the target window now", status.c_str(), left);
            else ImGui::TextColored(kWarn, "%s", status.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Cancel")) vinputCancel_ = true;
        } else if (!status.empty()) {
            ImGui::TextColored(kDim, "%s", status.c_str());
        }
    }
    ImGui::BeginDisabled(vinputBusy_);

    if (sel->Kind == MSVI_KIND_KEYBOARD) {
        // ------------------------------------------------------------ keyboard
        ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 4);
        ImGui::InputText("##text", vinputText_, sizeof(vinputText_));
        ImGui::SameLine();
        if (ImGui::Button("Type")) {
            const std::string text = vinputText_;
            QueueVInputAction("Typing", vinputDelay_, [id, text, this](VInputClient& c) { return c.TypeText(id, text, &vinputCancel_); });
        }
        ImGui::SetItemTooltip("US layout ASCII; one key press and release per character.");
        static const char* kQuick[] = { "enter", "tab", "esc", "backspace", "space", "up", "down", "left", "right", "f5" };
        for (int i = 0; i < IM_ARRAYSIZE(kQuick); ++i) {
            if (i) ImGui::SameLine();
            if (ImGui::SmallButton(kQuick[i])) {
                const std::string key = kQuick[i];
                QueueVInputAction("Key " + key, vinputDelay_, [id, key](VInputClient& c) { return c.PressCombo(id, key); });
            }
        }
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
        ImGui::InputText("##combo", vinputCombo_, sizeof(vinputCombo_));
        ImGui::SameLine();
        if (ImGui::Button("Press combo")) {
            const std::string combo = vinputCombo_;
            QueueVInputAction("Combo " + combo, vinputDelay_, [id, combo](VInputClient& c) { return c.PressCombo(id, combo); });
        }
        ImGui::SetItemTooltip("Modifiers + one key: ctrl+c, alt+tab, win+r, ctrl+shift+esc, f5...");
    } else {
        // ------------------------------------------------------------ mouse
        ImGui::TextColored(kDim, "Hold a direction to move the pointer now.");
        const float b = ImGui::GetFrameHeight() * 1.4f;
        const ImVec2 size(b, b);
        auto dir = [&](const char* label, int dx, int dy) {
            ImGui::Button(label, size);
            // While held, move every frame (live, no countdown).
            if (ImGui::IsItemActive() && !vinput_.Move(id, dx * vinputStep_, dy * vinputStep_)) vinputError_ = vinput_.LastError();
        };
        const float x0 = ImGui::GetCursorPosX();
        dir("\\##ul", -1, -1); ImGui::SameLine(); dir("^##u", 0, -1); ImGui::SameLine(); dir("/##ur", 1, -1);
        ImGui::SameLine(x0 + b * 3.6f);
        ImGui::BeginGroup();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
        ImGui::SliderInt("Speed", &vinputStep_, 1, 40, "%d px/frame");
        ImGui::EndGroup();
        ImGui::SetCursorPosX(x0);
        dir("<##l", -1, 0); ImGui::SameLine(); ImGui::Dummy(size); ImGui::SameLine(); dir(">##r", 1, 0);
        ImGui::SetCursorPosX(x0);
        dir("/##dl", -1, 1); ImGui::SameLine(); dir("v##d", 0, 1); ImGui::SameLine(); dir("\\##dr", 1, 1);

        ImGui::Spacing();
        auto click = [&](const char* label, UCHAR mask) {
            if (ImGui::Button(label)) {
                const std::string what = std::string(label) + " click";
                QueueVInputAction(what, vinputDelay_, [id, mask](VInputClient& c) { return c.Click(id, mask); });
            }
        };
        click("Left", 0x01); ImGui::SameLine(); click("Middle", 0x04); ImGui::SameLine(); click("Right", 0x02);
        ImGui::SameLine();
        if (ImGui::Button("Scroll up")) QueueVInputAction("Scroll up", vinputDelay_, [id](VInputClient& c) { return c.Scroll(id, 3); });
        ImGui::SameLine();
        if (ImGui::Button("Scroll down")) QueueVInputAction("Scroll down", vinputDelay_, [id](VInputClient& c) { return c.Scroll(id, -3); });
        if (ImGui::Button("Draw a square")) {
            QueueVInputAction("Square", vinputDelay_, [id, this](VInputClient& c) {
                for (int side = 0; side < 4 && !vinputCancel_; ++side)
                    for (int i = 0; i < 30 && !vinputCancel_; ++i) {
                        if (!c.Move(id, side == 0 ? 8 : side == 2 ? -8 : 0, side == 1 ? 8 : side == 3 ? -8 : 0)) return false;
                        Sleep(10);
                    }
                return true;
            });
        }
        ImGui::SetItemTooltip("Moves 240 px right, down, left, up: a visible test that this mouse drives the pointer.");
    }
    ImGui::EndDisabled();
    ImGui::End();
}
