// The drawn game controller (Dear ImGui), shared by the frontend's device panel and
// MultiseatPadView: an Xbox-like outline with the live state of every button, stick and trigger.
// Header-only, so multiseat_core itself does not need Dear ImGui; include it after <imgui.h>.
#pragma once
#include <imgui.h>
#include <imgui_internal.h> // ImBezierCubicCalc

#include <cmath>
#include <cstdint>
#include <vector>

namespace multiseat::paddraw {

// A controller's state in XInput's terms, whichever API it came from.
struct Pad {
    enum : uint16_t {
        Up = 0x0001, Down = 0x0002, Left = 0x0004, Right = 0x0008, Start = 0x0010, Back = 0x0020,
        LeftThumb = 0x0040, RightThumb = 0x0080, LB = 0x0100, RB = 0x0200, Guide = 0x0400,
        A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000,
    };
    uint16_t buttons = 0;
    float lx = 0, ly = 0, rx = 0, ry = 0; // -1..1, up positive
    float lt = 0, rt = 0;                 // 0..1
};

// The pad's height for a width: what DrawPad takes up.
inline float PadHeight(float w) { return w * 0.76f; }

// Draws the controller at the cursor, 'w' wide, and moves the cursor below it. 'centre' is
// written in the Xbox button (a player or pad number); 'on' is the colour of what is held.
inline void DrawPad(const Pad& p, float w, const char* centre, const ImVec4& onColour)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, PadHeight(w)));
    auto col = [](const ImVec4& c, float a = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * a)); };
    auto P = [&](float u, float v) { return ImVec2(o.x + u * w, o.y + v * w); };
    const ImU32 dark = col(ImVec4(0.11f, 0.11f, 0.13f, 1)), idle = col(ImVec4(0.42f, 0.44f, 0.48f, 1)), on = col(onColour);
    const ImU32 edge = col(ImVec4(0.62f, 0.66f, 0.74f, 0.9f));
    auto held = [&](uint16_t m) { return (p.buttons & m) != 0; };

    // Triggers (filled as far as pressed) and bumpers above the body.
    auto trigger = [&](float u, float v, const char* label) {
        const ImVec2 a(P(u, 0).x - 0.09f * w, P(0, 0.04f).y - 0.022f * w), b(P(u, 0).x + 0.09f * w, P(0, 0.04f).y + 0.022f * w);
        dl->AddRectFilled(a, b, dark, w * 0.014f);
        if (v > 0.01f) dl->AddRectFilled(a, ImVec2(a.x + (b.x - a.x) * (v > 1 ? 1 : v), b.y), on, w * 0.014f);
        dl->AddRect(a, b, edge, w * 0.014f, 0, 1.2f);
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), IM_COL32_WHITE, label);
    };
    trigger(0.22f, p.lt, "LT");
    trigger(0.78f, p.rt, "RT");
    auto bumper = [&](float u, bool h, const char* label) {
        const ImVec2 a(P(u, 0).x - 0.10f * w, P(0, 0.104f).y - 0.02f * w), b(P(u, 0).x + 0.10f * w, P(0, 0.104f).y + 0.02f * w);
        dl->AddRectFilled(a, b, h ? on : idle, w * 0.02f);
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), IM_COL32_WHITE, label);
    };
    bumper(0.22f, held(Pad::LB), "LB");
    bumper(0.78f, held(Pad::RB), "RB");

    // Body: the right half as cubic segments (control 1, control 2, end), the left half its mirror.
    static const float kRight[][6] = {
        { 0.56f, 0.165f, 0.60f, 0.165f, 0.645f, 0.163f }, { 0.70f, 0.160f, 0.75f, 0.128f, 0.80f, 0.128f },
        { 0.87f, 0.128f, 0.915f, 0.18f, 0.935f, 0.26f },  { 0.965f, 0.36f, 0.995f, 0.52f, 0.99f, 0.63f },
        { 0.985f, 0.735f, 0.905f, 0.75f, 0.865f, 0.715f }, { 0.815f, 0.68f, 0.775f, 0.59f, 0.725f, 0.57f },
        { 0.66f, 0.548f, 0.57f, 0.545f, 0.50f, 0.545f },
    };
    std::vector<ImVec2> half{ ImVec2(0.50f, 0.165f) };
    for (const auto& c : kRight) {
        const ImVec2 p0 = half.back();
        for (int k = 1; k <= 10; ++k)
            half.push_back(ImBezierCubicCalc(p0, ImVec2(c[0], c[1]), ImVec2(c[2], c[3]), ImVec2(c[4], c[5]), k / 10.0f));
    }
    std::vector<ImVec2> outline;
    for (const ImVec2& q : half) outline.push_back(P(q.x, q.y));
    for (size_t k = half.size() - 1; k-- > 1;) outline.push_back(P(1.0f - half[k].x, half[k].y));
    dl->AddConcavePolyFilled(outline.data(), (int)outline.size(), col(ImVec4(0.19f, 0.20f, 0.23f, 1)));
    dl->AddPolyline(outline.data(), (int)outline.size(), edge, ImDrawFlags_Closed, 2.0f);

    // Sticks: the dot shows the position; the ring lights when the stick is clicked in.
    auto stick = [&](ImVec2 c, float x, float y, bool click) {
        const float r = 0.062f * w;
        dl->AddCircleFilled(c, r * 1.25f, dark, 32);
        dl->AddCircle(c, r * 1.25f, click ? on : col(ImVec4(0.62f, 0.66f, 0.74f, 0.6f)), 32, click ? 3.0f : 1.5f);
        const bool moved = std::fabs(x) > 0.12f || std::fabs(y) > 0.12f;
        dl->AddCircleFilled(ImVec2(c.x + x * r * 0.7f, c.y - y * r * 0.7f), r * 0.6f, moved ? on : idle, 28);
    };
    stick(P(0.255f, 0.33f), p.lx, p.ly, held(Pad::LeftThumb));
    stick(P(0.625f, 0.47f), p.rx, p.ry, held(Pad::RightThumb));
    // D-pad: the cross, with the arms that are held lit.
    {
        const ImVec2 c = P(0.375f, 0.47f);
        const float a = 0.059f * w, t = 0.021f * w;
        dl->AddRectFilled(ImVec2(c.x - a, c.y - t), ImVec2(c.x + a, c.y + t), dark, w * 0.006f);
        dl->AddRectFilled(ImVec2(c.x - t, c.y - a), ImVec2(c.x + t, c.y + a), dark, w * 0.006f);
        auto arm = [&](float dx, float dy, uint16_t m) {
            if (!held(m)) return;
            const ImVec2 q(c.x + dx * 0.038f * w, c.y + dy * 0.038f * w);
            dl->AddRectFilled(ImVec2(q.x - t, q.y - t), ImVec2(q.x + t, q.y + t), on, w * 0.006f);
        };
        arm(0, -1, Pad::Up);
        arm(0, 1, Pad::Down);
        arm(-1, 0, Pad::Left);
        arm(1, 0, Pad::Right);
    }
    // Face buttons (bright while held), View, Menu and the Xbox button.
    struct Face { uint16_t m; const char* label; float u, v; ImVec4 c; };
    const Face face[] = {
        { Pad::A, "A", 0.745f, 0.388f, ImVec4(0.30f, 0.80f, 0.35f, 1) }, { Pad::B, "B", 0.80f, 0.33f, ImVec4(0.90f, 0.30f, 0.30f, 1) },
        { Pad::X, "X", 0.69f, 0.33f, ImVec4(0.30f, 0.55f, 0.95f, 1) },   { Pad::Y, "Y", 0.745f, 0.272f, ImVec4(0.95f, 0.80f, 0.25f, 1) },
    };
    for (const Face& f : face) {
        dl->AddCircleFilled(P(f.u, f.v), 0.027f * w, col(f.c, held(f.m) ? 1.0f : 0.28f), 24);
        if (held(f.m)) dl->AddCircle(P(f.u, f.v), 0.031f * w, IM_COL32_WHITE, 24, 2.0f);
        const ImVec2 ts = ImGui::CalcTextSize(f.label);
        dl->AddText(ImVec2(P(f.u, f.v).x - ts.x / 2, P(f.u, f.v).y - ts.y / 2), IM_COL32_WHITE, f.label);
    }
    dl->AddCircleFilled(P(0.43f, 0.33f), 0.018f * w, held(Pad::Back) ? on : idle, 20);
    dl->AddCircleFilled(P(0.57f, 0.33f), 0.018f * w, held(Pad::Start) ? on : idle, 20);
    dl->AddCircleFilled(P(0.50f, 0.235f), 0.042f * w, held(Pad::Guide) ? on : dark, 32);
    dl->AddCircle(P(0.50f, 0.235f), 0.042f * w, col(ImVec4(0.75f, 0.85f, 1.0f, 0.8f)), 32, 2.0f);
    if (centre && *centre) {
        ImFont* font = ImGui::GetFont();
        const float size = ImGui::GetFontSize() * 1.3f;
        const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, centre);
        dl->AddText(font, size, ImVec2(P(0.5f, 0).x - ts.x / 2, P(0, 0.235f).y - ts.y / 2), IM_COL32_WHITE, centre);
    }
}

} // namespace multiseat::paddraw
