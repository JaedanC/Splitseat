// Reading XInput (Xbox-style) controllers directly by device, not by XInput's player slots.
//
// XInput numbers controllers 1-4 per program and does not say which device a slot is. Every
// XInput controller has an XUSB device interface (xusb22.sys or xinputhid.sys); opening it and
// asking for its state (IOCTL 0x8000E00C, the request xinput1_4 makes) gives that one device's
// buttons, triggers and sticks. Layout of the version 0x0101 reply, 29 bytes (learnt from a
// virtual pad with known state, 2026-12-23): [2] status (1 = connected), [4..7] packet number,
// [11..12] buttons (XINPUT_GAMEPAD bits), [13] left trigger, [14] right trigger,
// [15..22] LX, LY, RX, RY (int16, up positive).
// The access filter lets a session open only its own seat's controllers.
#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace multiseat::xusb {

struct Device {
    std::wstring path;       // XUSB interface path
    std::string instanceId;  // upper-cased instance ID of the device carrying it (the HID collection, or the USB device for xusb22)
    std::string containerId; // "{XXXXXXXX-...}" upper case, like the device tree's: the physical device it is part of
};

struct State {
    bool connected = false;
    DWORD packet = 0;
    WORD buttons = 0;        // XINPUT_GAMEPAD_* bits
    BYTE leftTrigger = 0, rightTrigger = 0;
    SHORT lx = 0, ly = 0, rx = 0, ry = 0;
};

std::vector<Device> Enumerate();
HANDLE Open(const std::wstring& path); // INVALID_HANDLE_VALUE on failure (GetLastError: 5 = another seat's)
bool ReadState(HANDLE h, State& out);
// Opens, reads and closes again: nothing is left open (an open handle can make a program
// "refuse" the controller's restart). False: gone, or not this session's to read.
bool ReadStateOnce(const std::wstring& path, State& out);
// Being used: a button held, a trigger pressed or a stick pushed past a resting controller's
// drift; or (with 'before') a clear change since then.
bool InUse(const State& now, const State* before = nullptr);

} // namespace multiseat::xusb
