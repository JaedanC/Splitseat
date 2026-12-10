#include <multiseat/hotkey.h>
#include <multiseat/strings.h>

#include <windows.h>



namespace multiseat {

namespace {

const HotkeyKey kKeys[] = {
    { "Home", VK_HOME, 0x47 }, { "End", VK_END, 0x4F }, { "PageUp", VK_PRIOR, 0x49 }, { "PageDown", VK_NEXT, 0x51 },
    { "Insert", VK_INSERT, 0x52 }, { "Up", VK_UP, 0x48 }, { "Down", VK_DOWN, 0x50 }, { "Left", VK_LEFT, 0x4B }, { "Right", VK_RIGHT, 0x4D },
    { "F1", VK_F1, 0x3B }, { "F2", VK_F2, 0x3C }, { "F3", VK_F3, 0x3D }, { "F4", VK_F4, 0x3E }, { "F5", VK_F5, 0x3F }, { "F6", VK_F6, 0x40 },
    { "F7", VK_F7, 0x41 }, { "F8", VK_F8, 0x42 }, { "F9", VK_F9, 0x43 }, { "F10", VK_F10, 0x44 }, { "F11", VK_F11, 0x57 }, { "F12", VK_F12, 0x58 },
    { "1", '1', 0x02 }, { "2", '2', 0x03 }, { "3", '3', 0x04 }, { "4", '4', 0x05 }, { "5", '5', 0x06 },
    { "6", '6', 0x07 }, { "7", '7', 0x08 }, { "8", '8', 0x09 }, { "9", '9', 0x0A }, { "0", '0', 0x0B },
    { "Q", 'Q', 0x10 }, { "W", 'W', 0x11 }, { "E", 'E', 0x12 }, { "R", 'R', 0x13 }, { "T", 'T', 0x14 }, { "Y", 'Y', 0x15 },
    { "U", 'U', 0x16 }, { "I", 'I', 0x17 }, { "O", 'O', 0x18 }, { "P", 'P', 0x19 }, { "A", 'A', 0x1E }, { "S", 'S', 0x1F },
    { "D", 'D', 0x20 }, { "F", 'F', 0x21 }, { "G", 'G', 0x22 }, { "H", 'H', 0x23 }, { "J", 'J', 0x24 }, { "K", 'K', 0x25 },
    { "L", 'L', 0x26 }, { "Z", 'Z', 0x2C }, { "X", 'X', 0x2D }, { "C", 'C', 0x2E }, { "V", 'V', 0x2F }, { "B", 'B', 0x30 },
    { "N", 'N', 0x31 }, { "M", 'M', 0x32 },
};

} // namespace

const HotkeyKey* HotkeyKeys(size_t& n)
{
    n = sizeof(kKeys) / sizeof(kKeys[0]);
    return kKeys;
}

const HotkeyKey* FindHotkeyKey(uint16_t vk)
{
    for (auto& k : kKeys)
        if (k.vk == vk) return &k;
    return nullptr;
}

bool ParseHotkey(const std::string& text, Hotkey& out)
{
    out = Hotkey{};
    size_t start = 0;
    while (start <= text.size()) {
        size_t plus = text.find('+', start);
        if (plus == std::string::npos) plus = text.size();
        std::string part = text.substr(start, plus - start);
        while (!part.empty() && part.front() == ' ') part.erase(part.begin());
        while (!part.empty() && part.back() == ' ') part.pop_back();
        if (EqualsI(part, "Ctrl") || EqualsI(part, "Control")) out.mods |= kHotkeyCtrl;
        else if (EqualsI(part, "Alt")) out.mods |= kHotkeyAlt;
        else if (EqualsI(part, "Shift")) out.mods |= kHotkeyShift;
        else if (EqualsI(part, "Win")) out.mods |= kHotkeyWin;
        else {
            if (out.key) return false; // two keys
            for (auto& k : kKeys)
                if (EqualsI(part, k.name) || (EqualsI(part, "PgDn") && k.vk == VK_NEXT) || (EqualsI(part, "PgUp") && k.vk == VK_PRIOR)) out.key = &k;
            if (!out.key) return false;
        }
        start = plus + 1;
    }
    return HotkeyProblem(out).empty();
}

std::string FormatHotkey(const Hotkey& h)
{
    std::string s;
    if (h.mods & kHotkeyCtrl) s += "Ctrl+";
    if (h.mods & kHotkeyAlt) s += "Alt+";
    if (h.mods & kHotkeyShift) s += "Shift+";
    if (h.mods & kHotkeyWin) s += "Win+";
    return s + (h.key ? h.key->name : "?");
}

std::string HotkeyProblem(const Hotkey& h)
{
    if (!h.key) return "press a key together with Ctrl, Alt or Win";
    if (!(h.mods & (kHotkeyCtrl | kHotkeyAlt | kHotkeyWin))) return "it needs Ctrl, Alt or Win as well, or it would swallow normal typing";
    // Remote Desktop and Hyper-V windows keep these for themselves: the PC never sees them there.
    if (h.mods == (kHotkeyCtrl | kHotkeyAlt) && h.key->vk == VK_END) return "Ctrl+Alt+End is Ctrl+Alt+Del in a Hyper-V or Remote Desktop window";
    if (h.mods == (kHotkeyCtrl | kHotkeyAlt) && h.key->vk == VK_HOME) return "Hyper-V and Remote Desktop windows keep Ctrl+Alt+Home for themselves";
    if (h.mods == kHotkeyWin) return "Windows uses Win+key shortcuts itself";
    if (h.mods == kHotkeyAlt && h.key->vk == VK_F4) return "Alt+F4 closes windows";
    return {};
}

} // namespace multiseat
