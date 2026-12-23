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
#include <functional>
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
    // Which of the seat's monitors this view shows. A seat has as many monitors as its views
    // use (0, 1, ...): views of one seat with different numbers extend its desktop, views with
    // the same number mirror that monitor.
    int seatMonitor = 0;
    // The seat monitor's resolution: native = the pixel size of the first view showing it (so
    // nothing is scaled), otherwise resW x resH.
    bool native = true;
    int resW = 1920, resH = 1080;
    // The seat monitor's refresh rate: 0 = the refresh rate of the physical monitor this view is
    // shown on (so a 240 Hz monitor gets 240 frames a second), otherwise this many Hz.
    int hz = 0;
    // Shown only while this seat has the PC's own keyboard and mouse (KVM, Ctrl+Alt+PageDown):
    // for a seat that takes over a whole monitor it shares with the Desktop. Off (the default,
    // also for new views) = always shown.
    bool focusOnly = false;
    // A shared desk's view (Config::desks, 1-based; 0 = none): shown only while it is this seat's
    // turn at that desk. The frontend makes these itself, one per seat of a desk with a screen.
    int desk = 0;
    // A fixed resolution's view keeps that resolution's aspect ratio when it is resized (in the
    // editor, and the framed window's own frame), so the seat's screen fills it exactly. Ignored
    // for a native resolution, which follows the view's shape.
    bool keepAspect = false;
    bool KeepsAspect() const { return keepAspect && !native && resW > 0 && resH > 0; }
    bool IsWindow() const { return monitor.empty(); }
};

constexpr int kMaxSeatMonitors = 4; // = MSSD_MAX_MONITORS

constexpr int kMinSeatHz = 24, kMaxSeatHz = 240; // what the seat display offers (its EDID range)

struct SeatMonitorSpec {
    int width = 1920, height = 1080;
    int hz = 60;
    bool operator==(const SeatMonitorSpec& o) const { return width == o.width && height == o.height && hz == o.hz; }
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

// The monitors seat 'seat' needs (index = DisplayView::seatMonitor), empty if it has no view.
// viewPixels gives a view's drawable size in pixels (false if it is not placed, e.g. its
// physical monitor is missing). Native sizes are rounded the way the driver does.
// viewMonitor gives a view's drawable size in pixels and the refresh rate of the monitor it is
// on (false if it is not placed, e.g. its physical monitor is missing).
std::vector<SeatMonitorSpec> SeatMonitorSpecs(const DisplayLayout& l, int seat, const std::function<bool(const DisplayView&, int& w, int& h, int& hz)>& viewMonitor);
SeatMonitorSpec RoundSeatMonitor(int width, int height, int hz = 60);

// Renumber each seat's monitors densely (0, 1, ...) in order of first use, keeping which views
// share a monitor. Call after removing views or changing a view's seat.
void CompactSeatMonitors(DisplayLayout& l);
int SeatMonitorCount(const DisplayLayout& l, int seat);

// The session a seat's account is signed in to (first active or connected one), 0 = none.
// "test:N" maps to test frame source N (MSSF_TEST_SESSION_BASE + N, src/tools/testsource).
uint32_t SessionForAccount(const std::string& account);

// Control pipe of the compositor running in the given session.
std::wstring CompositorPipeName(uint32_t session);

} // namespace multiseat
