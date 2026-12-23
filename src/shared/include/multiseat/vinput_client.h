// User-mode client for the Multiseat virtual input driver (drivers/vinput).
// Shared by MultiseatVInputCtl and the frontend's Virtual Input window.
// Errors come back as human-readable text instead of being printed.
#pragma once
#include <multiseat/vinput_ioctl.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace multiseat {

enum class VInputState { NotInstalled, AccessDenied, Ready };

// A virtual pad's state, in XInput's terms (both pad kinds take the same).
struct PadState {
    enum : uint16_t {
        Up = 0x0001, Down = 0x0002, Left = 0x0004, Right = 0x0008, Start = 0x0010, Back = 0x0020,
        LeftThumb = 0x0040, RightThumb = 0x0080, LeftShoulder = 0x0100, RightShoulder = 0x0200, Guide = 0x0400,
        A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000,
    };
    uint16_t buttons = 0;
    uint8_t leftTrigger = 0, rightTrigger = 0;     // 0..255
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;        // -32768..32767, up is positive (as XInput)
};

const char* PadKindName(ULONG kind); // "XInput pad", "GameInput pad", "keyboard", "mouse"
inline bool IsPadKind(ULONG kind) { return kind == MSVI_KIND_XINPUT_PAD || kind == MSVI_KIND_GAMEINPUT_PAD; }

class VInputClient {
public:
    VInputClient() = default;
    ~VInputClient();
    VInputClient(const VInputClient&) = delete;
    VInputClient& operator=(const VInputClient&) = delete;

    // Opens the driver's control interface (admin only).
    VInputState Open();
    void Close();
    bool IsOpen() const { return h_ != INVALID_HANDLE_VALUE; }
    const std::string& LastError() const { return error_; }

    bool List(std::vector<MSVI_DEVICE_INFO>& out);
    ULONG Create(ULONG kind, ULONG index);          // 0 on failure
    bool Destroy(ULONG id);                         // id 0 = all

    bool KeyReport(ULONG id, UCHAR modifiers, UCHAR key);
    bool MouseReport(ULONG id, UCHAR buttons, int dx, int dy, int wheel);
    // Types US-layout ASCII (press + release per character). 'cancel' may be null.
    bool TypeText(ULONG id, const std::string& text, const std::atomic<bool>* cancel = nullptr);
    // "ctrl+shift+esc", "enter", "f5", "win+r", "a"...
    bool PressCombo(ULONG id, const std::string& combo);
    bool Move(ULONG id, int dx, int dy);            // any size; split into +-127 steps
    bool Click(ULONG id, UCHAR buttonMask);
    bool Scroll(ULONG id, int notches);

    // Pads (MSVI_KIND_XINPUT_PAD / MSVI_KIND_GAMEINPUT_PAD); the layouts are in vinput_client.cpp.
    ULONG CreatePad(ULONG kind, ULONG index);       // 0 on failure
    bool PadReport(ULONG id, ULONG kind, const PadState& s);
    bool PadOutput(ULONG id, MSVI_OUTPUT_OUT& out); // what Windows last sent it (rumble, LEDs)

    // Installation (elevated). Install creates the Root\MultiseatVInput device node
    // and installs the INF on it; Uninstall removes those device nodes.
    static bool InstallDriver(const std::wstring& infPath, bool& rebootNeeded, std::string& error);
    static int UninstallDriver(std::string& error);  // number of devices removed, -1 on failure

private:
    bool Ioctl(DWORD code, const void* in, DWORD inLen, void* out = nullptr, DWORD outLen = 0);
    bool SendReport(ULONG id, const UCHAR* data, ULONG len);

    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::string error_;
};

// US-layout ASCII -> HID usage (+ shift). False for unsupported characters.
bool AsciiToHidUsage(char c, UCHAR& usage, bool& shift);

} // namespace multiseat
