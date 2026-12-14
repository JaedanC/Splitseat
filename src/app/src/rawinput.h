// Raw Input monitor for the frontend's own session: live per-device input
// stream and the "press a key on the device" pairing flow.
//
// It also keeps each device's live state for the device inspector: the keys held down, the
// mouse's recent movement and buttons, a controller's buttons and sticks. A keyboard or mouse
// routed to a seat while Splitseat is on never reaches this session, so it shows nothing then.
#pragma once
#include <windows.h>
#include <cstdint>
#include <deque>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

struct RawDeviceStats {
    std::string instanceId;
    std::string type;          // Keyboard / Mouse / HID
    uint64_t events = 0;
    double lastEventTime = 0;  // ImGui time
    std::string last;          // human-readable last event

    // Keyboard: virtual keys held now (left/right Shift, Ctrl, Alt told apart).
    std::set<UINT> keysDown;
    // Mouse: buttons held (bit 0 left, 1 right, 2 middle, 3 back, 4 forward), wheel turns recently,
    // and its recent path (relative moves added up, newest last).
    unsigned buttons = 0;
    double wheelTime = -100;
    struct Point { float x, y; double t; };
    float px = 0, py = 0;
    std::deque<Point> trail;
    // HID controller: buttons held (usage numbers, 1 = first), axes -1..1 (X, Y, Z, Rx, Ry, Rz),
    // hat switch 0-7 (-1 = centred).
    std::vector<unsigned> padButtons;
    float axes[6] = {};
    bool hasAxis[6] = {};
    int hat = -1;
    std::vector<uint8_t> preparsed; // HIDP_PREPARSED_DATA for decoding its reports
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
