// Raw Input monitor for the frontend's own session: live per-device input
// stream and the "press a key on the device" pairing flow.
#pragma once
#include <windows.h>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

struct RawDeviceStats {
    std::string instanceId;
    std::string type;          // Keyboard / Mouse / HID
    uint64_t events = 0;
    double lastEventTime = 0;  // ImGui time
    std::string last;          // human-readable last event
};

struct RawInputMonitor {
    std::unordered_map<HANDLE, RawDeviceStats> devices;
    static constexpr size_t kLogLines = 500;
    std::deque<std::string> log; // recent events, newest last, at most kLogLines
    // Set when a key-down / button-down arrives; consumed by the pairing flow.
    std::string lastPressInstanceId;
    bool pressPending = false;

    bool Register(HWND hwnd);
    void OnInput(HRAWINPUT h, double now);
    void OnDeviceChange(WPARAM arrival, HANDLE h);
    void Log(std::string line); // appends, dropping the oldest beyond kLogLines
};
extern RawInputMonitor g_rawInput;
