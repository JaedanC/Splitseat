// Game controllers for XInput, one seat each.
//
// Every controller is its own device (each one behind an Xbox Wireless Adapter is a child USB
// device, USB\VID_045E&PID_0B12&IG_00\<pairing slot>&00&<controller id>), so the access filter
// already keeps a controller assigned to a seat out of every other seat. What is left is the
// player number. XInput numbers controllers per program, but starts from the controller's own
// "player light" (its LED state, IOCTL 0x8000E008): a controller still showing player 3 from an
// earlier program is player 3 in a seat too, and games that only read player 1 never see it.
// Only a controller with no player light gets the program's first free number, which XInput then
// writes back (xinput1_4!ProcessEnumeratedDevice, 2026-12-13). So when a controller starts
// belonging to a seat session, the service clears its player light (XUSB SET_STATE, LED off) and
// the seat's first game numbers it from player 1. Tested on real controllers: cleared, the next
// XInput program gave the controller the first free number.
#pragma once
#include <string>
#include <vector>

namespace gamepads {

struct Pad {
    std::string hidInstance;            // the HID device carrying the XInput (XUSB) interface
    std::vector<std::string> ancestors; // its parents up to the root, nearest first (upper-case)
    std::wstring path;                  // XUSB device interface path
};

std::vector<Pad> Enumerate();
// The XInput player number from the controller's player light: 1-4, 0 = none, -1 = error.
int ReadPlayer(const std::wstring& path, std::string* error = nullptr);
bool ClearPlayer(const std::wstring& path, std::string* error = nullptr);
// Switches a wireless controller off, as XInputPowerOffController does. A wireless controller is
// never restarted to put the filters on it (restarting its device disconnects it, and it
// reconnects as a new device): switched off, it gets the filters when it connects again.
bool PowerOff(const std::wstring& path, std::string* error = nullptr);

} // namespace gamepads
