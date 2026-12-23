// The device panel: the selected device, live. The Room page shows it beside the seats; the
// Advanced page's Device Inspector adds every detail.
//
// Live: the keys held on a keyboard, a mouse's path and buttons, a controller's buttons and sticks
// (all from Raw Input in this session: a keyboard or mouse routed to a seat while Splitseat is on
// does not reach it), and the level of each sound output and microphone.
#include "app.h"
#include "audio_probe.h"
#include "rawinput.h"
#include "ui_common.h"

#include <multiseat/xusb.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>

using namespace ui;
using multiseat::IdentityPolicy;
using multiseat::SharingMode;

namespace {

ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }
const ImVec4 kKey = { 0.20f, 0.21f, 0.25f, 1 };
const ImVec4 kWell = { 0.07f, 0.075f, 0.085f, 1 };
const ImVec4 kInUse = { 0.24f, 0.86f, 0.52f, 1 };

// An XInput controller's state, read from its own XUSB interface (multiseat/xusb.h): the one
// whose device is in 'ids' (the selected device and everything below it). Put into
// RawDeviceStats the way a DirectInput-style report reads: buttons 1-10 = A B X Y LB RB View
// Menu LS RS; X/Y left stick, Rx/Ry right, Z = left trigger minus right; Y grows downward;
// hat 0-7 from the d-pad. False: not an XInput device, or this session may not open it.
bool ReadXusbPad(const std::set<std::string>& ids, RawDeviceStats& out)
{
    namespace xusb = multiseat::xusb;
    static std::vector<xusb::Device> devices;
    static std::map<std::wstring, HANDLE> handles;
    static double nextList = 0;
    const double now = ImGui::GetTime();
    if (now >= nextList) { // controllers come and go: list them again every 2 s
        nextList = now + 2.0;
        devices = xusb::Enumerate();
        for (auto it = handles.begin(); it != handles.end();) {
            const bool present = std::any_of(devices.begin(), devices.end(), [&](const xusb::Device& d) { return d.path == it->first; });
            if (!present) { if (it->second != INVALID_HANDLE_VALUE) CloseHandle(it->second); it = handles.erase(it); }
            else ++it;
        }
    }
    for (const xusb::Device& d : devices) {
        if (!ids.count(d.instanceId)) continue;
        HANDLE& h = handles[d.path];
        if (!h || h == INVALID_HANDLE_VALUE) h = xusb::Open(d.path); // denied: another seat's (tried again on the next list)
        if (h == INVALID_HANDLE_VALUE) { handles.erase(d.path); return false; }
        xusb::State st;
        if (!xusb::ReadState(h, st)) { CloseHandle(h); handles.erase(d.path); return false; }
        const WORD b = st.buttons;
        static const WORD kOrder[10] = { 0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0040, 0x0080 };
        out.padButtons.clear();
        for (unsigned i = 0; i < 10; ++i)
            if (b & kOrder[i]) out.padButtons.push_back(i + 1);
        auto axis = [](SHORT v) { return std::max(-1.0f, v / 32767.0f); };
        out.axes[0] = axis(st.lx);
        out.axes[1] = -axis(st.ly);
        out.axes[2] = (st.leftTrigger - st.rightTrigger) / 255.0f;
        out.axes[3] = axis(st.rx);
        out.axes[4] = -axis(st.ry);
        out.axes[5] = 0;
        for (int i = 0; i < 5; ++i) out.hasAxis[i] = true;
        out.hasAxis[5] = false;
        const bool u = b & 0x1, dn = b & 0x2, l = b & 0x4, r = b & 0x8;
        out.hat = u && r ? 1 : dn && r ? 3 : dn && l ? 5 : u && l ? 7 : u ? 0 : r ? 2 : dn ? 4 : l ? 6 : -1;
        return true;
    }
    return false;
}

bool IsContainerKind(DeviceKind k) { return k == DeviceKind::Controller || k == DeviceKind::RootHub || k == DeviceKind::Hub; }
bool IsEndpointId(const std::string& id) { return audio::IsRenderEndpoint(id) || audio::IsCaptureEndpoint(id); }

struct Key { UINT vk; const char* label; float w; };
// A compact keyboard: enough to see which key is which.
const std::vector<std::vector<Key>>& KeyRows()
{
    static const std::vector<std::vector<Key>> rows = {
        { { VK_ESCAPE, "Esc", 1 }, { VK_F1, "F1", 1 }, { VK_F2, "F2", 1 }, { VK_F3, "F3", 1 }, { VK_F4, "F4", 1 }, { VK_F5, "F5", 1 }, { VK_F6, "F6", 1 },
          { VK_F7, "F7", 1 }, { VK_F8, "F8", 1 }, { VK_F9, "F9", 1 }, { VK_F10, "F10", 1 }, { VK_F11, "F11", 1 }, { VK_F12, "F12", 1 } },
        { { VK_OEM_3, "`", 1 }, { '1', "1", 1 }, { '2', "2", 1 }, { '3', "3", 1 }, { '4', "4", 1 }, { '5', "5", 1 }, { '6', "6", 1 }, { '7', "7", 1 },
          { '8', "8", 1 }, { '9', "9", 1 }, { '0', "0", 1 }, { VK_OEM_MINUS, "-", 1 }, { VK_OEM_PLUS, "=", 1 }, { VK_BACK, "Back", 1.8f } },
        { { VK_TAB, "Tab", 1.4f }, { 'Q', "Q", 1 }, { 'W', "W", 1 }, { 'E', "E", 1 }, { 'R', "R", 1 }, { 'T', "T", 1 }, { 'Y', "Y", 1 }, { 'U', "U", 1 },
          { 'I', "I", 1 }, { 'O', "O", 1 }, { 'P', "P", 1 }, { VK_OEM_4, "[", 1 }, { VK_OEM_6, "]", 1 }, { VK_OEM_5, "\\", 1.4f } },
        { { VK_CAPITAL, "Caps", 1.7f }, { 'A', "A", 1 }, { 'S', "S", 1 }, { 'D', "D", 1 }, { 'F', "F", 1 }, { 'G', "G", 1 }, { 'H', "H", 1 }, { 'J', "J", 1 },
          { 'K', "K", 1 }, { 'L', "L", 1 }, { VK_OEM_1, ";", 1 }, { VK_OEM_7, "'", 1 }, { VK_RETURN, "Enter", 2.1f } },
        { { VK_LSHIFT, "Shift", 2.2f }, { 'Z', "Z", 1 }, { 'X', "X", 1 }, { 'C', "C", 1 }, { 'V', "V", 1 }, { 'B', "B", 1 }, { 'N', "N", 1 }, { 'M', "M", 1 },
          { VK_OEM_COMMA, ",", 1 }, { VK_OEM_PERIOD, ".", 1 }, { VK_OEM_2, "/", 1 }, { VK_RSHIFT, "Shift", 2.6f } },
        { { VK_LCONTROL, "Ctrl", 1.4f }, { VK_LWIN, "Win", 1.2f }, { VK_LMENU, "Alt", 1.2f }, { VK_SPACE, "", 6.2f }, { VK_RMENU, "Alt", 1.2f },
          { VK_RCONTROL, "Ctrl", 1.4f }, { VK_LEFT, "<", 1 }, { VK_UP, "^", 1 }, { VK_DOWN, "v", 1 }, { VK_RIGHT, ">", 1 } },
    };
    return rows;
}

std::string KeyName(UINT vk)
{
    for (const auto& row : KeyRows())
        for (const Key& k : row)
            if (k.vk == vk && k.label[0]) return k.vk == VK_LSHIFT ? "Left Shift" : k.vk == VK_RSHIFT ? "Right Shift" : k.label;
    if (vk == VK_SPACE) return "Space";
    const UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    char name[64] = {};
    if (sc && GetKeyNameTextA((LONG)(sc << 16), name, sizeof(name))) return name;
    char hex[16];
    snprintf(hex, sizeof(hex), "0x%02X", vk);
    return hex;
}

// A level bar with its recent history as a small graph.
void LevelBar(const std::deque<float>& history, float level, const ImVec4& col)
{
    const float fs = ImGui::GetFontSize();
    const float w = ImGui::GetContentRegionAvail().x, h = fs * 2.2f;
    const ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + w, a.y + h);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, b, Col(kWell), fs * 0.3f);
    const int n = (int)history.size();
    const float bw = (w - fs * 0.4f) / 90.0f;
    for (int i = 0; i < n; ++i) {
        const float v = std::sqrt(std::clamp(history[i], 0.0f, 1.0f)); // closer to how loud it sounds
        const float x = b.x - fs * 0.2f - (n - i) * bw;
        dl->AddRectFilled(ImVec2(x, b.y - fs * 0.2f - v * (h - fs * 0.4f)), ImVec2(x + bw * 0.7f, b.y - fs * 0.2f), Col(v > 0.9f ? kWarn : col, 0.85f));
    }
    ImGui::Dummy(ImVec2(w, h));
    const float db = level > 0.0001f ? 20.0f * std::log10(level) : -90.0f;
    ImGui::TextColored(kDim, level > 0.001f ? "Peak %.0f dB" : "Silent", db);
}

} // namespace

// ------------------------------------------------------------------ live view

void App::DrawLiveView(int idx)
{
    const float fs = ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const Feed f = EffectiveFeed(idx);
    const ImVec4 accent = f.owner >= 0 ? seats_[f.owner].color : kSeatColors[0];
    const uint32_t kinds = functions_.count(idx) ? functions_.at(idx) : 0;

    // Raw Input from this device (its HID collections are below it in the tree).
    std::vector<const RawDeviceStats*> raw;
    for (const auto& [h, st] : g_rawInput.devices)
        for (int i = tree_.Find(st.instanceId); i >= 0; i = tree_.nodes[i].parent)
            if (i == idx) { raw.push_back(&st); break; }
    const bool routedAway = IsOn() && f.owner > 0;
    auto noInputNote = [&](const char* what) {
        ImGui::PushTextWrapPos(0.0f);
        if (routedAway && raw.empty())
            ImGui::TextColored(kDim, "Its input goes to %s while Splitseat is on, so it does not show here.", seats_[f.owner].name.c_str());
        else
            ImGui::TextColored(kDim, "%s: it shows here.", what);
        ImGui::PopTextWrapPos();
    };

    if (kinds & KindBit(DeviceKind::Keyboard)) {
        std::set<UINT> down;
        for (auto* st : raw) down.insert(st->keysDown.begin(), st->keysDown.end());
        const float w = ImGui::GetContentRegionAvail().x;
        const ImVec2 a = ImGui::GetCursorScreenPos();
        const float pad = fs * 0.35f, gap = std::max(2.0f, fs * 0.12f), keyH = fs * 1.15f;
        const auto& rows = KeyRows();
        dl->AddRectFilled(a, ImVec2(a.x + w, a.y + pad * 2 + rows.size() * (keyH + gap) - gap), Col(kWell), fs * 0.35f);
        float y = a.y + pad;
        for (const auto& row : rows) {
            float units = 0;
            for (const Key& k : row) units += k.w;
            const float unit = (w - pad * 2 - gap * (row.size() - 1)) / units;
            float x = a.x + pad;
            for (const Key& k : row) {
                const float kw = unit * k.w;
                const bool on = down.count(k.vk) > 0;
                dl->AddRectFilled(ImVec2(x, y), ImVec2(x + kw, y + keyH), Col(on ? accent : kKey), fs * 0.18f);
                if (k.label[0] && ImGui::CalcTextSize(k.label).x < kw - 2) {
                    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.72f);
                    const ImVec2 ts = ImGui::CalcTextSize(k.label);
                    dl->AddText(ImVec2(x + (kw - ts.x) * 0.5f, y + (keyH - ts.y) * 0.5f), on ? IM_COL32(10, 10, 12, 255) : Col(kDim), k.label);
                    ImGui::PopFont();
                }
                x += kw + gap;
            }
            y += keyH + gap;
        }
        ImGui::Dummy(ImVec2(w, y - a.y - gap + pad));
        if (!down.empty()) {
            std::string held;
            for (UINT vk : down) held += (held.empty() ? "" : ", ") + KeyName(vk);
            ImGui::TextWrapped("Held: %s", held.c_str());
        } else {
            noInputNote("Press a key on it");
        }
    }

    if (kinds & KindBit(DeviceKind::Mouse)) {
        const double now = ImGui::GetTime();
        const float w = ImGui::GetContentRegionAvail().x, h = std::max(fs * 14.0f, w * 0.62f);
        const ImVec2 a = ImGui::GetCursorScreenPos(), c(a.x + w * 0.5f, a.y + h * 0.5f);
        dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), Col(kWell), fs * 0.35f);
        unsigned buttons = 0;
        bool wheel = false;
        const RawDeviceStats* path = nullptr;
        for (auto* st : raw) {
            buttons |= st->buttons;
            wheel |= now - st->wheelTime < 0.3;
            if (!st->trail.empty() && (!path || st->trail.back().t > path->trail.back().t)) path = st;
        }
        dl->PushClipRect(a, ImVec2(a.x + w, a.y + h), true);
        if (path) {
            // The last two seconds of its path, centred on where it is now, zoomed so it fits (the
            // zoom eases, so it does not jump), fading out.
            const auto& tr = path->trail;
            const float ox = tr.back().x, oy = tr.back().y;
            float extent = 50.0f;
            for (size_t i = 0; i < tr.size(); ++i)
                if (now - tr[i].t <= 2.0) extent = std::max(extent, std::max(std::fabs(tr[i].x - ox), std::fabs(tr[i].y - oy)));
            const float want = std::min(w, h) * 0.45f / extent;
            mouseZoom_ = mouseZoom_ <= 0 ? want : mouseZoom_ + (want - mouseZoom_) * 0.15f;
            for (size_t i = 1; i < tr.size(); ++i) {
                const double age = now - tr[i].t;
                if (age > 2.0) continue;
                const ImVec2 p0(c.x + (tr[i - 1].x - ox) * mouseZoom_, c.y + (tr[i - 1].y - oy) * mouseZoom_);
                const ImVec2 p1(c.x + (tr[i].x - ox) * mouseZoom_, c.y + (tr[i].y - oy) * mouseZoom_);
                dl->AddLine(p0, p1, Col(accent, (float)(1.0 - age / 2.0)), std::max(1.5f, fs * 0.14f));
            }
            dl->AddCircleFilled(c, fs * 0.35f, Col(now - tr.back().t < 0.5 ? accent : kDim));
        }
        dl->PopClipRect();
        ImGui::Dummy(ImVec2(w, h));
        // Buttons: the main three, the side buttons (mouse 4 and 5) and the wheel.
        struct B { const char* label; int bit; };
        static const B kButtons[6] = { { "Left", 0 }, { "Middle", 2 }, { "Right", 1 }, { "Back (4)", 3 }, { "Forward (5)", 4 }, { "Wheel", -1 } };
        const float gap = fs * 0.3f, bw = (w - gap * 2) / 3;
        const ImVec2 p = ImGui::GetCursorScreenPos();
        for (int i = 0; i < 6; ++i) {
            const bool on = kButtons[i].bit >= 0 ? (buttons >> kButtons[i].bit) & 1 : wheel;
            const ImVec2 q(p.x + (i % 3) * (bw + gap), p.y + (i / 3) * (fs * 1.4f + gap));
            dl->AddRectFilled(q, ImVec2(q.x + bw, q.y + fs * 1.4f), Col(on ? accent : kKey), fs * 0.25f);
            const ImVec2 ts = ImGui::CalcTextSize(kButtons[i].label);
            dl->AddText(ImVec2(q.x + (bw - ts.x) * 0.5f, q.y + fs * 0.2f), on ? IM_COL32(10, 10, 12, 255) : Col(kDim), kButtons[i].label);
        }
        ImGui::Dummy(ImVec2(w, fs * 2.8f + gap * 2));
        if (!path) noInputNote("Move it");
    }

    if (kinds & KindBit(DeviceKind::Gamepad)) {
        const RawDeviceStats* pad = nullptr;
        for (auto* st : raw)
            if (!st->preparsed.empty()) pad = st;
        // An XInput controller (Windows' xinputhid or xusb22 runs it) sends no raw input: read it
        // through XInput, in the same shape (DirectInput button numbers, Xbox-style axes).
        static RawDeviceStats xpad;
        bool viaXInput = false;
        if (!pad) {
            std::set<std::string> ids;
            std::vector<int> stack{ idx };
            while (!stack.empty()) {
                const int i = stack.back();
                stack.pop_back();
                ids.insert(tree_.nodes[i].instanceId);
                for (int c : tree_.nodes[i].children) stack.push_back(c);
            }
            if (ReadXusbPad(ids, xpad)) {
                pad = &xpad;
                viaXInput = true;
            }
        }
        // A controller drawn at its own proportions, centred in the panel.
        const float avail = ImGui::GetContentRegionAvail().x;
        const float w = std::min(avail, fs * 20.0f), h = w * 0.62f, k = w / 20.0f; // k: one "unit" of the drawing
        const ImVec2 a(ImGui::GetCursorScreenPos().x + (avail - w) * 0.5f, ImGui::GetCursorScreenPos().y);
        auto P = [&](float x, float y) { return ImVec2(a.x + x * k, a.y + y * k); };
        auto held = [&](unsigned b) { return pad && std::find(pad->padButtons.begin(), pad->padButtons.end(), b) != pad->padButtons.end(); };
        // Axes. Xbox-style (X/Y left, Rx/Ry right, Z = both triggers: left one way, right the other)
        // or DualShock-style (X/Y left, Z/Rz right, Rx/Ry the triggers).
        float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
        if (pad) {
            lx = pad->axes[0]; ly = pad->axes[1];
            if (pad->hasAxis[5]) {
                rx = pad->axes[2]; ry = pad->axes[5];
                lt = pad->hasAxis[3] ? (pad->axes[3] + 1) * 0.5f : 0;
                rt = pad->hasAxis[4] ? (pad->axes[4] + 1) * 0.5f : 0;
            } else {
                rx = pad->axes[3]; ry = pad->axes[4];
                lt = std::max(0.0f, pad->axes[2]);
                rt = std::max(0.0f, -pad->axes[2]);
            }
        }
        // Triggers (fill = how far pressed) and bumpers above the body.
        auto trigger = [&](float x, float v, const char* label) {
            const ImVec2 t0 = P(x, 0.2f), t1 = P(x + 3.2f, 2.2f);
            dl->AddRectFilled(t0, t1, Col(kKey), k * 0.5f);
            if (v > 0.02f) dl->AddRectFilled(ImVec2(t0.x, t1.y - (t1.y - t0.y) * v), t1, Col(accent), k * 0.5f);
            const ImVec2 ts = ImGui::CalcTextSize(label);
            dl->AddText(ImVec2((t0.x + t1.x - ts.x) * 0.5f, (t0.y + t1.y - ts.y) * 0.5f), v > 0.5f ? IM_COL32(10, 10, 12, 255) : Col(kDim), label);
        };
        trigger(2.0f, lt, "LT");
        trigger(14.8f, rt, "RT");
        dl->AddRectFilled(P(1.6f, 2.6f), P(6.0f, 3.5f), Col(held(5) ? accent : kKey), k * 0.4f);   // LB
        dl->AddRectFilled(P(14.0f, 2.6f), P(18.4f, 3.5f), Col(held(6) ? accent : kKey), k * 0.4f); // RB
        // Body.
        dl->AddRectFilled(P(0.6f, 3.6f), P(19.4f, 10.0f), Col(ImVec4(0.12f, 0.125f, 0.145f, 1)), k * 3.0f);
        dl->AddCircleFilled(P(4.0f, 10.0f), k * 2.4f, Col(ImVec4(0.12f, 0.125f, 0.145f, 1)));  // grips
        dl->AddCircleFilled(P(16.0f, 10.0f), k * 2.4f, Col(ImVec4(0.12f, 0.125f, 0.145f, 1)));
        // Sticks (ring lit when clicked in: buttons 9 and 10).
        auto stick = [&](ImVec2 c, float x, float y, bool click) {
            const float r = k * 1.5f;
            dl->AddCircleFilled(c, r, Col(kKey));
            dl->AddCircle(c, r, Col(click ? accent : kDim, click ? 1.0f : 0.6f), 24, click ? 2.5f : 1.2f);
            const bool moved = std::fabs(x) > 0.15f || std::fabs(y) > 0.15f;
            dl->AddCircleFilled(ImVec2(c.x + x * r * 0.75f, c.y + y * r * 0.75f), k * 0.7f, Col(moved ? accent : ImVec4(0.42f, 0.43f, 0.47f, 1)));
        };
        stick(P(4.6f, 5.9f), lx, ly, held(9));
        stick(P(12.6f, 8.6f), rx, ry, held(10));
        // D-pad from the hat switch.
        static const int kHatDir[8][2] = { { 0, -1 }, { 1, -1 }, { 1, 0 }, { 1, 1 }, { 0, 1 }, { -1, 1 }, { -1, 0 }, { -1, -1 } };
        const ImVec2 dc = P(7.4f, 8.6f);
        for (int d = 0; d < 4; ++d) {
            const int dx = d == 1 ? 1 : d == 3 ? -1 : 0, dy = d == 0 ? -1 : d == 2 ? 1 : 0;
            bool on = false;
            if (pad && pad->hat >= 0) on = (dx && kHatDir[pad->hat][0] == dx) || (dy && kHatDir[pad->hat][1] == dy);
            const ImVec2 q(dc.x + dx * k * 0.8f, dc.y + dy * k * 0.8f);
            dl->AddRectFilled(ImVec2(q.x - k * 0.42f, q.y - k * 0.42f), ImVec2(q.x + k * 0.42f, q.y + k * 0.42f), Col(on ? accent : kKey), k * 0.12f);
        }
        // Face buttons: A B X Y (buttons 1-4), View and Menu (7, 8).
        struct F { unsigned b; const char* label; float x, y; };
        static const F kFace[4] = { { 1, "A", 15.6f, 7.0f }, { 2, "B", 17.0f, 5.6f }, { 3, "X", 14.2f, 5.6f }, { 4, "Y", 15.6f, 4.2f } };
        for (const F& fb : kFace) {
            const bool on = held(fb.b);
            dl->AddCircleFilled(P(fb.x, fb.y), k * 0.62f, Col(on ? accent : kKey));
            const ImVec2 ts = ImGui::CalcTextSize(fb.label);
            dl->AddText(ImVec2(P(fb.x, fb.y).x - ts.x * 0.5f, P(fb.x, fb.y).y - ts.y * 0.5f), on ? IM_COL32(10, 10, 12, 255) : Col(kDim), fb.label);
        }
        dl->AddRectFilled(P(8.4f, 5.4f), P(9.3f, 6.0f), Col(held(7) ? accent : kKey), k * 0.25f);   // View
        dl->AddRectFilled(P(10.7f, 5.4f), P(11.6f, 6.0f), Col(held(8) ? accent : kKey), k * 0.25f);  // Menu
        ImGui::Dummy(ImVec2(avail, h + k));
        // Anything else pressed (other buttons than an Xbox controller's).
        std::string other;
        if (pad)
            for (unsigned b : pad->padButtons)
                if (b > 10) other += (other.empty() ? "" : ", ") + std::to_string(b);
        if (!other.empty()) ImGui::TextColored(kDim, "Also held: button %s", other.c_str());
        if (const int player = ControllerPlayer(tree_.nodes[idx].instanceId); player > 0)
            ImGui::TextColored(kGood, "Player %d in %s", player, f.owner >= 0 ? seats_[f.owner].name.c_str() : "its seat");
        if (viaXInput) ImGui::TextColored(kDim, "Read from its XInput interface (it sends no raw input).");
        if (!pad) noInputNote("Press a button on it");
    }

    // Sound: each output's and microphone's level.
    std::vector<int> endpoints;
    if (IsEndpointId(tree_.nodes[idx].instanceId)) endpoints.push_back(idx);
    else if (!IsContainerKind(tree_.nodes[idx].kind)) {
        std::vector<int> stack{ idx };
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            if (i != idx && IsEndpointId(tree_.nodes[i].instanceId)) endpoints.push_back(i);
            for (int c : tree_.nodes[i].children) stack.push_back(c);
        }
    }
    for (int e : endpoints) {
        const std::string& id = tree_.nodes[e].instanceId;
        const bool mic = audio::IsCaptureEndpoint(id);
        ImGui::PushID(e);
        if (endpoints.size() > 1 || e != idx) ImGui::TextUnformatted(tree_.nodes[e].name.c_str());
        static const std::deque<float> kNone;
        auto h = levelHistory_.find(id);
        LevelBar(h != levelHistory_.end() ? h->second : kNone, audio::Level(id), mic ? kInUse : accent);
        if (!mic) {
            ImGui::SameLine();
            const bool playing = audio::IsPlaying(id);
            ImGui::BeginDisabled(playing);
            if (ImGui::SmallButton(playing ? "Playing..." : "Play test sound")) audio::PlayChime(id);
            ImGui::EndDisabled();
        } else {
            ImGui::SameLine();
            ImGui::TextColored(kDim, "(listening while selected)");
        }
        ImGui::PopID();
    }
    if (!endpoints.empty()) {
        const std::string err = audio::LastError();
        if (!err.empty()) ImGui::TextColored(kWarn, "%s", err.c_str());
    }
}

// ------------------------------------------------------------------ the panel

void App::DrawDevicePanel(bool details)
{
    const float fs = ImGui::GetFontSize();
    if (selected_.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kDim, "Click a device to see it work: the keys you press, the mouse's moves, a controller's buttons, "
                                 "the sound coming out. Here you also set how it is recognised and shared.");
        ImGui::PopTextWrapPos();
        return;
    }
    const int idx = tree_.Find(selected_);
    ImGui::PushTextWrapPos(0.0f);
    if (idx < 0) {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15f);
        ImGui::TextUnformatted(DeviceLabel(selected_).c_str());
        ImGui::PopFont();
        ImGui::TextColored(kDim, "Not connected now.");
        if (auto it = assigned_.find(selected_); it != assigned_.end()) {
            ImGui::Text("It keeps %s and goes back to it when plugged in.", seats_[it->second].name.c_str());
            if (ImGui::Button("Forget it")) { Assign(selected_, -1); selected_.clear(); }
        }
        ImGui::PopTextWrapPos();
        return;
    }
    const DeviceNode& n = tree_.nodes[idx];
    const Feed f = EffectiveFeed(idx);

    // ---- header
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15f);
    ImGui::TextUnformatted(DisplayName(idx).c_str());
    ImGui::PopFont();
    {
        std::string sub = IsEndpointId(n.instanceId) ? (audio::IsCaptureEndpoint(n.instanceId) ? "Microphone" : "Sound output")
                                                     : functions_.count(idx) ? FunctionsText(idx) : DeviceKindName(n.kind);
        if (!n.vidPid.empty()) sub += "  ·  " + n.vidPid;
        if (const std::string port = PortText(idx); !port.empty()) sub += "  ·  " + port;
        ImGui::TextColored(kDim, "%s", sub.c_str());
    }

    // ---- in use, and its seat
    {
        const bool active = DeviceActive(idx);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetFrameHeight();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (active) dl->AddCircleFilled(ImVec2(p.x + fs * 0.4f, p.y + h * 0.5f), fs * 0.3f, Col(kInUse));
        else dl->AddCircle(ImVec2(p.x + fs * 0.4f, p.y + h * 0.5f), fs * 0.28f, Col(kDim), 12, 1.2f);
        ImGui::Dummy(ImVec2(fs * 0.9f, h));
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(active ? "In use now" : "Quiet");
        ImGui::SameLine();
        const std::string current = f.owner >= 0 ? seats_[f.owner].name + (f.inherited ? " (via " + DeviceLabel(f.fromId) + ")" : "") : "Not assigned";
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (f.owner >= 0) ImGui::PushStyleColor(ImGuiCol_Text, seats_[f.owner].color);
        const bool combo = ImGui::BeginCombo("##seat", current.c_str());
        if (f.owner >= 0) ImGui::PopStyleColor();
        if (combo) {
            for (int s = 0; s < seatCount_; ++s) {
                ImGui::PushStyleColor(ImGuiCol_Text, seats_[s].color);
                if (ImGui::Selectable(seats_[s].name.c_str(), f.owner == s)) DropDevice(n.instanceId, s);
                ImGui::PopStyleColor();
            }
            if (ImGui::Selectable("Not assigned: every seat can use it", f.owner < 0)) Assign(n.instanceId, -1);
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("Which seat this device belongs to. Or drag its tile onto a seat.");
    }

    ImGui::Spacing();
    DrawLiveView(idx);

    // ---- recognised by (USB devices: the others keep their identity anyway)
    if (n.instanceId.rfind("USB\\", 0) == 0 && !IsContainerKind(n.kind)) {
        ImGui::SeparatorText("Recognised by");
        DevicePolicy& pol = policy_[n.instanceId];
        const bool serial = pol.identity == IdentityPolicy::FollowDevice;
        const float bw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        auto choice = [&](const char* id, const char* text, bool on, bool isSerial, bool enabled) {
            ImGui::BeginDisabled(!enabled);
            ImGui::PushStyleColor(ImGuiCol_Button, on ? ImVec4(0.26f, 0.28f, 0.34f, 1) : ImVec4(0.13f, 0.14f, 0.17f, 1));
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const bool clicked = ImGui::Button(id, ImVec2(bw, ImGui::GetFrameHeight() * 1.3f));
            ImGui::PopStyleColor();
            const float h = ImGui::GetFrameHeight() * 1.3f;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            IdentityIcon(dl, isSerial, ImVec2(p.x + fs * 0.9f, p.y + h * 0.5f), fs * 0.95f, Col(on ? ImVec4(1, 1, 1, 1) : kDim));
            dl->AddText(ImVec2(p.x + fs * 1.8f, p.y + (h - fs) * 0.5f), Col(on ? ImVec4(1, 1, 1, 1) : kDim), text);
            ImGui::EndDisabled();
            return clicked;
        };
        if (choice("##serial", "This device", serial && n.hasSerial, true, n.hasSerial)) pol.identity = IdentityPolicy::FollowDevice;
        ImGui::SetItemTooltip(n.hasSerial ? "By its serial number: it keeps its seat on any USB port." : "It has no serial number, so only its port can tell it apart.");
        ImGui::SameLine();
        if (choice("##port", "Its USB port", !serial || !n.hasSerial, false, true)) pol.identity = IdentityPolicy::FollowPort;
        ImGui::SetItemTooltip("By the port it is plugged into: another device in that port takes its seat.");
        ImGui::TextColored(kDim, "%s", !n.hasSerial ? "No serial number: moving it to another port makes it a new device."
                                       : serial ? "Plug it in anywhere: it stays with its seat."
                                                : "Whatever is plugged into this port gets its seat.");
    }

    // ---- how it is shared (set where it is assigned)
    if (f.owner >= 0) {
        ImGui::SeparatorText("How it is shared");
        if (f.inherited) {
            ImGui::TextColored(kDim, "It follows %s; its sharing is set there.", DeviceLabel(f.fromId).c_str());
            if (ImGui::SmallButton("Show it")) selected_ = f.fromId;
        } else {
            DevicePolicy& pol = policy_[n.instanceId];
            const uint32_t kinds = DeviceKinds(idx);
            float lastRight = -1; // right edge of the previous button: the next one joins its line if it fits
            const float lineEnd = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
            for (int m = 0; m < IM_ARRAYSIZE(kModes); ++m) {
                if (!(kModes[m].kinds & kinds) && m != (int)pol.mode) continue;
                const bool on = (int)pol.mode == m;
                const float w = ImGui::CalcTextSize(kModes[m].name).x + fs * (m ? 2.4f : 1.2f);
                if (lastRight >= 0 && lastRight + ImGui::GetStyle().ItemSpacing.x + w <= lineEnd) ImGui::SameLine();
                ImGui::PushID(m);
                ImGui::PushStyleColor(ImGuiCol_Button, on ? ImVec4(seats_[f.owner].color.x * 0.4f, seats_[f.owner].color.y * 0.4f, seats_[f.owner].color.z * 0.4f, 1)
                                                         : ImVec4(0.15f, 0.16f, 0.19f, 1));
                const ImVec2 p = ImGui::GetCursorScreenPos();
                if (ImGui::Button("##mode", ImVec2(w, ImGui::GetFrameHeight()))) pol.mode = (SharingMode)m;
                ImGui::PopStyleColor();
                float tx = p.x + fs * 0.6f;
                if (m) {
                    ModeIcon(ImGui::GetWindowDrawList(), (SharingMode)m, ImVec2(p.x + fs * 0.9f, p.y + ImGui::GetFrameHeight() * 0.5f), fs * 0.85f, IM_COL32_WHITE);
                    tx = p.x + fs * 1.8f;
                }
                ImGui::GetWindowDrawList()->AddText(ImVec2(tx, p.y + ImGui::GetStyle().FramePadding.y), Col(on ? ImVec4(1, 1, 1, 1) : kDim), kModes[m].name);
                lastRight = ImGui::GetItemRectMax().x;
                if (ImGui::BeginItemTooltip()) {
                    ImGui::PushTextWrapPos(fs * 26);
                    ImGui::TextUnformatted(kModes[m].summary);
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }
                ImGui::PopID();
            }
            const ModeInfo& mi = kModes[(int)pol.mode];
            if (mi.shares) {
                ImGui::TextUnformatted("Also feeds:");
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
                if (pol.mode == SharingMode::SplitKeys) ImGui::TextColored(kDim, "The key map editor is not built yet; until then every key goes to the owner.");
            }
        }
    }

    // ---- monitors: show the number
    if (n.kind == DeviceKind::Monitor) {
        ImGui::Spacing();
        DrawIdentifyControls(idx);
    }

    if (details && ImGui::CollapsingHeader("Device details", ImGuiTreeNodeFlags_DefaultOpen)) {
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
            row("Serial number", n.hasSerial ? "yes: recognised on any port" : "none: recognised by its port");
            ImGui::EndTable();
        }
    }
    ImGui::PopTextWrapPos();
}

void App::DrawDeviceWindow()
{
    if (!ImGui::Begin("Device")) { ImGui::End(); return; }
    if (!selected_.empty()) {
        const float fs = ImGui::GetFontSize();
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - fs * 1.4f);
        if (ImGui::SmallButton("x")) selected_.clear();
        ImGui::SetItemTooltip("Close: select nothing");
        ImGui::SetCursorPosY(ImGui::GetStyle().WindowPadding.y);
    }
    DrawDevicePanel(false);
    ImGui::End();
}

void App::DrawInspector()
{
    if (!ImGui::Begin("Device Inspector")) { ImGui::End(); return; }
    DrawDevicePanel(true);
    ImGui::End();
}

void App::DrawSeatDropTargets()
{
    if (!ImGui::Begin("Drop onto a seat")) { ImGui::End(); return; }
    const float fs = ImGui::GetFontSize();
    ImGui::TextColored(kDim, "Drag any device or hub from the tree, or a tile, onto a seat.");
    std::vector<int> counts(seatCount_ + 1, 0);
    for (const auto& [id, seat] : assigned_)
        if (seat >= 0 && seat < seatCount_) ++counts[seat];
    const std::vector<RoomTile> tiles = CollectRoomTiles();
    const ImGuiPayload* dragging = ImGui::GetDragDropPayload();
    const bool draggingDevice = dragging && dragging->IsDataType(kDevicePayload);
    const float gap = fs * 0.6f;
    for (int s = -1; s < seatCount_; ++s) {
        const ImVec4 c = s >= 0 ? seats_[s].color : kDim;
        ImGui::PushID(s);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(c.x, c.y, c.z, s >= 0 ? 1.0f : 0.5f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, s >= 0 ? ImVec4(0.13f, 0.14f, 0.17f, 1) : ImVec4(0.10f, 0.105f, 0.12f, 1));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, fs * 0.4f);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.5f);
        ImGui::BeginChild("drop", ImVec2(ImGui::GetContentRegionAvail().x, 0),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);
        {
            const ImVec2 a = ImGui::GetCursorScreenPos();
            const float w = ImGui::GetContentRegionAvail().x, h = fs * 1.4f;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(ImVec2(a.x, a.y + h * 0.5f - fs * 0.3f), ImVec2(a.x + fs * 0.6f, a.y + h * 0.5f + fs * 0.3f), Col(c), fs * 0.12f);
            dl->AddText(ImVec2(a.x + fs * 1.0f, a.y + (h - fs) * 0.5f), IM_COL32_WHITE, s >= 0 ? seats_[s].name.c_str() : "Not assigned");
            char right[48];
            if (s >= 0) snprintf(right, sizeof(right), "%d assigned", counts[s]);
            else snprintf(right, sizeof(right), "every seat can use these");
            dl->AddText(ImVec2(a.x + w - ImGui::CalcTextSize(right).x, a.y + (h - fs) * 0.5f), Col(kDim), right);
            ImGui::Dummy(ImVec2(w, h));
        }
        const float tw = ImGui::GetContentRegionAvail().x;
        const int perLine = std::max(1, (int)((tw + gap) / (fs * 13 + gap)));
        const float tileW = (tw - gap * (perLine - 1)) / perLine;
        int n = 0;
        for (const RoomTile& t : tiles) {
            if (t.seat != s) continue;
            if (n++ % perLine) ImGui::SameLine(0, gap); // a row is as tall as its tallest tile
            ImGui::BeginGroup();
            DrawDeviceTile(t, tileW);
            ImGui::EndGroup();
        }
        if (!n) ImGui::TextColored(kDim, draggingDevice ? "Drop it here." : "Nothing yet.");
        ImGui::EndChild();
        if (draggingDevice && ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()))
            ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), Col(c), fs * 0.4f, 0, 3.0f);
        DeviceDropTarget(s);
        ImGui::PopID();
    }
    ImGui::End();
}
