// The app's shell and its Room page.
//
// Shell: a top bar with the one big Start/Stop button and what the seats are doing, a sidebar
// of pages (Room, Screens, Network, Apps, Advanced), and per page a dockspace holding that
// page's windows. The other pages' dockspaces are kept alive but hidden, so their windows keep
// their place (and their Draw functions keep running, hidden).
//
// Room: the monitors as Windows has them, each seat's screen area in its colour; a tile per
// seat; and every keyboard, mouse, controller and sound device as a chip joined to its seat by
// a line in that seat's colour. Drag a chip onto a seat (here or in the Seats cards below) to
// assign it; right-click it for the rest.
#include "app.h"
#include "ui_common.h"

#include <imgui_internal.h> // DockBuilder
#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace ui;

namespace {

constexpr uint32_t Bit(DeviceKind k) { return 1u << (int)k; }

DeviceKind MainKind(uint32_t f)
{
    for (DeviceKind k : { DeviceKind::Keyboard, DeviceKind::Mouse, DeviceKind::Gamepad, DeviceKind::Audio, DeviceKind::Monitor, DeviceKind::Hid })
        if (f & Bit(k)) return k;
    return DeviceKind::UsbDevice;
}

float LabelWidth(float fs) { return fs * 7.5f; } // the group names left of the device chips

bool IsHubKind(DeviceKind k) { return k == DeviceKind::Controller || k == DeviceKind::RootHub || k == DeviceKind::Hub; }

ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }
ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t) { return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, 1); }

const ImVec4 kPanel = { 0.13f, 0.14f, 0.17f, 1 };
const ImVec4 kPanelHi = { 0.18f, 0.19f, 0.23f, 1 };
const ImVec4 kScreen = { 0.06f, 0.07f, 0.09f, 1 };

// Text cut to a width, with "..." when cut.
std::string Fit(const std::string& s, float width)
{
    if (ImGui::CalcTextSize(s.c_str()).x <= width) return s;
    std::string t = s;
    while (!t.empty() && ImGui::CalcTextSize((t + "...").c_str()).x > width) t.pop_back();
    return t + "...";
}

// Small line drawing of a device kind, centred on c, about 'size' across.
void GlyphImpl(ImDrawList* dl, DeviceKind k, ImVec2 c, float size, ImU32 col)
{
    const float s = size * 0.5f, t = std::max(1.0f, size * 0.09f);
    switch (k) {
    case DeviceKind::Keyboard: {
        dl->AddRect(ImVec2(c.x - s, c.y - s * 0.55f), ImVec2(c.x + s, c.y + s * 0.55f), col, s * 0.15f, 0, t);
        for (int r = 0; r < 2; ++r)
            for (int i = 0; i < 4; ++i)
                dl->AddRectFilled(ImVec2(c.x - s * 0.7f + i * s * 0.4f, c.y - s * 0.3f + r * s * 0.3f),
                                  ImVec2(c.x - s * 0.5f + i * s * 0.4f, c.y - s * 0.12f + r * s * 0.3f), col);
        dl->AddLine(ImVec2(c.x - s * 0.45f, c.y + s * 0.3f), ImVec2(c.x + s * 0.45f, c.y + s * 0.3f), col, t);
        break;
    }
    case DeviceKind::Mouse:
        dl->AddRect(ImVec2(c.x - s * 0.5f, c.y - s * 0.85f), ImVec2(c.x + s * 0.5f, c.y + s * 0.85f), col, s * 0.5f, 0, t);
        dl->AddLine(ImVec2(c.x, c.y - s * 0.85f), ImVec2(c.x, c.y - s * 0.2f), col, t);
        break;
    case DeviceKind::Gamepad:
        dl->AddRect(ImVec2(c.x - s, c.y - s * 0.45f), ImVec2(c.x + s, c.y + s * 0.55f), col, s * 0.45f, 0, t);
        dl->AddLine(ImVec2(c.x - s * 0.65f, c.y + s * 0.05f), ImVec2(c.x - s * 0.25f, c.y + s * 0.05f), col, t);
        dl->AddLine(ImVec2(c.x - s * 0.45f, c.y - s * 0.15f), ImVec2(c.x - s * 0.45f, c.y + s * 0.25f), col, t);
        dl->AddCircleFilled(ImVec2(c.x + s * 0.45f, c.y - s * 0.05f), s * 0.11f, col);
        dl->AddCircleFilled(ImVec2(c.x + s * 0.65f, c.y + s * 0.15f), s * 0.11f, col);
        break;
    case DeviceKind::Audio: // headset
        dl->PathArcTo(c, s * 0.75f, IM_PI, IM_PI * 2, 12);
        dl->PathStroke(col, 0, t);
        dl->AddRectFilled(ImVec2(c.x - s * 0.9f, c.y - s * 0.05f), ImVec2(c.x - s * 0.5f, c.y + s * 0.6f), col, s * 0.12f);
        dl->AddRectFilled(ImVec2(c.x + s * 0.5f, c.y - s * 0.05f), ImVec2(c.x + s * 0.9f, c.y + s * 0.6f), col, s * 0.12f);
        break;
    case DeviceKind::Monitor:
        dl->AddRect(ImVec2(c.x - s, c.y - s * 0.7f), ImVec2(c.x + s, c.y + s * 0.4f), col, s * 0.1f, 0, t);
        dl->AddLine(ImVec2(c.x - s * 0.4f, c.y + s * 0.75f), ImVec2(c.x + s * 0.4f, c.y + s * 0.75f), col, t);
        break;
    case DeviceKind::Hub: case DeviceKind::RootHub: case DeviceKind::Controller: // a hub: one in, three out
        dl->AddCircleFilled(ImVec2(c.x, c.y + s * 0.6f), s * 0.2f, col);
        dl->AddLine(ImVec2(c.x, c.y + s * 0.6f), ImVec2(c.x, c.y - s * 0.6f), col, t);
        dl->AddLine(ImVec2(c.x, c.y), ImVec2(c.x - s * 0.6f, c.y - s * 0.45f), col, t);
        dl->AddLine(ImVec2(c.x, c.y + s * 0.1f), ImVec2(c.x + s * 0.6f, c.y - s * 0.35f), col, t);
        dl->AddTriangleFilled(ImVec2(c.x - s * 0.2f, c.y - s * 0.55f), ImVec2(c.x + s * 0.2f, c.y - s * 0.55f), ImVec2(c.x, c.y - s * 0.9f), col);
        break;
    default: // a plug
        dl->AddRect(ImVec2(c.x - s * 0.45f, c.y - s * 0.2f), ImVec2(c.x + s * 0.45f, c.y + s * 0.6f), col, s * 0.1f, 0, t);
        dl->AddLine(ImVec2(c.x - s * 0.2f, c.y - s * 0.2f), ImVec2(c.x - s * 0.2f, c.y - s * 0.75f), col, t);
        dl->AddLine(ImVec2(c.x + s * 0.2f, c.y - s * 0.2f), ImVec2(c.x + s * 0.2f, c.y - s * 0.75f), col, t);
        break;
    }
}

// Icons for the sidebar pages.
void PageGlyph(ImDrawList* dl, int page, ImVec2 c, float size, ImU32 col)
{
    const float s = size * 0.5f, t = std::max(1.0f, size * 0.1f);
    switch (page) {
    case 0: // Room: four seats
        for (int i = 0; i < 4; ++i) {
            const float x = c.x - s + (i % 2) * s * 1.1f, y = c.y - s + (i / 2) * s * 1.1f;
            dl->AddRectFilled(ImVec2(x, y), ImVec2(x + s * 0.9f, y + s * 0.9f), ImGui::GetColorU32(kSeatColors[i]), s * 0.15f);
        }
        break;
    case 1: GlyphImpl(dl, DeviceKind::Monitor, c, size, col); break;
    case 2: // Network: a globe
        dl->AddCircle(c, s * 0.85f, col, 16, t);
        dl->AddEllipse(c, ImVec2(s * 0.38f, s * 0.85f), col, 0, 16, t);
        dl->AddLine(ImVec2(c.x - s * 0.85f, c.y), ImVec2(c.x + s * 0.85f, c.y), col, t);
        break;
    case 3: // Apps: a 2x2 grid of tiles
        for (int i = 0; i < 4; ++i) {
            const float x = c.x - s * 0.85f + (i % 2) * s * 0.95f, y = c.y - s * 0.85f + (i / 2) * s * 0.95f;
            dl->AddRect(ImVec2(x, y), ImVec2(x + s * 0.75f, y + s * 0.75f), col, s * 0.15f, 0, t);
        }
        break;
    default: // Advanced: a wrench-ish set of sliders
        for (int i = 0; i < 3; ++i) {
            const float y = c.y - s * 0.6f + i * s * 0.6f, k = c.x - s * 0.5f + ((i * 7) % 3) * s * 0.5f;
            dl->AddLine(ImVec2(c.x - s * 0.85f, y), ImVec2(c.x + s * 0.85f, y), col, t);
            dl->AddCircleFilled(ImVec2(k, y), s * 0.2f, col);
        }
        break;
    }
}

// A curve from a (going up) to b, drawn in short pieces when dashed.
void Wire(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col, float thickness, bool dashed)
{
    const float dy = std::max(30.0f, (a.y - b.y) * 0.5f);
    const ImVec2 c1(a.x, a.y - dy), c2(b.x, b.y + dy);
    if (!dashed) { dl->AddBezierCubic(a, c1, c2, b, col, thickness, 32); return; }
    constexpr int kPieces = 24;
    auto at = [&](float t) {
        const float u = 1 - t;
        return ImVec2(u * u * u * a.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * b.x,
                      u * u * u * a.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * b.y);
    };
    for (int i = 0; i < kPieces; i += 2) dl->AddLine(at((float)i / kPieces), at((float)(i + 1) / kPieces), col, thickness);
}

// Splitseat's logo (scripts/make_icon.py draws the same shapes into the .ico), in a size x size box.
void Logo(ImDrawList* dl, ImVec2 p, float size)
{
    const float k = size / 64.0f;
    auto box = [&](float x, float y, float w, float h, float r, ImU32 c) {
        dl->AddRectFilled(ImVec2(p.x + x * k, p.y + y * k), ImVec2(p.x + (x + w) * k, p.y + (y + h) * k), c, r * k);
    };
    const ImU32 screen = IM_COL32(0x1D, 0x22, 0x2B, 255), edge = IM_COL32(0x5B, 0x63, 0x72, 255);
    box(3, 7, 58, 40, 6, edge);
    box(4, 8, 56, 38, 5, screen);
    box(9, 13, 22, 13, 2, IM_COL32(0x3A, 0x86, 0xFF, 255));
    box(33, 13, 22, 13, 2, IM_COL32(0xE8, 0x89, 0x2B, 255));
    box(9, 28, 22, 13, 2, IM_COL32(0x35, 0xA3, 0x5A, 255));
    box(33, 28, 22, 13, 2, IM_COL32(0x9A, 0x5B, 0xD3, 255));
    box(27, 46, 10, 7, 0, edge);
    box(18, 53, 28, 4, 2, edge);
}

const char* const kPageNames[] = { "Room", "Screens", "Network", "Apps", "Advanced" };
const char* const kPageHints[] = {
    "The seats, their screens and every keyboard, mouse, controller and headset: who gets what.",
    "Where each seat's screen goes on the monitors, its resolution and refresh rate.",
    "Each seat's network connection.",
    "Programs that need help to run once per seat, such as Steam.",
    "Everything else, for power users: the full device tree, sessions, drivers, the input monitor...",
};

ImGuiID PageDockId(int page)
{
    char name[32];
    snprintf(name, sizeof(name), "MultiseatPage%d", page);
    return ImHashStr(name);
}

} // namespace

void ui::DeviceGlyph(ImDrawList* dl, DeviceKind k, ImVec2 c, float size, ImU32 col) { GlyphImpl(dl, k, c, size, col); }

void ui::DeviceGlyphHere(DeviceKind k, ImU32 col)
{
    const float h = ImGui::GetTextLineHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    GlyphImpl(ImGui::GetWindowDrawList(), k, ImVec2(p.x + h * 0.55f, p.y + h * 0.5f), h * 0.85f, col);
    ImGui::Dummy(ImVec2(h * 1.1f, h));
    ImGui::SameLine(0, ImGui::GetStyle().ItemSpacing.x * 0.5f);
}

// ============================================================== shell

void App::BuildPageLayout(int page, ImGuiID id, ImVec2 size)
{
    ImGui::DockBuilderRemoveNode(id);
    ImGui::DockBuilderAddNode(id, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(id, size);
    switch (page) {
    case kPageRoom: {
        ImGuiID top, bottom;
        ImGui::DockBuilderSplitNode(id, ImGuiDir_Down, 0.42f, &bottom, &top);
        ImGui::DockBuilderDockWindow("Room", top);
        ImGui::DockBuilderDockWindow("Seats", bottom);
        break;
    }
    case kPageScreens: ImGui::DockBuilderDockWindow("Displays", id); break;
    case kPageNetwork: ImGui::DockBuilderDockWindow("Network", id); break;
    case kPageApps: ImGui::DockBuilderDockWindow("Applications", id); break;
    default: {
        ImGuiID left, rest, right, center, bottom, leftBottom;
        ImGui::DockBuilderSplitNode(id, ImGuiDir_Left, 0.40f, &left, &rest);
        ImGui::DockBuilderSplitNode(rest, ImGuiDir_Right, 0.40f, &right, &center);
        ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.45f, &bottom, &center);
        ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.30f, &leftBottom, &left);
        ImGui::DockBuilderDockWindow("Device Tree", left);
        ImGui::DockBuilderDockWindow("Device Inspector", leftBottom);
        ImGui::DockBuilderDockWindow("Assigned vs Seen", center);
        ImGui::DockBuilderDockWindow("Virtual Input", center);
        ImGui::DockBuilderDockWindow("Input Monitor", bottom);
        ImGui::DockBuilderDockWindow("Drivers", right);
        ImGui::DockBuilderDockWindow("Sessions", right);
        ImGui::DockBuilderDockWindow("Global Objects", right);
        break;
    }
    }
    ImGui::DockBuilderFinish(id);
}

void App::DrawShell()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float fs = ImGui::GetFontSize();
    const float barH = fs * 3.4f, sideW = fs * 10.5f;
    const ImGuiWindowFlags fixed = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse;

    // ---- top bar
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, barH));
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.10f, 0.11f, 0.13f, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##topbar", nullptr, fixed);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    ImGui::SetCursorPosY((barH - fs * 2.2f) * 0.5f);
    DrawPowerSwitch();
    ImGui::SameLine(0, fs);
    ImGui::BeginGroup();
    DrawSeatStatusLine();
    if (IsOn()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kDim, "Seat screens");
        DrawScreensSwitch();
        DrawFocusSwitch();
    } else {
        ImGui::TextColored(kDim, "Off: this PC works as normal.");
    }
    ImGui::EndGroup();
    ImGui::End();

    // ---- sidebar
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x, vp->WorkPos.y + barH));
    ImGui::SetNextWindowSize(ImVec2(sideW, vp->WorkSize.y - barH));
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.10f, 0.11f, 0.13f, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##sidebar", nullptr, fixed);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    {
        // The app's name and logo.
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float logo = fs * 2.0f;
        Logo(ImGui::GetWindowDrawList(), ImVec2(at.x + fs * 0.2f, at.y), logo);
        ImGui::SetCursorScreenPos(ImVec2(at.x + logo + fs * 0.6f, at.y + (logo - fs * 1.25f) * 0.5f));
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
        ImGui::TextUnformatted("Splitseat");
        ImGui::PopFont();
        ImGui::SetCursorScreenPos(ImVec2(at.x, at.y + logo + fs * 0.6f));
        ImGui::Dummy(ImVec2(0, 0));
    }
    for (int p = 0; p < kPageCount; ++p) {
        if (p == kPageAdvanced) {
            ImGui::Dummy(ImVec2(0, fs * 0.4f));
            ImGui::Separator();
            ImGui::Dummy(ImVec2(0, fs * 0.2f));
        }
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        const float h = fs * 2.2f;
        ImGui::PushID(p);
        ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0, 0.5f));
        ImGui::PushStyleColor(ImGuiCol_Header, kPanelHi);
        char label[64];
        snprintf(label, sizeof(label), "        %s", kPageNames[p]);
        if (ImGui::Selectable(label, page_ == p, 0, ImVec2(0, h))) { page_ = p; ImGui::MarkIniSettingsDirty(); }
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
        ImGui::SetItemTooltip("%s", kPageHints[p]);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (page_ == p) dl->AddRectFilled(pos, ImVec2(pos.x + 3, pos.y + h), Col(kSeatColors[0]));
        PageGlyph(dl, p, ImVec2(pos.x + fs * 1.1f, pos.y + h * 0.5f), fs * 0.95f, Col(page_ == p ? ImVec4(1, 1, 1, 1) : kDim));
        ImGui::PopID();
    }
    // The config at the bottom.
    const std::string cfg = configPath_.empty() ? std::string("Untitled setup") : configPath_.substr(configPath_.find_last_of("\\/") + 1);
    ImGui::SetCursorPosY(ImGui::GetWindowHeight() - fs * 3.2f);
    ImGui::Separator();
    ImGui::TextColored(kDim, "%s", Fit(cfg, sideW - fs).c_str());
    ImGui::SetItemTooltip("%s\nFile > Save (Ctrl+S) keeps the seats, accounts and device assignments.",
                          configPath_.empty() ? "Not saved yet" : configPath_.c_str());
    ImGui::TextColored(dirty_ ? kWarn : kDim, "%s", dirty_ ? "Unsaved changes" : "Saved");
    ImGui::End();

    // ---- the pages: the current one shown, the others kept alive (hidden, still docked)
    const ImVec2 pagePos(vp->WorkPos.x + sideW, vp->WorkPos.y + barH);
    const ImVec2 pageSize(vp->WorkSize.x - sideW, vp->WorkSize.y - barH);
    for (int p = 0; p < kPageCount; ++p) {
        const ImGuiID id = PageDockId(p);
        if (resetLayout_ || !ImGui::DockBuilderGetNode(id)) BuildPageLayout(p, id, pageSize);
    }
    resetLayout_ = false;
    ImGui::SetNextWindowPos(pagePos);
    ImGui::SetNextWindowSize(pageSize);
    ImGui::SetNextWindowViewport(vp->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("##page", nullptr, fixed | ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar(2);
    for (int p = 0; p < kPageCount; ++p)
        if (p != page_) ImGui::DockSpace(PageDockId(p), ImVec2(0, 0), ImGuiDockNodeFlags_KeepAliveOnly);
    ImGui::DockSpace(PageDockId(page_), ImVec2(0, 0), ImGuiDockNodeFlags_AutoHideTabBar);
    ImGui::End();
}

// One line in the top bar: a dot per seat with what it is doing.
void App::DrawSeatStatusLine()
{
    const float fs = ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool on = IsOn();
    for (int s = 0; s < seatCount_; ++s) {
        if (s) ImGui::SameLine(0, fs);
        const Seat& seat = seats_[s];
        std::string state;
        ImVec4 c = kDim;
        if (s == 0) { state = "this PC"; c = kGood; }
        else if (!seat.enabled) state = "switched off";
        else if (seat.account.empty()) { state = "needs an account"; c = kWarn; }
        else if (!SeatPasswordOk(s)) { state = "needs its password"; c = kWarn; }
        else if (!on) state = "ready";
        else if (SeatSessionId(s) >= 0) { state = "signed in"; c = kGood; }
        else { state = "signing in..."; c = kWarn; }
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight();
        dl->AddCircleFilled(ImVec2(p.x + h * 0.35f, p.y + h * 0.55f), h * 0.3f, Col(seat.color));
        ImGui::Dummy(ImVec2(h * 0.8f, h));
        ImGui::SameLine(0, fs * 0.25f);
        ImGui::TextUnformatted(seat.name.c_str());
        ImGui::SameLine(0, fs * 0.3f);
        ImGui::TextColored(c, "%s", state.c_str());
    }
}

bool App::SeatPasswordOk(int s) const
{
    if (s <= 0 || !service_.Connected()) return true; // the Desktop needs none; unknown without the service
    const std::string& storedFor = service_.passwordAccount[s];
    auto user = [](const std::string& x) { const size_t k = x.find_last_of('\\'); return ToUpper(k == std::string::npos ? x : x.substr(k + 1)); };
    return service_.passwordStored[s] && (storedFor.empty() || user(storedFor) == user(seats_[s].account));
}

int App::SeatSessionId(int s) const
{
    if (s == 0) return (int)WTSGetActiveConsoleSessionId();
    if (service_.Connected() && service_.hasDriverReport)
        for (const auto& v : service_.driverReport.seats)
            if (v.seat == s && v.session >= 0) return v.session;
    const std::string a = "\\" + ToUpper(seats_[s].account);
    if (seats_[s].account.empty()) return -1;
    for (const auto& si : sessions_) {
        const std::string u = ToUpper(si.user);
        if (u.size() >= a.size() && u.compare(u.size() - a.size(), a.size(), a) == 0) return (int)si.id;
    }
    return -1;
}

// ============================================================== Room

void App::RetileMonitor(const std::string& monitorId)
{
    std::vector<int> here;
    for (int i = 0; i < (int)layout_.views.size(); ++i)
        if (layout_.views[i].monitor == monitorId) here.push_back(i);
    // Keep their order on screen: top to bottom, then left to right.
    std::stable_sort(here.begin(), here.end(), [&](int a, int b) {
        const auto& va = layout_.views[a];
        const auto& vb = layout_.views[b];
        return std::abs(va.y - vb.y) > 0.01f ? va.y < vb.y : va.x < vb.x;
    });
    const int n = (int)here.size();
    for (int k = 0; k < n; ++k) {
        multiseat::DisplayView& v = layout_.views[here[k]];
        if (n == 1) { v.x = 0; v.y = 0; v.w = 1; v.h = 1; }
        else if (n == 2) { v.x = k * 0.5f; v.y = 0; v.w = 0.5f; v.h = 1; }
        else { v.x = (k % 2) * 0.5f; v.y = (k / 2) * 0.5f; v.w = 0.5f; v.h = 0.5f; }
    }
}

void App::RemoveSeatFromMonitor(int seat, const std::string& monitorId)
{
    bool changed = false;
    for (int i = (int)layout_.views.size() - 1; i >= 0; --i) {
        const auto& v = layout_.views[i];
        if (v.monitor != monitorId || v.seat == 0 || (seat >= 0 && v.seat != seat)) continue;
        layout_.views.erase(layout_.views.begin() + i);
        FixKvmAfterRemove(layout_, i);
        changed = true;
    }
    if (!changed) return;
    selectedView_ = -1;
    RetileMonitor(monitorId);
    LayoutChanged();
}

void App::PlaceSeatOnMonitor(int seat, const std::string& monitorId)
{
    if (seat <= 0 || seat >= seatCount_) return;
    for (const auto& v : layout_.views)
        if (v.seat == seat && v.monitor == monitorId) return; // already there
    int onMonitor = 0;
    for (const auto& v : layout_.views) onMonitor += v.monitor == monitorId;
    if (onMonitor >= 4) return; // at most a 2x2 split from here (the Screens page does more)
    // The seat moves here from wherever it was shown, as one screen.
    std::vector<std::string> left;
    for (int i = (int)layout_.views.size() - 1; i >= 0; --i) {
        if (layout_.views[i].seat != seat) continue;
        if (!layout_.views[i].monitor.empty()) left.push_back(layout_.views[i].monitor);
        layout_.views.erase(layout_.views.begin() + i);
        FixKvmAfterRemove(layout_, i);
    }
    multiseat::DisplayView v;
    v.seat = seat;
    v.monitor = monitorId;
    v.seatMonitor = 0;
    v.x = 1; v.y = 1; // placed last when the monitor is tiled
    layout_.views.push_back(v);
    for (const auto& m : left) RetileMonitor(m);
    RetileMonitor(monitorId);
    selectedView_ = -1;
    LayoutChanged();
}

void App::RefreshMonitorsThrottled()
{
    if (ImGui::GetTime() < nextMonitorRefresh_) return;
    nextMonitorRefresh_ = ImGui::GetTime() + 3.0;
    auto mons = EnumerateMonitors();
    bool changed = mons.size() != monitors_.size();
    for (size_t i = 0; !changed && i < mons.size(); ++i)
        changed = !EqualRect(&mons[i].rect, &monitors_[i].rect) || mons[i].instanceId != monitors_[i].instanceId;
    if (changed) monitors_ = std::move(mons);
}

void App::DrawRoom()
{
    if (!ImGui::Begin("Room")) { ImGui::End(); return; }
    RefreshMonitorsThrottled();
    const float fs = ImGui::GetFontSize();

    ImGui::TextColored(kDim, "Drag a device onto a seat to give it to that seat. Right-click a device for more; hover it for details.");
    ImGui::BeginChild("canvas", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = std::max(ImGui::GetContentRegionAvail().x, fs * 30);

    // ---- the monitors, scaled to fit, as Windows lays them out
    std::vector<ImVec2> seatAnchor(seatCount_, ImVec2(-1, -1)); // where each seat's line to its screen ends
    float y = origin.y;
    if (!monitors_.empty()) {
        RECT box = monitors_[0].rect;
        for (const auto& m : monitors_) UnionRect(&box, &box, &m.rect);
        const float bw = (float)(box.right - box.left), bh = (float)(box.bottom - box.top);
        const float maxH = fs * 9.5f;
        const float scale = std::min((width * 0.8f) / bw, maxH / bh);
        const float left = origin.x + (width - bw * scale) * 0.5f;
        const float gap = std::max(2.0f, fs * 0.2f);
        for (const auto& m : monitors_) {
            const ImVec2 a(left + (m.rect.left - box.left) * scale + gap, y + (m.rect.top - box.top) * scale + gap);
            const ImVec2 b(left + (m.rect.right - box.left) * scale - gap, y + (m.rect.bottom - box.top) * scale - gap);
            dl->AddRectFilled(a, b, Col(kScreen), fs * 0.3f);
            // What the Desktop shows wherever no seat covers it.
            dl->AddRectFilled(ImVec2(a.x + gap, a.y + gap), ImVec2(b.x - gap, b.y - gap), Col(seats_[0].color, 0.35f), fs * 0.2f);
            if (seatAnchor[0].x < 0 && m.primary) seatAnchor[0] = ImVec2((a.x + b.x) * 0.5f, b.y);
            const std::string id = ToUpper(m.instanceId.empty() ? m.gdiName : m.instanceId);
            bool desktopLabel = true;
            for (const auto& v : layout_.views) {
                if (v.IsWindow() || v.monitor != id || v.seat < 0 || v.seat >= seatCount_) continue;
                const float iw = b.x - a.x - gap * 2, ih = b.y - a.y - gap * 2;
                const ImVec2 va(a.x + gap + v.x * iw, a.y + gap + v.y * ih), vb(va.x + v.w * iw, va.y + v.h * ih);
                const bool part = v.focusOnly || v.kvmGroup != 0; // shown only some of the time
                dl->AddRectFilled(ImVec2(va.x + 1, va.y + 1), ImVec2(vb.x - 1, vb.y - 1), Col(seats_[v.seat].color, part ? 0.45f : 0.9f), fs * 0.15f);
                if (v.x < 0.05f && v.y < 0.05f) desktopLabel = false;
                dl->PushClipRect(va, vb, true);
                dl->AddText(ImVec2(va.x + fs * 0.35f, va.y + fs * 0.2f), IM_COL32_WHITE, seats_[v.seat].name.c_str());
                if (part) dl->AddText(ImVec2(va.x + fs * 0.35f, va.y + fs * 1.2f), IM_COL32(255, 255, 255, 200), v.focusOnly ? "on focus" : "KVM");
                dl->PopClipRect();
                if (seatAnchor[v.seat].x < 0) seatAnchor[v.seat] = ImVec2((va.x + vb.x) * 0.5f, b.y); // under it, at the monitor's edge
            }
            dl->PushClipRect(a, b, true);
            if (desktopLabel) dl->AddText(ImVec2(a.x + fs * 0.4f, a.y + fs * 0.25f), IM_COL32(255, 255, 255, 170), seats_[0].name.c_str());
            dl->PopClipRect();
            // Number and size under it; click to show the number on the monitor itself.
            char info[96];
            snprintf(info, sizeof(info), "%d", m.number);
            dl->AddText(ImVec2(b.x - ImGui::CalcTextSize(info).x - fs * 0.4f, b.y - fs * 1.3f), IM_COL32(255, 255, 255, 150), info);
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(m.gdiName.c_str());
            if (ImGui::InvisibleButton("mon", ImVec2(std::max(1.0f, b.x - a.x), std::max(1.0f, b.y - a.y)))) IdentifyMonitors(m.instanceId);
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("MS_SEAT_VIEW")) PlaceSeatOnMonitor(*(const int*)p->Data, id);
                ImGui::EndDragDropTarget();
            }
            if (ImGui::BeginPopupContextItem("monmenu")) {
                ImGui::TextDisabled("Display %d", m.number);
                ImGui::Separator();
                bool any = false;
                for (int s = 1; s < seatCount_; ++s) {
                    bool here = false;
                    for (const auto& v : layout_.views) here |= v.seat == s && v.monitor == id;
                    if (here) {
                        any = true;
                        if (ImGui::MenuItem(("Take " + seats_[s].name + " off this monitor").c_str())) RemoveSeatFromMonitor(s, id);
                    } else if (ImGui::MenuItem(("Show " + seats_[s].name + " here").c_str())) PlaceSeatOnMonitor(s, id);
                }
                if (ImGui::MenuItem("Only the Desktop here", nullptr, false, any)) RemoveSeatFromMonitor(-1, id);
                ImGui::Separator();
                if (ImGui::MenuItem("Show its number")) IdentifyMonitors(m.instanceId);
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ImGui::SetItemTooltip("Display %d: %ld x %ld, %d Hz%s\nClick to show its number on the monitor. Drop a seat here to show it on this\n"
                                  "monitor (seats on one monitor share it as a split screen); right-click to take seats off.\n"
                                  "Exact sizes, extra monitors per seat and KVM: the Screens page.",
                                  m.number, m.rect.right - m.rect.left, m.rect.bottom - m.rect.top, m.refreshHz, m.primary ? " (main display)" : "");
        }
        y += bh * scale + fs * 0.6f;
    }
    if (seatAnchor[0].x < 0 && !monitors_.empty()) seatAnchor[0] = ImVec2(origin.x + width * 0.5f, y - fs * 0.6f);

    // ---- a tile per seat
    y += fs * 1.8f; // room for the lines up to the screens
    const float tileGap = fs * 0.8f;
    const float tileW = std::min(fs * 15, (width - tileGap * (seatCount_ - 1)) / std::max(1, seatCount_));
    const float tileH = fs * 4.2f;
    const float tilesLeft = origin.x + (width - (tileW * seatCount_ + tileGap * (seatCount_ - 1))) * 0.5f;
    std::vector<ImVec2> tileMin(seatCount_);
    int hoveredSeat = -1;
    // The dragged device, copied now: once a tile below accepts the drop, ImGui clears the
    // payload's data for the rest of the frame (Data is null on the frame the drop is delivered).
    const ImGuiPayload* dragging = ImGui::GetDragDropPayload();
    const bool draggingDevice = dragging && dragging->IsDataType(kDevicePayload) && dragging->Data && dragging->DataSize > 0;
    const std::string draggedId = draggingDevice ? std::string((const char*)dragging->Data) : std::string();
    for (int s = 0; s < seatCount_; ++s) {
        tileMin[s] = ImVec2(tilesLeft + s * (tileW + tileGap), y);
        ImGui::SetCursorScreenPos(tileMin[s]);
        ImGui::PushID(s);
        if (ImGui::InvisibleButton("tile", ImVec2(tileW, tileH)) && s > 0 && !seats_[s].account.empty() && !SeatPasswordOk(s)) {
            passwordSeat_ = s;
            openPasswordPopup_ = true;
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) hoveredSeat = s;
        if (s > 0 && ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload("MS_SEAT_VIEW", &s, sizeof(s));
            ImGui::Text("Show %s on a monitor: drop it on one above", seats_[s].name.c_str());
            ImGui::EndDragDropSource();
        }
        DeviceDropTarget(s);
        if (!draggingDevice) ImGui::SetItemTooltip("Drop a device here to give it to %s.\nDrag this seat onto a monitor to show it there.\nThe card below has its account, sound and network.", seats_[s].name.c_str());
        ImGui::PopID();
    }

    // ---- the devices, grouped by kind
    struct Chip {
        int idx = -1;            // tree node, -1 = not connected
        std::string id, name;
        DeviceKind kind = DeviceKind::Other;
        Feed feed;
        int player = 0;
        bool reconnect = false;
        ImVec2 a, b;
    };
    std::vector<Chip> chips;
    auto addConnected = [&](int idx, DeviceKind kind) {
        Chip c;
        c.idx = idx;
        c.id = tree_.nodes[idx].instanceId;
        c.name = DisplayName(idx);
        c.kind = kind;
        c.feed = EffectiveFeed(idx);
        if (service_.Connected() && service_.hasDriverReport)
            for (const auto& g : service_.driverReport.gamepads)
                if (g.instanceId == c.id) { c.player = g.player; c.reconnect = g.needsReconnect; }
        chips.push_back(std::move(c));
    };
    for (const auto& [idx, f] : functions_) {
        const std::string& id = tree_.nodes[idx].instanceId;
        const bool direct = assigned_.count(id) > 0;
        if (std::find(virtualPhysical_.begin(), virtualPhysical_.end(), idx) != virtualPhysical_.end() && !direct) continue;
        const DeviceKind k = MainKind(f);
        if (k == DeviceKind::Monitor) continue;                         // in the picture above
        if ((k == DeviceKind::Hid || k == DeviceKind::UsbDevice) && !direct) continue; // vendor and storage devices: when assigned
        // A sound device with several outputs (a graphics card: one per monitor) shows each output,
        // so each can go to its own seat.
        if (k == DeviceKind::Audio) {
            const std::vector<int> outs = RenderEndpoints(idx);
            if (outs.size() > 1) {
                for (int e : outs) addConnected(e, DeviceKind::Audio);
                continue;
            }
        }
        addConnected(idx, k);
    }
    for (const auto& [id, seat] : assigned_) { // assigned hubs, and devices not connected now
        const int idx = tree_.Find(id);
        if (idx >= 0) {
            const bool listed = std::any_of(chips.begin(), chips.end(), [&](const Chip& c) { return c.idx == idx; });
            if (!functions_.count(idx) && !listed) addConnected(idx, IsHubKind(tree_.nodes[idx].kind) ? DeviceKind::Hub : DeviceKind::UsbDevice);
            continue;
        }
        Chip c;
        c.id = id;
        c.name = DeviceLabel(id);
        auto r = records_.find(id);
        const std::string kind = r != records_.end() ? r->second.kind : std::string();
        c.kind = kind.find("Keyboard") != std::string::npos ? DeviceKind::Keyboard : kind.find("Mouse") != std::string::npos ? DeviceKind::Mouse
               : kind.find("Gamepad") != std::string::npos ? DeviceKind::Gamepad : kind.find("Audio") != std::string::npos ? DeviceKind::Audio
               : DeviceKind::UsbDevice;
        c.feed = FeedFor(id);
        chips.push_back(std::move(c));
    }
    struct Group { const char* name; DeviceKind kinds[3]; };
    static const Group kGroups[] = {
        { "Keyboards", { DeviceKind::Keyboard, DeviceKind::Keyboard, DeviceKind::Keyboard } },
        { "Mice", { DeviceKind::Mouse, DeviceKind::Mouse, DeviceKind::Mouse } },
        { "Controllers", { DeviceKind::Gamepad, DeviceKind::Gamepad, DeviceKind::Gamepad } },
        { "Sound", { DeviceKind::Audio, DeviceKind::Audio, DeviceKind::Audio } },
        { "Hubs and other", { DeviceKind::Hub, DeviceKind::UsbDevice, DeviceKind::Hid } },
    };
    auto inGroup = [](const Group& g, DeviceKind k) { return k == g.kinds[0] || k == g.kinds[1] || k == g.kinds[2]; };

    // While dragging an assigned device: a strip under the tiles to unassign it.
    if (draggingDevice && assigned_.count(draggedId)) {
        const ImVec2 a(origin.x + LabelWidth(fs), y + tileH + fs * 0.6f), b(origin.x + width, y + tileH + fs * 2.4f);
        ImGui::SetCursorScreenPos(a);
        ImGui::InvisibleButton("unassign", ImVec2(b.x - a.x, b.y - a.y));
        const bool over = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        DeviceDropTarget(-1);
        dl->AddRectFilled(a, b, Col(over ? kPanelHi : kPanel), fs * 0.4f);
        dl->AddRect(a, b, Col(kDim, over ? 1.0f : 0.5f), fs * 0.4f, 0, over ? 2.0f : 1.0f);
        const char* t = "Drop here to unassign it: every seat can use it again";
        dl->AddText(ImVec2((a.x + b.x - ImGui::CalcTextSize(t).x) * 0.5f, a.y + (b.y - a.y - fs) * 0.5f), Col(kDim), t);
    }
    y += tileH + fs * 3.0f; // room for the lines down to the devices
    const float labelW = LabelWidth(fs), chipH = fs * 2.0f, chipGap = fs * 0.5f;
    const float chipW = fs * 13.5f;
    const float rowLeft = origin.x + labelW, rowRight = origin.x + width;
    int hoveredChip = -1;
    for (const Group& g : kGroups) {
        std::vector<int> members;
        for (int i = 0; i < (int)chips.size(); ++i)
            if (inGroup(g, chips[i].kind)) members.push_back(i);
        if (members.empty()) continue;
        // Assigned ones first, by seat, then the rest by name.
        std::sort(members.begin(), members.end(), [&](int a, int b) {
            const int sa = chips[a].feed.owner < 0 ? 99 : chips[a].feed.owner, sb = chips[b].feed.owner < 0 ? 99 : chips[b].feed.owner;
            return sa != sb ? sa < sb : chips[a].name < chips[b].name;
        });
        dl->AddText(ImVec2(origin.x, y + (chipH - fs) * 0.5f), Col(kDim), g.name);
        float x = rowLeft;
        for (int i : members) {
            if (x + chipW > rowRight && x > rowLeft) { x = rowLeft; y += chipH + chipGap; }
            Chip& c = chips[i];
            c.a = ImVec2(x, y);
            c.b = ImVec2(x + chipW, y + chipH);
            ImGui::SetCursorScreenPos(c.a);
            ImGui::PushID(c.id.c_str());
            ImGui::InvisibleButton("chip", ImVec2(chipW, chipH));
            if (ImGui::IsItemHovered()) hoveredChip = i;
            if (c.idx >= 0) DeviceItemInteractions(c.idx);
            else {
                if (ImGui::BeginDragDropSource()) {
                    ImGui::SetDragDropPayload(kDevicePayload, c.id.c_str(), c.id.size() + 1);
                    ImGui::Text("Assign: %s", c.name.c_str());
                    ImGui::EndDragDropSource();
                }
                ImGui::SetItemTooltip("%s\nNot connected now. It keeps its seat and goes back to it when plugged in.", c.name.c_str());
                if (ImGui::BeginPopupContextItem()) {
                    for (int s = 0; s < seatCount_; ++s)
                        if (ImGui::MenuItem(("Assign to " + seats_[s].name).c_str())) Assign(c.id, s);
                    if (ImGui::MenuItem("Unassign")) Assign(c.id, -1);
                    ImGui::EndPopup();
                }
            }
            ImGui::PopID();
            x += chipW + chipGap;
        }
        y += chipH + fs * 0.9f;
    }
    if (chips.empty()) {
        dl->AddText(ImVec2(origin.x, y), Col(kDim), "No keyboards, mice, controllers or sound devices found.");
        y += fs * 1.5f;
    }

    // ---- draw: lines first, then tiles and chips over them
    const int focusSeat = hoveredSeat >= 0 ? hoveredSeat : hoveredChip >= 0 ? chips[hoveredChip].feed.owner : -1;
    auto tileTop = [&](int s) { return ImVec2(tileMin[s].x + tileW * 0.5f, tileMin[s].y); };
    for (int s = 0; s < seatCount_; ++s) // seat -> its screen
        if (seatAnchor[s].x >= 0) {
            const float a = focusSeat < 0 || focusSeat == s ? 0.7f : 0.15f;
            Wire(dl, tileTop(s), seatAnchor[s], Col(seats_[s].color, a), std::max(1.5f, fs * 0.1f), false);
        }
    // Device -> seat, spread along the bottom of the tile.
    std::vector<int> perSeat(seatCount_, 0), placed(seatCount_, 0);
    for (const Chip& c : chips)
        for (int s = 0; s < seatCount_; ++s) if (c.feed.Feeds(s)) ++perSeat[s];
    for (int i = 0; i < (int)chips.size(); ++i) {
        const Chip& c = chips[i];
        for (int s = 0; s < seatCount_; ++s) {
            if (!c.feed.Feeds(s)) continue;
            const float k = (float)(++placed[s]) / (perSeat[s] + 1);
            const ImVec2 end(tileMin[s].x + tileW * (0.15f + 0.7f * k), tileMin[s].y + tileH);
            const ImVec2 start((c.a.x + c.b.x) * 0.5f, c.a.y);
            const bool hot = hoveredChip == i || (focusSeat == s && hoveredChip < 0);
            const float alpha = focusSeat < 0 ? 0.75f : hot ? 1.0f : 0.12f;
            const bool owned = c.feed.owner == s;
            Wire(dl, start, end, Col(seats_[s].color, alpha), (hot ? 2.6f : 1.6f) * std::max(1.0f, fs / 17.0f), !owned || c.feed.inherited || c.idx < 0);
        }
    }
    for (int s = 0; s < seatCount_; ++s) {
        const Seat& seat = seats_[s];
        const ImVec2 a = tileMin[s], b(a.x + tileW, a.y + tileH);
        const bool drop = draggingDevice && hoveredSeat == s;
        dl->AddRectFilled(a, b, Col(drop ? Mix(kPanelHi, seat.color, 0.35f) : hoveredSeat == s ? kPanelHi : kPanel), fs * 0.4f);
        dl->AddRect(a, b, Col(seat.color, drop || hoveredSeat == s ? 1.0f : 0.55f), fs * 0.4f, 0, drop ? 2.5f : 1.5f);
        dl->AddRectFilled(a, ImVec2(a.x + fs * 0.35f, b.y), Col(seat.color), fs * 0.4f, ImDrawFlags_RoundCornersLeft);
        const float tx = a.x + fs * 0.8f;
        dl->AddText(ImVec2(tx, a.y + fs * 0.35f), IM_COL32_WHITE, Fit(seat.name, tileW - fs * 1.2f).c_str());
        // What it still needs before it can start, else its account.
        int keyboards = 0, mice = 0;
        for (const Chip& c : chips) {
            keyboards += c.kind == DeviceKind::Keyboard && c.feed.Feeds(s);
            mice += c.kind == DeviceKind::Mouse && c.feed.Feeds(s);
        }
        std::string who = s == 0 ? "This PC's own desktop" : "Account: " + seat.account;
        bool todo = true;
        if (s > 0 && !seat.enabled) { who = "Switched off"; todo = false; }
        else if (s > 0 && seat.account.empty()) who = "Choose an account (card below)";
        else if (s > 0 && !SeatPasswordOk(s)) who = "Click to set its password";
        else if (s > 0 && !keyboards && !mice) who = "Needs a keyboard and mouse";
        else if (s > 0 && !keyboards) who = "Needs a keyboard";
        else if (s > 0 && !mice) who = "Needs a mouse";
        else todo = false;
        dl->AddText(ImVec2(tx, a.y + fs * 1.5f), Col(todo ? kWarn : kDim), Fit(who, tileW - fs * 1.2f).c_str());
        // How many of each kind it has.
        float gx = tx;
        for (DeviceKind k : { DeviceKind::Keyboard, DeviceKind::Mouse, DeviceKind::Gamepad, DeviceKind::Audio }) {
            int n = 0;
            for (const Chip& c : chips) n += c.kind == k && c.feed.owner == s;
            if (!n) continue;
            GlyphImpl(dl, k, ImVec2(gx + fs * 0.5f, a.y + fs * 3.1f), fs * 0.85f, Col(seat.color));
            char num[8];
            snprintf(num, sizeof(num), "%d", n);
            dl->AddText(ImVec2(gx + fs * 1.1f, a.y + fs * 2.55f), Col(kDim), num);
            gx += fs * 2.1f;
        }
        if (gx == tx) dl->AddText(ImVec2(tx, a.y + fs * 2.55f), Col(kDim), drop ? "Drop to assign" : "No devices yet");
    }
    for (int i = 0; i < (int)chips.size(); ++i) {
        const Chip& c = chips[i];
        const bool assigned = c.feed.owner >= 0;
        const ImVec4 sc = assigned ? seats_[c.feed.owner].color : kDim;
        const bool hot = hoveredChip == i || selected_ == c.id;
        dl->AddRectFilled(c.a, c.b, Col(hot ? kPanelHi : kPanel), chipH * 0.5f);
        if (assigned) dl->AddRect(c.a, c.b, Col(sc, c.feed.inherited ? 0.6f : 1.0f), chipH * 0.5f, 0, hot ? 2.5f : 1.6f);
        else dl->AddRect(c.a, c.b, Col(kDim, 0.6f), chipH * 0.5f, 0, 1.0f);
        GlyphImpl(dl, c.kind, ImVec2(c.a.x + chipH * 0.6f, (c.a.y + c.b.y) * 0.5f), fs * 0.95f, Col(assigned ? sc : kDim));
        std::string badge;
        if (c.reconnect) badge = "!";
        else if (c.player) badge = "P" + std::to_string(c.player);
        const float badgeW = badge.empty() ? 0 : ImGui::CalcTextSize(badge.c_str()).x + fs * 0.6f;
        const float tx = c.a.x + chipH * 1.15f;
        const std::string name = Fit(c.name, c.b.x - tx - badgeW - chipH * 0.4f);
        dl->AddText(ImVec2(tx, c.a.y + (chipH - fs) * 0.5f), Col(c.idx < 0 ? kDim : ImVec4(1, 1, 1, 1)), name.c_str());
        if (!badge.empty()) {
            const ImVec2 bp(c.b.x - badgeW - chipH * 0.3f, c.a.y + (chipH - fs) * 0.5f);
            dl->AddRectFilled(ImVec2(bp.x, bp.y - 1), ImVec2(bp.x + badgeW, bp.y + fs + 1), Col(c.reconnect ? kWarn : sc, 0.3f), fs * 0.3f);
            dl->AddText(ImVec2(bp.x + fs * 0.3f, bp.y), Col(c.reconnect ? kWarn : ImVec4(1, 1, 1, 1)), badge.c_str());
        }
    }
    // Extra notes on the hovered chip (DeviceItemInteractions shows the device's own tooltip).
    if (hoveredChip >= 0 && !draggingDevice) {
        const Chip& c = chips[hoveredChip];
        if (c.reconnect && ImGui::BeginTooltip()) {
            ImGui::TextColored(kWarn, "Switch this controller off and on");
            ImGui::TextUnformatted("It was already connected when Splitseat turned on, so it still reaches every seat.\n"
                                   "Hold its Xbox button until it turns off, then press it again.");
            ImGui::EndTooltip();
        }
    }

    ImGui::SetCursorScreenPos(ImVec2(origin.x, y));
    ImGui::Dummy(ImVec2(width, fs));
    ImGui::EndChild();
    ImGui::End();
}
