// Virtual Input window: create, remove and drive the virtual keyboards, mice
// and game pads of the Multiseat virtual input driver (drivers/vinput).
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
#include <cmath>
#include <cstdio>
#include <cstring>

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

const char* KindName(ULONG kind) { return multiseat::PadKindName(kind); }
const char* KindTag(ULONG kind) { return kind == MSVI_KIND_KEYBOARD ? "[KBD]" : kind == MSVI_KIND_MOUSE ? "[MOU]" : "[PAD]"; }
// The instance ID's tag: KBD01, MOU01, XPD01 (XInput pad), GPD01 (GameInput pad).
const char* KindPrefix(ULONG kind)
{
    return kind == MSVI_KIND_KEYBOARD ? "KBD" : kind == MSVI_KIND_MOUSE ? "MOU" : kind == MSVI_KIND_XINPUT_PAD ? "XPD" : "GPD";
}

ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }
bool SamePad(const multiseat::PadState& a, const multiseat::PadState& b)
{
    return a.buttons == b.buttons && a.leftTrigger == b.leftTrigger && a.rightTrigger == b.rightTrigger && a.lx == b.lx &&
           a.ly == b.ly && a.rx == b.rx && a.ry == b.ry;
}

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
    snprintf(tag, sizeof(tag), "&%s%02lu", KindPrefix(d.Kind), d.Index);
    for (size_t i = 0; i < tree_.nodes.size(); ++i) {
        const std::string& id = tree_.nodes[i].instanceId;
        if (id.rfind("VHF\\", 0) == 0 && id.size() > strlen(tag) && id.compare(id.size() - strlen(tag), strlen(tag), tag) == 0) return (int)i;
    }
    return -1;
}

int App::VirtualPadNumber(int idx) const
{
    // The VHF device (VHF\...&XPD01) or the HID device below it.
    for (int up = 0; idx >= 0 && up < 2; ++up, idx = tree_.nodes[idx].parent) {
        const std::string& id = tree_.nodes[idx].instanceId;
        if (id.rfind("VHF\\", 0) != 0) continue;
        const size_t amp = id.find_last_of('&');
        if (amp == std::string::npos || id.size() < amp + 4) return 0;
        const std::string tag = id.substr(amp + 1, 3);
        if (tag == "XPD" || tag == "GPD") return atoi(id.c_str() + amp + 4);
        return 0;
    }
    return 0;
}

void App::DrawVirtualPad(const MSVI_DEVICE_INFO& d)
{
    using multiseat::PadState;
    if (vinputPadId_ != d.Id) { // another pad: start from rest
        vinputPadId_ = d.Id;
        vinputPad_ = vinputPadSent_ = PadState{};
        vinputPadLatched_ = 0;
        vinputPadDirty_ = true;
    }
    const bool xinput = d.Kind == MSVI_KIND_XINPUT_PAD;
    ImGui::TextColored(kDim, xinput ? "XInput pad: Windows' XInput driver runs it, so XInput and GameInput games see an Xbox pad."
                                    : "GameInput pad: a plain HID game controller. GameInput, raw input, DirectInput and browsers see it;"
                                      " XInput does not.");
    ImGui::TextColored(kDim, "Hold a button with the mouse, drag sticks and triggers. Right-click a button or stick to keep it held.");

    // ---- the drawn controller, laid out in fractions of its width
    const float fs = ImGui::GetFontSize();
    const float W = std::clamp(ImGui::GetContentRegionAvail().x, fs * 18, fs * 30);
    const float H = W * 0.76f;
    const ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("pad", ImVec2(W, H), ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    auto P = [&](float u, float v) { return ImVec2(o.x + u * W, o.y + v * W); };

    enum Kind { Button, Stick, Trigger };
    struct Part { Kind kind; ImVec2 c; float r; uint16_t mask; int side; const char* label; ImVec4 color; };
    const ImVec4 grey(0.62f, 0.64f, 0.68f, 1);
    const Part parts[] = {
        { Trigger, P(0.22f, 0.04f), 0.09f * W, 0, 0, "LT", grey },
        { Trigger, P(0.78f, 0.04f), 0.09f * W, 0, 1, "RT", grey },
        { Button, P(0.22f, 0.104f), 0.10f * W, PadState::LeftShoulder, 0, "LB", grey },
        { Button, P(0.78f, 0.104f), 0.10f * W, PadState::RightShoulder, 0, "RB", grey },
        { Stick, P(0.255f, 0.33f), 0.062f * W, PadState::LeftThumb, 0, "L", grey },
        { Stick, P(0.625f, 0.47f), 0.062f * W, PadState::RightThumb, 1, "R", grey },
        { Button, P(0.375f, 0.432f), 0.021f * W, PadState::Up, 0, "", grey },
        { Button, P(0.375f, 0.508f), 0.021f * W, PadState::Down, 0, "", grey },
        { Button, P(0.337f, 0.47f), 0.021f * W, PadState::Left, 0, "", grey },
        { Button, P(0.413f, 0.47f), 0.021f * W, PadState::Right, 0, "", grey },
        { Button, P(0.745f, 0.388f), 0.027f * W, PadState::A, 0, "A", ImVec4(0.30f, 0.80f, 0.35f, 1) },
        { Button, P(0.80f, 0.33f), 0.027f * W, PadState::B, 0, "B", ImVec4(0.90f, 0.30f, 0.30f, 1) },
        { Button, P(0.69f, 0.33f), 0.027f * W, PadState::X, 0, "X", ImVec4(0.30f, 0.55f, 0.95f, 1) },
        { Button, P(0.745f, 0.272f), 0.027f * W, PadState::Y, 0, "Y", ImVec4(0.95f, 0.80f, 0.25f, 1) },
        { Button, P(0.43f, 0.33f), 0.018f * W, PadState::Back, 0, "", grey },
        { Button, P(0.57f, 0.33f), 0.018f * W, PadState::Start, 0, "", grey },
        { Button, P(0.50f, 0.235f), 0.042f * W, PadState::Guide, 0, "", grey },
    };
    auto hit = [&](const Part& pt, ImVec2 m) {
        if (pt.kind == Trigger || (pt.kind == Button && (pt.mask == PadState::LeftShoulder || pt.mask == PadState::RightShoulder)))
            return std::fabs(m.x - pt.c.x) < pt.r * 1.05f && std::fabs(m.y - pt.c.y) < W * 0.024f;
        const float dx = m.x - pt.c.x, dy = m.y - pt.c.y, r = pt.kind == Stick ? pt.r * 1.25f : pt.r * 1.15f;
        return dx * dx + dy * dy < r * r;
    };
    // Which part the left button went down on (kept while it is held).
    static int active = -1;
    const ImVec2 m = ImGui::GetMousePos();
    if (ImGui::IsItemActivated() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        active = -1;
        for (int i = 0; i < IM_ARRAYSIZE(parts); ++i)
            if (hit(parts[i], m)) active = i;
    }
    if (!ImGui::IsItemActive() || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) active = -1;
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        for (const Part& pt : parts)
            if (pt.kind != Trigger && hit(pt, m)) vinputPadLatched_ ^= pt.mask;

    PadState s = vinputPad_;
    s.buttons = vinputPadLatched_;
    s.lx = s.ly = s.rx = s.ry = 0;
    s.leftTrigger = s.rightTrigger = 0;
    if (active >= 0) {
        const Part& pt = parts[active];
        if (pt.kind == Button) s.buttons |= pt.mask;
        else if (pt.kind == Stick) {
            float dx = (m.x - pt.c.x) / pt.r, dy = (m.y - pt.c.y) / pt.r;
            const float len = std::sqrt(dx * dx + dy * dy);
            if (len > 1) { dx /= len; dy /= len; }
            (pt.side ? s.rx : s.lx) = (int16_t)(dx * 32767);
            (pt.side ? s.ry : s.ly) = (int16_t)(-dy * 32767); // XInput: up is positive
        } else {
            const float v = std::clamp((m.x - (pt.c.x - pt.r)) / (2 * pt.r), 0.0f, 1.0f);
            (pt.side ? s.rightTrigger : s.leftTrigger) = (uint8_t)(v * 255);
        }
    }
    vinputPad_ = s;

    // Body: one outline, Xbox-like: flat top between the shoulders, sides sweeping down
    // into the grips, an arch between the grips. The right half is cubic segments;
    // the left half is its mirror image.
    {
        static const float kRight[][6] = { // control 1, control 2, end (u, v); starts at the top centre
            { 0.56f, 0.165f, 0.60f, 0.165f, 0.645f, 0.163f },
            { 0.70f, 0.160f, 0.75f, 0.128f, 0.80f, 0.128f },
            { 0.87f, 0.128f, 0.915f, 0.18f, 0.935f, 0.26f },
            { 0.965f, 0.36f, 0.995f, 0.52f, 0.99f, 0.63f },
            { 0.985f, 0.735f, 0.905f, 0.75f, 0.865f, 0.715f },
            { 0.815f, 0.68f, 0.775f, 0.59f, 0.725f, 0.57f },
            { 0.66f, 0.548f, 0.57f, 0.545f, 0.50f, 0.545f },
        };
        std::vector<ImVec2> half{ ImVec2(0.50f, 0.165f) };
        for (const auto& c : kRight) {
            const ImVec2 p0 = half.back();
            for (int k = 1; k <= 12; ++k)
                half.push_back(ImBezierCubicCalc(p0, ImVec2(c[0], c[1]), ImVec2(c[2], c[3]), ImVec2(c[4], c[5]), k / 12.0f));
        }
        std::vector<ImVec2> outline;
        for (const ImVec2& q : half) outline.push_back(P(q.x, q.y));
        for (size_t k = half.size() - 1; k-- > 1;) outline.push_back(P(1.0f - half[k].x, half[k].y));
        dl->AddConcavePolyFilled(outline.data(), (int)outline.size(), Col(ImVec4(0.19f, 0.20f, 0.23f, 1)));
        dl->AddPolyline(outline.data(), (int)outline.size(), Col(ImVec4(0.62f, 0.66f, 0.74f, 0.9f)), ImDrawFlags_Closed, 2.0f);
    }
    // The d-pad's cross, under its four arms.
    {
        const ImVec2 c = P(0.375f, 0.47f);
        const float a = 0.059f * W, t = 0.021f * W;
        const ImU32 base = Col(ImVec4(0.12f, 0.12f, 0.14f, 1));
        dl->AddRectFilled(ImVec2(c.x - a, c.y - t), ImVec2(c.x + a, c.y + t), base, W * 0.006f);
        dl->AddRectFilled(ImVec2(c.x - t, c.y - a), ImVec2(c.x + t, c.y + a), base, W * 0.006f);
    }
    const ImU32 white = IM_COL32_WHITE, dark = Col(ImVec4(0.12f, 0.12f, 0.14f, 1));
    for (int i = 0; i < IM_ARRAYSIZE(parts); ++i) {
        const Part& pt = parts[i];
        const bool held = pt.mask && (s.buttons & pt.mask);
        const bool latched = pt.mask && (vinputPadLatched_ & pt.mask);
        const bool hov = hovered && active < 0 && hit(pt, m);
        if (pt.kind == Trigger) {
            const ImVec2 a(pt.c.x - pt.r, pt.c.y - W * 0.022f), b(pt.c.x + pt.r, pt.c.y + W * 0.022f);
            const float v = (pt.side ? s.rightTrigger : s.leftTrigger) / 255.0f;
            dl->AddRectFilled(a, b, dark, W * 0.014f);
            if (v > 0) dl->AddRectFilled(a, ImVec2(a.x + (b.x - a.x) * v, b.y), Col(kGood, 0.85f), W * 0.014f);
            dl->AddRect(a, b, Col(grey, hov ? 1.0f : 0.6f), W * 0.014f, 0, 1.5f);
            const ImVec2 ts = ImGui::CalcTextSize(pt.label);
            dl->AddText(ImVec2(pt.c.x - ts.x / 2, pt.c.y - ts.y / 2), white, pt.label);
        } else if (pt.mask == PadState::LeftShoulder || pt.mask == PadState::RightShoulder) {
            const ImVec2 a(pt.c.x - pt.r, pt.c.y - W * 0.02f), b(pt.c.x + pt.r, pt.c.y + W * 0.02f);
            dl->AddRectFilled(a, b, held ? Col(kGood, 0.85f) : Col(grey, hov ? 0.55f : 0.35f), W * 0.02f);
            dl->AddRect(a, b, latched ? Col(kWarn) : Col(ImVec4(0.62f, 0.66f, 0.74f, 0.9f)), W * 0.02f, 0, latched ? 2.0f : 1.5f);
            const ImVec2 ts = ImGui::CalcTextSize(pt.label);
            dl->AddText(ImVec2(pt.c.x - ts.x / 2, pt.c.y - ts.y / 2), white, pt.label);
        } else if (pt.kind == Stick) {
            const float x = (pt.side ? s.rx : s.lx) / 32767.0f, y = -(pt.side ? s.ry : s.ly) / 32767.0f;
            dl->AddCircleFilled(pt.c, pt.r * 1.25f, dark, 40); // the well, ringed like the real one
            dl->AddCircle(pt.c, pt.r * 1.25f, Col(ImVec4(0.62f, 0.66f, 0.74f, 0.6f)), 40, 1.5f);
            const ImVec2 k(pt.c.x + x * pt.r * 0.55f, pt.c.y + y * pt.r * 0.55f);
            dl->AddCircleFilled(k, pt.r * 0.8f, held ? Col(kGood, 0.85f) : Col(grey, hov ? 0.6f : 0.42f), 36);
            dl->AddCircle(k, pt.r * 0.8f, latched ? Col(kWarn) : Col(grey, 0.8f), 36, latched ? 2.0f : 1.0f);
            const ImVec2 ts = ImGui::CalcTextSize(pt.label);
            dl->AddText(ImVec2(k.x - ts.x / 2, k.y - ts.y / 2), white, pt.label);
        } else if (pt.mask == PadState::Guide) {
            // The Xbox button carries the pad's virtual number, the way the real one lights up.
            dl->AddCircleFilled(pt.c, pt.r, held ? Col(kGood, 0.85f) : dark, 40);
            dl->AddCircle(pt.c, pt.r, latched ? Col(kWarn) : Col(ImVec4(0.75f, 0.85f, 1.0f, hov ? 1.0f : 0.7f)), 40, 2.0f);
            char num[8];
            snprintf(num, sizeof(num), "%lu", d.Index);
            ImFont* font = ImGui::GetFont();
            const float size = fs * 1.6f;
            const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, num);
            dl->AddText(font, size, ImVec2(pt.c.x - ts.x / 2, pt.c.y - ts.y / 2), white, num);
        } else {
            const bool dpad = pt.mask <= PadState::Right;
            const ImU32 fill = held ? Col(pt.color, 1.0f) : Col(pt.color, hov ? 0.55f : dpad ? 0.35f : 0.3f);
            if (dpad) {
                if (held || hov) dl->AddRectFilled(ImVec2(pt.c.x - pt.r, pt.c.y - pt.r), ImVec2(pt.c.x + pt.r, pt.c.y + pt.r), fill, W * 0.006f);
                if (latched) dl->AddRect(ImVec2(pt.c.x - pt.r, pt.c.y - pt.r), ImVec2(pt.c.x + pt.r, pt.c.y + pt.r), Col(kWarn), W * 0.006f, 0, 2.0f);
            } else {
                dl->AddCircleFilled(pt.c, pt.r, fill, 32);
                if (latched) dl->AddCircle(pt.c, pt.r, Col(kWarn), 32, 2.0f);
            }
            if (*pt.label) {
                const ImVec2 ts = ImGui::CalcTextSize(pt.label);
                dl->AddText(ImVec2(pt.c.x - ts.x / 2, pt.c.y - ts.y / 2), white, pt.label);
            }
        }
    }
    if (hovered && active < 0) {
        for (const Part& pt : parts)
            if (pt.mask == PadState::Guide && hit(pt, m))
                ImGui::SetTooltip("Xbox button. The number is this virtual pad's (%s%02lu): it tells them apart.", KindPrefix(d.Kind), d.Index);
            else if (pt.mask == PadState::Back && hit(pt, m)) ImGui::SetTooltip("View (Back)");
            else if (pt.mask == PadState::Start && hit(pt, m)) ImGui::SetTooltip("Menu (Start)");
    }

    // Send on change (not every frame: the driver keeps the last report).
    if (vinputPadDirty_ || !SamePad(s, vinputPadSent_)) {
        if (vinput_.PadReport(d.Id, d.Kind, s)) {
            vinputPadSent_ = s;
            vinputPadDirty_ = false;
        } else {
            vinputError_ = vinput_.LastError();
        }
    }

    if (ImGui::Button("Release all")) vinputPadLatched_ = 0;
    ImGui::SameLine();
    const ULONG id = d.Id, kind = d.Kind;
    if (ImGui::Button("Demo")) {
        // After the countdown: some games only read pads while their window has the focus.
        QueueVInputAction("Pad demo", vinputDelay_, [id, kind, this](VInputClient& c) {
            for (int i = 0; i <= 180 && !vinputCancel_; ++i) {
                PadState p;
                const double a = i * 3.14159265 * 2 / 60;
                p.lx = (int16_t)(std::cos(a) * 30000);
                p.ly = (int16_t)(std::sin(a) * 30000);
                p.rx = (int16_t)(-std::cos(a) * 30000);
                p.ry = (int16_t)(std::sin(a) * 30000);
                p.leftTrigger = (uint8_t)(i * 255 / 180);
                if (!c.PadReport(id, kind, p)) return false;
                Sleep(16);
            }
            for (uint16_t b : { (uint16_t)PadState::A, (uint16_t)PadState::B, (uint16_t)PadState::X, (uint16_t)PadState::Y }) {
                PadState p;
                p.buttons = b;
                if (!c.PadReport(id, kind, p)) return false;
                Sleep(300);
                c.PadReport(id, kind, PadState{});
                Sleep(200);
            }
            return true;
        });
        vinputPadDirty_ = true; // the panel's state goes back afterwards
    }
    ImGui::SetItemTooltip("After the countdown: circles both sticks for 3 s, then presses A, B, X and Y.");

    // What Windows sent it: rumble (and how many output reports arrived).
    MSVI_OUTPUT_OUT out{};
    if (vinput_.PadOutput(d.Id, out)) {
        if (xinput && out.Writes && out.Length >= 6 && out.Data[0] == 3)
            ImGui::Text("Rumble from Windows: triggers %u%% / %u%%, motors %u%% / %u%%   (%lu reports)", out.Data[2], out.Data[3], out.Data[4],
                        out.Data[5], out.Writes);
        else if (out.Writes)
            ImGui::Text("Windows sent %lu output report(s); the last is %lu bytes.", out.Writes, out.Length);
        else
            ImGui::TextColored(kDim, xinput ? "No rumble from Windows yet." : "No output from Windows yet.");
    }
}

void App::DrawVirtualInput()
{
    if (!ImGui::Begin("Virtual Input")) { ImGui::End(); return; }
    RefreshVInput(false);
    const bool elevated = IsElevated();

    // ------------------------------------------------------------ driver status
    if (vinputState_ != VInputState::Ready) {
        if (vinputState_ == VInputState::AccessDenied || (!elevated && vinputState_ != VInputState::NotInstalled)) {
            ImGui::TextColored(kWarn, "The virtual input driver only accepts Administrators.");
        } else {
            ImGui::TextColored(kWarn, "The Splitseat virtual input driver is not installed.");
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
        const ULONG id = multiseat::IsPadKind(kind) ? vinput_.CreatePad(kind, (ULONG)vinputNewIndex_) : vinput_.Create(kind, (ULONG)vinputNewIndex_);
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
    if (ImGui::Button("+ XInput pad")) create(MSVI_KIND_XINPUT_PAD);
    ImGui::SetItemTooltip("An Xbox-style pad that Windows' XInput driver runs: XInput and GameInput games see it.");
    ImGui::SameLine();
    if (ImGui::Button("+ GameInput pad")) create(MSVI_KIND_GAMEINPUT_PAD);
    ImGui::SetItemTooltip("A plain HID game controller: GameInput, raw input, DirectInput and browsers see it; XInput does not.");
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
    if (vinputDevices_.empty()) ImGui::TextColored(kDim, "None yet. Each one appears to Windows as a separate HID keyboard, mouse or game pad.");
    for (auto& d : vinputDevices_) {
        ImGui::PushID((int)d.Id);
        const bool seatDevice = IsSeatDevice(d);
        if (seatDevice) {
            ImGui::BeginDisabled();
            ImGui::SmallButton("x");
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Splitseat's own: this seat's session uses it as its keyboard/mouse, and the devices\n"
                                  "assigned to the seat type into it. It exists while Splitseat is on and the seat is\n"
                                  "enabled; turning Splitseat off removes it.");
        } else if (ImGui::SmallButton("x")) {
            toRemove = d.Id;
        }
        ImGui::SameLine();
        const int node = FindVirtualDeviceNode(d);
        char label[128];
        if (seatDevice)
            snprintf(label, sizeof(label), "%s %s's %s (Splitseat's own)   (id %lu)", KindTag(d.Kind),
                     multiseat::SeatLabel((int)(d.Index - kSeatDeviceIndexBase)).c_str(), KindName(d.Kind), d.Id);
        else
            snprintf(label, sizeof(label), "%s Splitseat virtual %s %02lu   (id %lu)", KindTag(d.Kind),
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
    ImGui::SeparatorText(sel->Kind == MSVI_KIND_KEYBOARD ? "Keyboard" : sel->Kind == MSVI_KIND_MOUSE ? "Mouse"
                         : sel->Kind == MSVI_KIND_XINPUT_PAD ? "XInput pad" : "GameInput pad");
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

    if (multiseat::IsPadKind(sel->Kind)) {
        // ------------------------------------------------------------ pad
        ImGui::EndDisabled(); // the drawn pad stays live during a countdown
        DrawVirtualPad(*sel);
        ImGui::BeginDisabled(vinputBusy_);
    } else if (sel->Kind == MSVI_KIND_KEYBOARD) {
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
