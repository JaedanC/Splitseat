// How seats' screens are placed on physical monitors: the compositor's layout.
//
// A layout is a list of views, drawn back to front. A view shows one seat's desktop either
// in a rectangle of a physical monitor (borderless, topmost; covering the whole monitor it
// can be scanned out directly) or in a normal movable window (test mode). Views in the same
// KVM group share a place on screen and only one of them is shown at a time.
//
// Stored in the config ([display] section) so the compositor can restore it on its own, and
// sent to the running compositor by the frontend whenever it changes.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace multiseat {

enum class ViewFit : uint8_t {
    Letterbox, // whole seat screen visible, black bars to keep its aspect ratio
    Stretch,   // fill the view, aspect ratio ignored
    Fill,      // fill the view, cropped to keep the aspect ratio
};

enum class ViewState : uint8_t {
    NoSession = 0, // the seat has no session (or its account is unknown)
    NoSignal = 1,  // session exists, but its display driver publishes no frames
    Live = 2,
    NoMonitor = 3, // the view's monitor is not connected
};

struct DisplayView {
    int seat = 0;             // seat index
    std::string monitor;      // monitor PnP instance ID (upper-case); empty = framed window
    float x = 0, y = 0, w = 1, h = 1; // rectangle within the monitor, fractions of its size
    int winX = 100, winY = 100, winW = 960, winH = 540; // framed window, desktop coordinates
    ViewFit fit = ViewFit::Letterbox;
    int kvmGroup = 0;         // 0 = always shown; N = only the group's active view is shown
    bool IsWindow() const { return monitor.empty(); }
};

struct DisplayLayout {
    std::vector<DisplayView> views;   // back to front
    std::map<int, int> kvmActive;     // KVM group -> index into views of the shown one
    bool operator==(const DisplayLayout& o) const;
};

// One "view=" line per view plus "kvm=" lines; the body of the config's [display] section.
std::string SerializeDisplayLayout(const DisplayLayout& l);
void ParseDisplayLine(const std::string& key, const std::string& value, DisplayLayout& l);
DisplayLayout ParseDisplayLayout(const std::string& text);

// The view of group g that is shown (index into views), or -1.
int ActiveKvmView(const DisplayLayout& l, int group);

// The session a seat's account is signed in to (first active or connected one), 0 = none.
// "test:N" maps to test frame source N (MSSF_TEST_SESSION_BASE + N, tools/testsource).
uint32_t SessionForAccount(const std::string& account);

// Control pipe of the compositor running in the given session.
std::wstring CompositorPipeName(uint32_t session);

} // namespace multiseat
