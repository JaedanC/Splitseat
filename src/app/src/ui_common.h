// Small UI helpers and palette shared by the frontend's views.
#pragma once
#include "probes.h"
#include <multiseat/protocol.h>
#include <multiseat/seat_colors.h>
#include <array>
#include <imgui.h>
#include <string>

namespace ui {

inline constexpr const char* kDevicePayload = "MS_DEVICE"; // payload = NUL-terminated instance ID

// Seat colours (multiseat::SeatColor: blue, orange, green, purple, red, teal, yellow, pink, then more).
inline const std::array<ImVec4, multiseat::kMaxSeats> kSeatColors = [] {
    std::array<ImVec4, multiseat::kMaxSeats> a{};
    for (int i = 0; i < multiseat::kMaxSeats; ++i) {
        const multiseat::Rgb c = multiseat::SeatColor(i);
        a[i] = ImVec4(c.r, c.g, c.b, 1.0f);
    }
    return a;
}();
inline const ImVec4 kBad = { 1.0f, 0.30f, 0.30f, 1.0f };
inline const ImVec4 kWarn = { 1.0f, 0.75f, 0.25f, 1.0f };
inline const ImVec4 kGood = { 0.35f, 0.85f, 0.40f, 1.0f };
inline const ImVec4 kDim = { 0.55f, 0.55f, 0.55f, 1.0f };

inline const char* KindIcon(DeviceKind k)
{
    switch (k) {
    case DeviceKind::Controller: return "[CTL]";
    case DeviceKind::RootHub:    return "[ROOT]";
    case DeviceKind::Hub:        return "[HUB]";
    case DeviceKind::Keyboard:   return "[KBD]";
    case DeviceKind::Mouse:      return "[MOU]";
    case DeviceKind::Gamepad:    return "[PAD]";
    case DeviceKind::Audio:      return "[AUD]";
    case DeviceKind::Monitor:    return "[MON]";
    case DeviceKind::Display:    return "[GPU]";
    case DeviceKind::Hid:        return "[HID]";
    case DeviceKind::UsbDevice:  return "[USB]";
    default:                     return "[DEV]";
    }
}

// Small line drawing of a device kind (keyboard, mouse, gamepad, headset, monitor, hub, plug),
// centred on c, about 'size' across (app_room.cpp).
void DeviceGlyph(ImDrawList* dl, DeviceKind k, ImVec2 c, float size, ImU32 col);
// Draws the glyph at the cursor and moves the cursor past it (same line).
void DeviceGlyphHere(DeviceKind k, ImU32 col);
// How Splitseat recognises a device: a tag (its serial number) or a plug (its USB port); and a
// sharing mode's icon (nothing for Exclusive). Centred on c, about 'size' across (app_tiles.cpp).
void IdentityIcon(ImDrawList* dl, bool serial, ImVec2 c, float size, ImU32 col);
void ModeIcon(ImDrawList* dl, multiseat::SharingMode m, ImVec2 c, float size, ImU32 col);
// A small icon at the start of a row (one frame tall), then SameLine (app_room.cpp).
enum class RowIconKind { Sound, Network, Cpu };
void RowIcon(RowIconKind k, ImU32 col);

inline constexpr uint32_t KindBit(DeviceKind k) { return 1u << (int)k; }

// What each sharing mode does, which devices it makes sense for, and whether
// it feeds more than the owning seat. Order matches multiseat::SharingMode.
struct ModeInfo {
    const char* name;
    const char* summary;
    uint32_t kinds;  // DeviceKind bits the mode applies to
    bool shares;     // feeds extra seats besides the owner
    uint32_t works;  // DeviceKind bits it is built for; the others show it greyed out (docs/design-notes.md)
    const char* why; // why it is greyed out where it is not built
};
inline constexpr uint32_t kInputKinds = KindBit(DeviceKind::Keyboard) | KindBit(DeviceKind::Mouse) | KindBit(DeviceKind::Gamepad) | KindBit(DeviceKind::Hid);
inline const ModeInfo kModes[] = {
    { "Exclusive",
      "Only the owning seat can use this device; the other seats cannot open it. Keyboards and mice type into the seat "
      "through its own virtual keyboard and mouse, so moving them to another seat does not look like an unplug.",
      ~0u, false, ~0u, "" },
    { "Broadcast",
      "Everything typed, moved or pressed goes to its own seat and to each seat it also feeds, all at the same time. "
      "Example: one keyboard typing into every seat at once, or one controller playing in two seats. A keyboard or "
      "mouse feeds only one seat while all keyboards and mice go to one seat (the top bar's KVM step); a controller "
      "feeds its seats whatever the keyboards do.",
      kInputKinds, true, KindBit(DeviceKind::Keyboard) | KindBit(DeviceKind::Mouse) | KindBit(DeviceKind::Gamepad),
      "Not built for other HID devices: keyboards, mice and controllers only." },
    { "KVM",
      "Feeds one seat at a time; a hotkey switches which seat receives it. On a monitor it shows one seat at a time.",
      kInputKinds | KindBit(DeviceKind::Monitor), true, 0,
      "Use a shared desk instead: \"+ Shared desk (KVM)\" under the seats on the Room page. For a screen alone, the "
      "Screens page's KVM groups." },
    { "Split keys",
      "Different keys go to different seats, e.g. WASD to Seat 1 and the arrow keys to Seat 2, so two players share one keyboard.",
      KindBit(DeviceKind::Keyboard), true, 0, "Not built yet." },
    { "Split-screen",
      "The compositor tiles the seats onto this one monitor: two side by side or stacked, or a 2x2 grid.",
      KindBit(DeviceKind::Monitor), true, 0,
      "Set on the Screens page instead: drag several seats onto this monitor's picture." },
    { "Mix",
      "Speakers or headset: the sound of every seat it also feeds plays on it too, mixed together. Each seat sets its own "
      "volume and balance under its sound (e.g. Seat 1 left, Seat 2 right). A seat with its own headphones or speakers "
      "plays on those instead.",
      KindBit(DeviceKind::Audio), true, KindBit(DeviceKind::Audio), "" },
    { "Fan-out",
      "Microphone: the one capture is copied to every seat's virtual microphone, so each seat hears the same mic.",
      KindBit(DeviceKind::Audio), true, 0, "Not built yet: the seats have no microphones of their own yet." },
    { "Passthrough",
      "The owning seat gets the real device instead of a virtual one, and every other seat is blocked from opening it. "
      "Needed for force feedback, RGB/vendor tools and anti-cheat that rejects virtual devices. "
      "Moving it to another seat looks like an unplug to the game.",
      kInputKinds | KindBit(DeviceKind::Audio) | KindBit(DeviceKind::UsbDevice) | KindBit(DeviceKind::Other), false, 0,
      "Not needed here: Exclusive already gives controllers, sound and USB devices to the seat as the real device. "
      "Not built for keyboards and mice (they always go through the seat's virtual keyboard and mouse)." },
};

inline bool ContainsI(const std::string& hay, const char* needle)
{
    if (!needle || !*needle) return true;
    return ToUpper(hay).find(ToUpper(needle)) != std::string::npos;
}

// Small filled square in a seat's colour, followed by SameLine().
inline void SeatChip(const ImVec4& c)
{
    ImVec2 p = ImGui::GetCursorScreenPos();
    float h = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y + 2), ImVec2(p.x + h - 4, p.y + h - 2), ImGui::GetColorU32(c), 2.0f);
    ImGui::Dummy(ImVec2(h - 2, h));
    ImGui::SameLine();
}

// Rounded label: filled for a direct assignment, outlined when inherited.
inline void SeatBadge(const char* text, const ImVec4& c, bool filled)
{
    const ImVec2 pad(6, 1);
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 q(p.x + ts.x + pad.x * 2, p.y + ts.y + pad.y * 2);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (filled) {
        dl->AddRectFilled(p, q, ImGui::GetColorU32(ImVec4(c.x * 0.45f, c.y * 0.45f, c.z * 0.45f, 1)), 4.0f);
        dl->AddRect(p, q, ImGui::GetColorU32(c), 4.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), IM_COL32_WHITE, text);
    } else {
        dl->AddRect(p, q, ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, 0.6f)), 4.0f);
        dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), ImGui::GetColorU32(c), text);
    }
    ImGui::Dummy(ImVec2(q.x - p.x, q.y - p.y));
}

inline void HelpMarker(const char* text)
{
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

} // namespace ui
