// The app's shell and its Room page.
//
// Shell: a top bar with the one big Start/Stop button and what the seats are doing, a sidebar
// of pages (Room, Screens, Network, Apps, Advanced), and per page a dockspace holding that
// page's windows. The other pages' dockspaces are kept alive but hidden, so their windows keep
// their place (and their Draw functions keep running, hidden).
//
// Room: how many seats and how they are; the monitors as Windows has them, each seat's screen
// area in its colour (the gear opens the Screens page); a column per seat holding its devices'
// tiles (app_tiles.cpp), its account, sound and network; and a tray of devices no seat owns.
// Drag a tile onto a seat to assign it; click it to see it work in the Device panel beside.
#include "app.h"
#include "rawinput.h"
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
    case 5: // About: an "i" in a circle
        dl->AddCircle(c, s * 0.85f, col, 20, t);
        dl->AddCircleFilled(ImVec2(c.x, c.y - s * 0.4f), t * 0.9f, col);
        dl->AddLine(ImVec2(c.x, c.y - s * 0.12f), ImVec2(c.x, c.y + s * 0.5f), col, t * 1.2f);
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

const char* const kPageNames[] = { "Room", "Screens", "Network", "Apps", "Advanced", "About" };
const char* const kPageHints[] = {
    "The seats, their screens and every keyboard, mouse, controller and headset: who gets what.",
    "Where each seat's screen goes on the monitors, its resolution and refresh rate.",
    "Each seat's network connection.",
    "Programs that need help to run once per seat, such as Steam.",
    "Everything else, for power users: the full device tree, sessions, drivers, the input monitor...",
    "Splitseat's version, its GitHub page and which build of each part is installed.",
};

ImGuiID PageDockId(int page)
{
    char name[32];
    // Renamed when a page's layout changes, so it is built afresh once (the Room's; then the Network page's).
    snprintf(name, sizeof(name), page == 2 ? "SplitseatPage%d.2" : "SplitseatPage%d", page);
    return ImHashStr(name);
}

} // namespace

void ui::DeviceGlyph(ImDrawList* dl, DeviceKind k, ImVec2 c, float size, ImU32 col) { GlyphImpl(dl, k, c, size, col); }

void ui::RowIcon(RowIconKind k, ImU32 col)
{
    const float h = ImGui::GetFrameHeight(), fs = ImGui::GetFontSize();
    const ImVec2 p = ImGui::GetCursorScreenPos(), c(p.x + h * 0.5f, p.y + h * 0.5f);
    const float s = h * 0.34f, t = std::max(1.2f, fs * 0.1f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    switch (k) {
    case RowIconKind::Sound: { // a speaker with two waves
        const ImVec2 body[4] = { ImVec2(c.x - s, c.y - s * 0.35f), ImVec2(c.x - s * 0.45f, c.y - s * 0.35f),
                                 ImVec2(c.x - s * 0.45f, c.y + s * 0.35f), ImVec2(c.x - s, c.y + s * 0.35f) };
        dl->AddConvexPolyFilled(body, 4, col);
        dl->AddTriangleFilled(ImVec2(c.x - s * 0.5f, c.y - s * 0.35f), ImVec2(c.x + s * 0.1f, c.y - s * 0.9f), ImVec2(c.x + s * 0.1f, c.y + s * 0.9f), col);
        dl->AddTriangleFilled(ImVec2(c.x - s * 0.5f, c.y - s * 0.35f), ImVec2(c.x + s * 0.1f, c.y + s * 0.9f), ImVec2(c.x - s * 0.5f, c.y + s * 0.35f), col);
        dl->PathArcTo(ImVec2(c.x + s * 0.1f, c.y), s * 0.5f, -0.9f, 0.9f, 8); dl->PathStroke(col, 0, t);
        dl->PathArcTo(ImVec2(c.x + s * 0.1f, c.y), s * 0.95f, -0.9f, 0.9f, 10); dl->PathStroke(col, 0, t);
        break;
    }
    case RowIconKind::Network: // a globe
        dl->AddCircle(c, s, col, 20, t);
        dl->AddEllipse(c, ImVec2(s * 0.45f, s), col, 0, 16, t);
        dl->AddLine(ImVec2(c.x - s, c.y), ImVec2(c.x + s, c.y), col, t);
        break;
    case RowIconKind::Cpu: // a chip with pins
        dl->AddRect(ImVec2(c.x - s * 0.65f, c.y - s * 0.65f), ImVec2(c.x + s * 0.65f, c.y + s * 0.65f), col, s * 0.15f, 0, t);
        dl->AddRectFilled(ImVec2(c.x - s * 0.25f, c.y - s * 0.25f), ImVec2(c.x + s * 0.25f, c.y + s * 0.25f), col);
        for (int i = -1; i <= 1; ++i) {
            const float o = i * s * 0.35f;
            dl->AddLine(ImVec2(c.x + o, c.y - s * 0.65f), ImVec2(c.x + o, c.y - s), col, t);
            dl->AddLine(ImVec2(c.x + o, c.y + s * 0.65f), ImVec2(c.x + o, c.y + s), col, t);
            dl->AddLine(ImVec2(c.x - s * 0.65f, c.y + o), ImVec2(c.x - s, c.y + o), col, t);
            dl->AddLine(ImVec2(c.x + s * 0.65f, c.y + o), ImVec2(c.x + s, c.y + o), col, t);
        }
        break;
    }
    ImGui::Dummy(ImVec2(h, h));
    ImGui::SameLine(0, fs * 0.3f);
}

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
        ImGuiID room, device;
        ImGui::DockBuilderSplitNode(id, ImGuiDir_Right, 0.26f, &device, &room);
        ImGui::DockBuilderDockWindow("Room", room);
        ImGui::DockBuilderDockWindow("Device", device);
        break;
    }
    case kPageScreens: ImGui::DockBuilderDockWindow("Displays", id); break;
    case kPageNetwork: {
        ImGuiID main, details;
        ImGui::DockBuilderSplitNode(id, ImGuiDir_Right, 0.28f, &details, &main);
        ImGui::DockBuilderDockWindow("Network", main);
        ImGui::DockBuilderDockWindow("Network details", details);
        break;
    }
    case kPageApps: ImGui::DockBuilderDockWindow("Applications", id); break;
    case kPageAbout: ImGui::DockBuilderDockWindow("About", id); break;
    default: {
        ImGuiID left, rest, right, center, bottom, leftBottom;
        ImGui::DockBuilderSplitNode(id, ImGuiDir_Left, 0.40f, &left, &rest);
        ImGui::DockBuilderSplitNode(rest, ImGuiDir_Right, 0.40f, &right, &center);
        ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.45f, &bottom, &center);
        ImGui::DockBuilderSplitNode(left, ImGuiDir_Down, 0.30f, &leftBottom, &left);
        ImGui::DockBuilderDockWindow("Device Tree", left);
        ImGui::DockBuilderDockWindow("Device Inspector", leftBottom);
        ImGui::DockBuilderDockWindow("Drop onto a seat", center);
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
    ImGui::SetCursorPosY((barH - fs * 2.6f) * 0.5f);
    DrawPowerSwitch();
    ImGui::SameLine(0, fs * 0.6f);
    DrawSeatStepper();
    if (IsOn()) {
        ImGui::SameLine(0, fs * 0.6f);
        DrawScreensSwitch();
        ImGui::SameLine(0, fs * 0.6f);
        DrawFocusSwitch();
        // Each seat as a dot at the right: its colour, ringed by how it is. Many seats: smaller dots,
        // within the room left of them.
        ImGui::SameLine(0, fs * 0.6f);
        const float right = ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x;
        const float d = std::clamp((right - ImGui::GetCursorPosX()) / std::max(1, seatCount_), fs * 0.5f, fs * 1.15f);
        const float k = d / (fs * 1.15f); // dot size relative to the usual
        float x = right - seatCount_ * d;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float y = ImGui::GetWindowPos().y + barH * 0.5f;
        bool hover = false;
        for (int s = 0; s < seatCount_; ++s) {
            ImVec4 c;
            SeatState(s, c);
            const ImVec2 p(ImGui::GetWindowPos().x + x + d * 0.5f, y);
            dl->AddCircleFilled(p, fs * 0.42f * k, Col(c));
            dl->AddCircleFilled(p, fs * 0.3f * k, Col(seats_[s].color));
            hover |= ImGui::IsMouseHoveringRect(ImVec2(p.x - d * 0.5f, p.y - d * 0.5f), ImVec2(p.x + d * 0.5f, p.y + d * 0.5f));
            x += d;
        }
        if (hover && ImGui::BeginTooltip()) {
            DrawSeatStatusLine();
            ImGui::EndTooltip();
        }
    } else {
        ImGui::SameLine(0, fs);
        ImGui::BeginGroup();
        DrawSeatStatusLine();
        ImGui::TextColored(kDim, "Off: this PC works as normal.");
        ImGui::EndGroup();
    }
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
        if (ImGui::Selectable("##page", page_ == p, 0, ImVec2(0, h))) { page_ = p; ImGui::MarkIniSettingsDirty(); }
        ImGui::GetWindowDrawList()->AddText(ImVec2(pos.x + fs * 2.6f, pos.y + (h - fs) * 0.5f),
                                            Col(page_ == p ? ImVec4(1, 1, 1, 1) : ImVec4(0.85f, 0.86f, 0.88f, 1)), kPageNames[p]);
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
    // A service from another build (an app run from the build folder before installing it): new
    // settings would silently do nothing.
    if (ImGui::GetTime() >= nextServiceCheck_) { nextServiceCheck_ = ImGui::GetTime() + 10.0; serviceMismatch_ = ServiceMismatch(); }
    if (!serviceMismatch_.empty()) {
        ImGui::SetCursorPosY(ImGui::GetWindowHeight() - fs * 3.2f - ImGui::GetTextLineHeightWithSpacing() * 3.2f);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kWarn, "The installed service is not this build: run setup.py install");
        ImGui::PopTextWrapPos();
        ImGui::SetItemTooltip("%s", serviceMismatch_.c_str());
    }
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
    for (int s = 0; s < seatCount_; ++s) {
        if (s) ImGui::SameLine(0, fs);
        const Seat& seat = seats_[s];
        ImVec4 c;
        const std::string state = SeatState(s, c);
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
        if (layout_.views[i].monitor == monitorId && layout_.views[i].desk == 0) here.push_back(i); // a desk's views fill the screen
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

float App::DrawRoomScreens(ImVec2 at, float maxW, float maxH)
{
    const float fs = ImGui::GetFontSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (monitors_.empty()) return 0;
    RECT box = monitors_[0].rect;
    for (const auto& m : monitors_) UnionRect(&box, &box, &m.rect);
    const float bw = (float)(box.right - box.left), bh = (float)(box.bottom - box.top);
    const float scale = std::min(maxW / bw, maxH / bh);
    const float left = at.x + (maxW - bw * scale) * 0.5f;
    const float gap = std::max(2.0f, fs * 0.2f);
    for (const auto& m : monitors_) {
        const ImVec2 a(left + (m.rect.left - box.left) * scale + gap, at.y + (m.rect.top - box.top) * scale + gap);
        const ImVec2 b(left + (m.rect.right - box.left) * scale - gap, at.y + (m.rect.bottom - box.top) * scale - gap);
        dl->AddRectFilled(a, b, Col(kScreen), fs * 0.3f);
        // What the Desktop shows wherever no seat covers it.
        dl->AddRectFilled(ImVec2(a.x + gap, a.y + gap), ImVec2(b.x - gap, b.y - gap), Col(seats_[0].color, 0.35f), fs * 0.2f);
        const std::string id = ToUpper(m.instanceId.empty() ? m.gdiName : m.instanceId);
        bool desktopLabel = true;
        for (const auto& v : layout_.views) {
            if (v.IsWindow() || v.monitor != id || v.seat < 0 || v.seat >= seatCount_) continue;
            const float iw = b.x - a.x - gap * 2, ih = b.y - a.y - gap * 2;
            const ImVec2 va(a.x + gap + v.x * iw, a.y + gap + v.y * ih), vb(va.x + v.w * iw, va.y + v.h * ih);
            const bool part = v.focusOnly || v.kvmGroup != 0 || v.desk > 0; // shown only some of the time
            dl->AddRectFilled(ImVec2(va.x + 1, va.y + 1), ImVec2(vb.x - 1, vb.y - 1), Col(seats_[v.seat].color, part ? 0.45f : 0.9f), fs * 0.15f);
            if (v.x < 0.05f && v.y < 0.05f) desktopLabel = false;
            dl->PushClipRect(va, vb, true);
            dl->AddText(ImVec2(va.x + fs * 0.35f, va.y + fs * 0.2f), IM_COL32_WHITE, seats_[v.seat].name.c_str());
            if (part) dl->AddText(ImVec2(va.x + fs * 0.35f, va.y + fs * 1.2f), IM_COL32(255, 255, 255, 200),
                                  v.desk > 0 ? "shared desk" : v.focusOnly ? "on focus" : "KVM");
            dl->PopClipRect();
        }
        dl->PushClipRect(a, b, true);
        if (desktopLabel) dl->AddText(ImVec2(a.x + fs * 0.4f, a.y + fs * 0.25f), IM_COL32(255, 255, 255, 170), seats_[0].name.c_str());
        dl->PopClipRect();
        char info[16];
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
        ImGui::SetItemTooltip("Display %d: %ld x %ld, %d Hz%s\nClick to show its number on the monitor. Drag a seat's name here to show it on this\n"
                              "monitor (seats on one monitor share it as a split screen); right-click to take seats off.\n"
                              "Exact sizes, extra monitors per seat and KVM: the Screens page (the gear).",
                              m.number, m.rect.right - m.rect.left, m.rect.bottom - m.rect.top, m.refreshHz, m.primary ? " (main display)" : "");
    }
    return bh * scale;
}

std::string App::SeatState(int s, ImVec4& c) const
{
    const Seat& seat = seats_[s];
    c = kDim;
    if (s == 0) { c = kGood; return "this PC"; }
    if (!seat.enabled) return "switched off";
    if (seat.account.empty()) { c = kWarn; return "needs an account"; }
    if (!SeatPasswordOk(s)) { c = kWarn; return "needs its password"; }
    if (!IsOn()) return "ready";
    if (SeatSessionId(s) >= 0) { c = kGood; return "signed in"; }
    c = kWarn;
    return "signing in...";
}

void App::DrawSeatColumn(int s, float width, const std::vector<RoomTile>& tiles)
{
    const float fs = ImGui::GetFontSize();
    Seat& seat = seats_[s];
    const ImGuiPayload* dragging = ImGui::GetDragDropPayload();
    const bool draggingDevice = dragging && dragging->IsDataType(kDevicePayload);

    ImGui::PushID(s);
    ImGui::PushStyleColor(ImGuiCol_Border, seat.color);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, fs * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.5f);
    ImGui::BeginChild("seat", ImVec2(width, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::PushTextWrapPos(0.0f);
    const float inner = ImGui::GetContentRegionAvail().x;

    // ---- its name (drag it onto a monitor) and state
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = fs * 1.7f;
        if (ImGui::InvisibleButton("head", ImVec2(inner, h)) && s > 0 && !seat.account.empty() && !SeatPasswordOk(s)) {
            passwordSeat_ = s;
            openPasswordPopup_ = true;
        }
        if (s > 0 && ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload("MS_SEAT_VIEW", &s, sizeof(s));
            ImGui::Text("Show %s on a monitor: drop it on one in the picture above", seat.name.c_str());
            ImGui::EndDragDropSource();
        }
        if (s > 0) ImGui::SetItemTooltip("Drag %s onto a monitor in the picture above to show it there.", seat.name.c_str());
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(ImVec2(p.x, p.y + h * 0.5f - fs * 0.35f), ImVec2(p.x + fs * 0.7f, p.y + h * 0.5f + fs * 0.35f), Col(seat.color), fs * 0.15f);
        ImVec4 sc;
        const std::string state = SeatState(s, sc);
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f);
        const float nameW = ImGui::CalcTextSize(seat.name.c_str()).x;
        dl->AddText(ImVec2(p.x + fs * 1.1f, p.y + (h - ImGui::GetFontSize()) * 0.5f), IM_COL32_WHITE, seat.name.c_str());
        ImGui::PopFont();
        const float room = inner - fs * 1.1f - nameW * 1.0f - fs * 0.8f;
        const std::string st = Fit(state, room);
        dl->AddText(ImVec2(p.x + inner - ImGui::CalcTextSize(st.c_str()).x, p.y + (h - fs) * 0.5f), Col(sc), st.c_str());
    }
    if (s > 0) {
        ImGui::Checkbox("Enabled", &seat.enabled);
        DrawSeatAccount(seat, s);
    } else {
        ImGui::TextColored(kDim, "This PC's own desktop: whoever is signed in here. Splitseat never signs it in or out.");
    }

    // ---- its devices
    ImGui::Spacing();
    int shown = 0;
    for (const RoomTile& t : tiles) {
        if (t.seat != s) continue;
        DrawDeviceTile(t, ImGui::GetContentRegionAvail().x);
        ++shown;
    }
    // Devices of other seats that also feed this one (broadcast, KVM...).
    for (const RoomTile& t : tiles) {
        if (t.seat == s || t.seat < 0) continue;
        const Feed f = t.idx >= 0 ? EffectiveFeed(t.idx) : FeedFor(t.id);
        if (!f.Feeds(s)) continue;
        ImGui::TextColored(seats_[f.owner].color, "+ %s (%s from %s)", DeviceLabel(t.id).c_str(), kModes[(int)f.mode].name, seats_[f.owner].name.c_str());
    }
    if (!shown) ImGui::TextColored(kDim, draggingDevice ? "Drop it here." : "Drag devices here, or use Pair device.");
    if (ImGui::SmallButton(pairingSeat_ == s ? "Waiting for input... (click to cancel)" : "Pair device")) {
        pairingSeat_ = (pairingSeat_ == s) ? -1 : s;
        pairingStart_ = ImGui::GetTime();
        pairingResult_.clear();
        g_rawInput.pressPending = false;
    }
    ImGui::SetItemTooltip("Then press a key or click on the device you want for %s.", seat.name.c_str());

    // ---- where its sound goes, its network address, its CPU cores: a row each
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    DrawSeatSound(s);
    DrawSeatAddress(seat, s);
    {
        const int cpuCount = std::min((int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), 64);
        int used = 0;
        for (int c = 0; c < cpuCount; ++c) used += seat.affinity == 0 || (seat.affinity >> c) & 1;
        RowIcon(RowIconKind::Cpu, ImGui::GetColorU32(kDim));
        char label[48];
        if (seat.affinity == 0) snprintf(label, sizeof(label), "All %d CPU cores", cpuCount);
        else snprintf(label, sizeof(label), "%d of %d CPU cores", used, cpuCount);
        // Looks like the rows above (a quiet field, not a call to action).
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_FrameBgHovered));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
        if (ImGui::Button(label, ImVec2(-FLT_MIN, 0))) ImGui::OpenPopup("cores");
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        ImGui::SetItemTooltip("Which CPU cores %s's programs may run on. All: Windows decides.", seat.name.c_str());
        if (ImGui::BeginPopup("cores")) {
            ImGui::TextColored(kDim, "CPU cores %s may use", seat.name.c_str());
            for (int c = 0; c < cpuCount; ++c) {
                if (c % 8) ImGui::SameLine();
                bool on = seat.affinity == 0 || (seat.affinity >> c) & 1;
                char lbl[8];
                snprintf(lbl, sizeof(lbl), "%d", c);
                if (ImGui::Checkbox(lbl, &on)) {
                    const uint64_t all = cpuCount >= 64 ? ~0ull : ((1ull << cpuCount) - 1);
                    uint64_t m = seat.affinity ? seat.affinity : all;
                    m = on ? (m | (1ull << c)) : (m & ~(1ull << c));
                    seat.affinity = (m == all) ? 0 : m;
                }
            }
            if (ImGui::SmallButton("All")) seat.affinity = 0;
            ImGui::EndPopup();
        }
    }
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    // The whole column takes a dropped device.
    if (draggingDevice && ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()))
        ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), Col(seat.color), fs * 0.5f, 0, 3.0f);
    DeviceDropTarget(s);
    ImGui::PopID();
}

void App::DrawRoom()
{
    if (!ImGui::Begin("Room")) { ImGui::End(); return; }
    RefreshMonitorsThrottled();
    const float fs = ImGui::GetFontSize();
    const float W = ImGui::GetContentRegionAvail().x;
    const std::vector<RoomTile> tiles = CollectRoomTiles();

    // ---- top: how many seats and how they are, and the monitors (gear: the Screens page)
    const ImVec2 top = ImGui::GetCursorScreenPos();
    const float picW = std::min(W * 0.4f, fs * 22), picH = fs * 7.0f;
    const float leftW = W - picW - fs;
    ImGui::BeginGroup();
    DrawSeatStatusLine();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + leftW);
    ImGui::TextColored(kDim, "Drag a device onto a seat to give it to that seat, or into Not assigned below to free it. "
                             "Click a device to see it work. Drag a seat's name onto a monitor to show it there.");
    ImGui::PopTextWrapPos();
    if (pairingSeat_ >= 0) {
        ImGui::TextColored(seats_[pairingSeat_].color, "Pairing %s:", seats_[pairingSeat_].name.c_str());
        ImGui::SameLine();
        ImGui::TextUnformatted("press a key or click on the device you want for it.");
        ImGui::SameLine();
        if (ImGui::SmallButton("Cancel")) pairingSeat_ = -1;
    } else if (!pairingResult_.empty()) {
        ImGui::TextColored(kGood, "Paired: %s", pairingResult_.c_str());
    }
    ImGui::EndGroup();
    const float leftBottom = ImGui::GetItemRectMax().y;

    const float picX = top.x + W - picW;
    const float ph = DrawRoomScreens(ImVec2(picX, top.y), picW - fs * 2.2f, picH);
    ImGui::SetCursorScreenPos(ImVec2(top.x + W - fs * 1.9f, top.y));
    if (ImGui::Button("##gear", ImVec2(fs * 1.9f, fs * 1.9f))) page_ = kPageScreens;
    {
        const ImVec2 g0 = ImGui::GetItemRectMin(), g1 = ImGui::GetItemRectMax();
        const ImVec2 c((g0.x + g1.x) * 0.5f, (g0.y + g1.y) * 0.5f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float r = fs * 0.45f;
        for (int i = 0; i < 8; ++i) { // a gear: teeth around a ring
            const float a = i * 3.14159f / 4;
            dl->AddLine(ImVec2(c.x + std::cos(a) * r, c.y + std::sin(a) * r), ImVec2(c.x + std::cos(a) * r * 1.45f, c.y + std::sin(a) * r * 1.45f),
                        IM_COL32_WHITE, std::max(1.5f, fs * 0.16f));
        }
        dl->AddCircle(c, r, IM_COL32_WHITE, 16, std::max(1.5f, fs * 0.14f));
        dl->AddCircleFilled(c, r * 0.35f, IM_COL32_WHITE);
    }
    ImGui::SetItemTooltip("Screens: where each seat's screen goes, its resolution and refresh rate");
    ImGui::SetCursorScreenPos(ImVec2(top.x, std::max(leftBottom, top.y + std::max(ph, fs * 1.9f)) + fs * 0.6f));

    // ---- a column per seat; more seats than fit wrap into rows
    const float gap = fs * 0.7f;
    const int perRow = std::clamp((int)((W + gap) / (fs * 15 + gap)), 1, std::max(1, seatCount_));
    const float colW = (W - gap * (perRow - 1)) / perRow;
    for (int s = 0; s < seatCount_; ++s) {
        if (s % perRow) ImGui::SameLine(0, gap);
        DrawSeatColumn(s, colW, tiles);
    }

    // ---- shared desks (KVM): devices the seats take turns at, in the same grid
    ImGui::Dummy(ImVec2(0, fs * 0.3f));
    for (int d = 0; d < (int)desks_.size(); ++d) {
        if (d % perRow) ImGui::SameLine(0, gap);
        DrawDeskCard(d, colW, tiles);
        if (d >= (int)desks_.size()) break; // removed
    }
    if ((int)desks_.size() < multiseat::kMaxDesks) {
        if (ImGui::SmallButton("+ Shared desk (KVM)")) {
            multiseat::DeskConfig desk;
            desk.name = "Shared desk " + std::to_string(desks_.size() + 1);
            desk.seats = 1ull | (seatCount_ > 1 ? 2ull : 0ull); // the Desktop and Seat 1 to start with
            desks_.push_back(desk);
        }
        ImGui::SameLine();
        ImGui::TextColored(kDim, "A keyboard, mouse, headset and screen that several seats take turns at, like a KVM switch.");
    }

    // ---- not assigned
    ImGui::Dummy(ImVec2(0, fs * 0.3f));
    const ImGuiPayload* dragging = ImGui::GetDragDropPayload();
    const bool draggingDevice = dragging && dragging->IsDataType(kDevicePayload);
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(kDim.x, kDim.y, kDim.z, 0.6f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.10f, 0.105f, 0.12f, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, fs * 0.5f);
    ImGui::BeginChild("tray", ImVec2(W, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    ImGui::TextUnformatted("Not assigned");
    ImGui::SameLine();
    ImGui::TextColored(kDim, "Every seat can use these (keyboards and mice type into the Desktop). Drop a device here to free it.");
    const float tw = ImGui::GetContentRegionAvail().x;
    const int perLine = std::max(1, (int)((tw + gap) / (fs * 14 + gap)));
    const float tileW = (tw - gap * (perLine - 1)) / perLine;
    int n = 0;
    for (const RoomTile& t : tiles) {
        if (t.seat >= 0 || t.desk >= 0) continue;
        if (n++ % perLine) ImGui::SameLine(0, gap); // a row is as tall as its tallest tile
        ImGui::BeginGroup();
        DrawDeviceTile(t, tileW);
        ImGui::EndGroup();
    }
    if (!n) ImGui::TextColored(kDim, "Nothing: every keyboard, mouse, controller and sound device belongs to a seat.");
    ImGui::EndChild();
    if (draggingDevice && ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()))
        ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), Col(ImVec4(1, 1, 1, 0.8f)), fs * 0.5f, 0, 3.0f);
    DeviceDropTarget(-1);

    DrawAccountPopups();
    DrawNewAddressPopup();
    ImGui::End();
}

void App::DrawSeatStepper()
{
    const float fs = ImGui::GetFontSize(), h = fs * 2.6f;
    const ImVec2 a = ImGui::GetCursorScreenPos();
    const float bw = fs * 1.9f, numW = fs * 1.8f, labelW = ImGui::CalcTextSize("Seats").x;
    const float w = fs * 0.8f + labelW + fs * 0.6f + bw + numW + bw + fs * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(a, ImVec2(a.x + w, a.y + h), Col(kPanel), fs * 0.4f);
    dl->AddRect(a, ImVec2(a.x + w, a.y + h), Col(kDim, 0.5f), fs * 0.4f);
    dl->AddText(ImVec2(a.x + fs * 0.8f, a.y + (h - fs) * 0.5f), Col(kDim), "Seats");
    float x = a.x + fs * 0.8f + labelW + fs * 0.6f;
    const float by = a.y + (h - bw) * 0.5f;
    ImGui::SetCursorScreenPos(ImVec2(x, by));
    ImGui::BeginDisabled(seatCount_ <= 1);
    if (ImGui::Button("-##seats", ImVec2(bw, bw))) --seatCount_;
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("One seat fewer (its settings are kept)");
    x += bw;
    char n[8];
    snprintf(n, sizeof(n), "%d", seatCount_ - 1);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
    const ImVec2 ts = ImGui::CalcTextSize(n);
    dl->AddText(ImVec2(x + (numW - ts.x) * 0.5f, a.y + (h - ts.y) * 0.5f), IM_COL32_WHITE, n);
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(x, by));
    ImGui::InvisibleButton("##count", ImVec2(numW, bw));
    ImGui::SetItemTooltip("Seats besides the Desktop (this PC's own desktop, always there). Each seat is a session\n"
                          "of its own with its own Windows account, shown on the monitors. Up to %d.", multiseat::kMaxSeats - 1);
    x += numW;
    ImGui::SetCursorScreenPos(ImVec2(x, by));
    ImGui::BeginDisabled(seatCount_ >= multiseat::kMaxSeats);
    if (ImGui::Button("+##seats", ImVec2(bw, bw))) ++seatCount_;
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("One seat more");
    ImGui::SetCursorScreenPos(a);
    ImGui::Dummy(ImVec2(w, h));
}
