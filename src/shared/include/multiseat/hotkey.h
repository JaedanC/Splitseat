// Multiseat's keyboard shortcuts ("Ctrl+Alt+PageUp"): parsed from the config, given to the input
// filter (scan code + modifiers, which it catches on every filtered keyboard) and registered
// by the frontend as a fallback (virtual key) for keyboards the filter is not on.
#pragma once
#include <cstdint>
#include <string>

namespace multiseat {

// Same values as MSIN_HOTKEY_MOD_* (input_ioctl.h).
inline constexpr uint32_t kHotkeyCtrl = 1, kHotkeyAlt = 2, kHotkeyShift = 4, kHotkeyWin = 8;

struct HotkeyKey {
    const char* name; // as written in the config and shown ("PageDown")
    uint16_t vk;      // Win32 virtual key
    uint8_t scan;     // set-1 scan code (the filter ignores the E0 prefix)
};

struct Hotkey {
    uint32_t mods = 0;
    const HotkeyKey* key = nullptr;
    // A usable shortcut: a key plus Ctrl, Alt or Win (Shift alone would swallow typing).
    bool Valid() const { return key && (mods & (kHotkeyCtrl | kHotkeyAlt | kHotkeyWin)); }
};

inline constexpr char kDefaultHotkeyViews[] = "Ctrl+Alt+PageUp";    // show/hide every seat screen (go to the Desktop)
inline constexpr char kDefaultHotkeyNext[] = "Ctrl+Alt+PageDown"; // this PC's keyboard and mouse to the next seat
inline constexpr char kDefaultHotkeyDesk[] = "Ctrl+Alt+Insert";   // a shared desk's keyboard: that desk to its next seat

// Keys a shortcut may use (letters, digits, F1-F12, navigation keys); count in 'n'.
const HotkeyKey* HotkeyKeys(size_t& n);
const HotkeyKey* FindHotkeyKey(uint16_t vk);
// "Ctrl+Alt+PageUp" (any case, "+" separated). False if it is not a valid shortcut.
bool ParseHotkey(const std::string& text, Hotkey& out);
std::string FormatHotkey(const Hotkey& h); // "Ctrl+Alt+PageUp"
// "" if usable, otherwise why not (reserved by Windows, no modifier...).
std::string HotkeyProblem(const Hotkey& h);

} // namespace multiseat
