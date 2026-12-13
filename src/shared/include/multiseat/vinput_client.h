// User-mode client for the Multiseat virtual input driver (drivers/vinput).
// Shared by MultiseatVInputCtl and the frontend's Virtual Input window.
// Errors come back as human-readable text instead of being printed.
#pragma once
#include <multiseat/vinput_ioctl.h>

#include <atomic>
#include <string>
#include <vector>

namespace multiseat {

enum class VInputState { NotInstalled, AccessDenied, Ready };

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
