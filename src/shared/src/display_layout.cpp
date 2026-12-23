#include <multiseat/display_layout.h>
#include <multiseat/strings.h>

#include <windows.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace multiseat {
namespace {

constexpr uint32_t MSSF_TEST_SESSION_BASE_VALUE = 0x10000; // = MSSF_TEST_SESSION_BASE (seatframes.h)
const char* kFit[] = { "letterbox", "stretch", "fill" };

std::string Trim(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

bool SameView(const DisplayView& a, const DisplayView& b)
{
    return a.seat == b.seat && a.monitor == b.monitor && a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h && a.winX == b.winX &&
           a.winY == b.winY && a.winW == b.winW && a.winH == b.winH && a.fit == b.fit && a.kvmGroup == b.kvmGroup &&
           a.seatMonitor == b.seatMonitor && a.native == b.native && a.resW == b.resW && a.resH == b.resH &&
           a.focusOnly == b.focusOnly && a.hz == b.hz && a.keepAspect == b.keepAspect && a.desk == b.desk;
}

} // namespace

bool DisplayLayout::operator==(const DisplayLayout& o) const
{
    if (views.size() != o.views.size() || kvmActive != o.kvmActive) return false;
    for (size_t i = 0; i < views.size(); ++i)
        if (!SameView(views[i], o.views[i])) return false;
    return true;
}

// view=<seat1> | <monitor or "window"> | x y w h | winX winY winW winH | fit | kvm | seat monitor | native or WxH
//      | "focus" (shown only while the seat has the keyboard and mouse) or "always"
//      | refresh rate in Hz, or "monitor" (the physical monitor's)
//      | "keep-aspect" (resizing keeps the fixed resolution's aspect ratio) or "free"
//      | "desk N" (a shared desk's view: shown only during the seat's turn there) or "-"
std::string SerializeDisplayLayout(const DisplayLayout& l)
{
    std::ostringstream o;
    for (const DisplayView& v : l.views) {
        char rect[160];
        snprintf(rect, sizeof(rect), "%.5g %.5g %.5g %.5g | %d %d %d %d", v.x, v.y, v.w, v.h, v.winX, v.winY, v.winW, v.winH);
        o << "view=" << (v.seat + 1) << " | " << (v.monitor.empty() ? "window" : v.monitor) << " | " << rect << " | " << kFit[(int)v.fit]
          << " | " << v.kvmGroup << " | " << v.seatMonitor << " | ";
        if (v.native) o << "native";
        else o << v.resW << "x" << v.resH;
        o << " | " << (v.focusOnly ? "focus" : "always");
        o << " | ";
        if (v.hz > 0) o << v.hz;
        else o << "monitor";
        o << " | " << (v.keepAspect ? "keep-aspect" : "free");
        if (v.desk > 0) o << " | desk " << v.desk;
        o << "\n";
    }
    for (auto& [group, view] : l.kvmActive) o << "kvm=" << group << " " << view << "\n";
    return o.str();
}

void ParseDisplayLine(const std::string& key, const std::string& value, DisplayLayout& l)
{
    if (key == "kvm") {
        int g = 0, v = 0;
        if (sscanf_s(value.c_str(), "%d %d", &g, &v) == 2 && g > 0) l.kvmActive[g] = v;
        return;
    }
    if (key != "view") return;
    std::vector<std::string> f;
    std::stringstream ss(value);
    std::string part;
    while (std::getline(ss, part, '|')) f.push_back(Trim(part));
    if (f.size() < 2) return;
    DisplayView v;
    v.seat = atoi(f[0].c_str()) - 1;
    if (v.seat < 0) return;
    v.monitor = f[1] == "window" ? std::string() : ToUpper(f[1]);
    if (f.size() > 2) sscanf_s(f[2].c_str(), "%f %f %f %f", &v.x, &v.y, &v.w, &v.h);
    if (f.size() > 3) sscanf_s(f[3].c_str(), "%d %d %d %d", &v.winX, &v.winY, &v.winW, &v.winH);
    if (f.size() > 4)
        for (int i = 0; i < 3; ++i)
            if (f[4] == kFit[i]) v.fit = (ViewFit)i;
    if (f.size() > 5) v.kvmGroup = std::max(0, atoi(f[5].c_str()));
    if (f.size() > 6) v.seatMonitor = std::clamp(atoi(f[6].c_str()), 0, kMaxSeatMonitors - 1);
    if (f.size() > 7 && f[7] != "native") {
        int w = 0, h = 0;
        if (sscanf_s(f[7].c_str(), "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200) { v.native = false; v.resW = w; v.resH = h; }
    }
    if (f.size() > 8) v.focusOnly = f[8] == "focus";
    if (f.size() > 9 && f[9] != "monitor") v.hz = std::clamp(atoi(f[9].c_str()), 0, kMaxSeatHz);
    if (v.hz && v.hz < kMinSeatHz) v.hz = kMinSeatHz;
    if (f.size() > 10) v.keepAspect = f[10] == "keep-aspect";
    if (f.size() > 11 && f[11].rfind("desk ", 0) == 0) v.desk = std::max(0, atoi(f[11].c_str() + 5));
    v.w = std::clamp(v.w, 0.01f, 1.0f);
    v.h = std::clamp(v.h, 0.01f, 1.0f);
    v.winW = std::max(v.winW, 64);
    v.winH = std::max(v.winH, 36);
    l.views.push_back(v);
}

DisplayLayout ParseDisplayLayout(const std::string& text)
{
    DisplayLayout l;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        ParseDisplayLine(Trim(line.substr(0, eq)), Trim(line.substr(eq + 1)), l);
    }
    return l;
}

SeatMonitorSpec RoundSeatMonitor(int width, int height, int hz)
{
    SeatMonitorSpec s;
    s.width = std::clamp(width, 640, 7680) & ~7;
    s.height = std::clamp(height, 360, 4320) & ~1;
    s.hz = std::clamp(hz, kMinSeatHz, kMaxSeatHz);
    return s;
}

std::vector<SeatMonitorSpec> SeatMonitorSpecs(const DisplayLayout& l, int seat, const std::function<bool(const DisplayView&, int& w, int& h, int& hz)>& viewMonitor)
{
    std::vector<SeatMonitorSpec> specs;
    std::vector<bool> sized;
    for (const DisplayView& v : l.views) {
        if (v.seat != seat) continue;
        const int k = std::clamp(v.seatMonitor, 0, kMaxSeatMonitors - 1);
        if ((int)specs.size() <= k) { specs.resize(k + 1); sized.resize(k + 1, false); }
        if (sized[k]) continue; // the first view showing a monitor decides its size
        int w = 0, h = 0, monitorHz = 60;
        const bool placed = viewMonitor(v, w, h, monitorHz) && w > 0 && h > 0;
        const int hz = v.hz > 0 ? v.hz : monitorHz;
        if (!v.native) { specs[k] = RoundSeatMonitor(v.resW, v.resH, hz); sized[k] = true; }
        else if (placed) { specs[k] = RoundSeatMonitor(w, h, hz); sized[k] = true; }
    }
    return specs;
}

void CompactSeatMonitors(DisplayLayout& l)
{
    for (int seat = 0; seat < 64; ++seat) {
        std::map<int, int> remap; // old -> new, in order of first use
        int next = 0;
        for (DisplayView& v : l.views)
            if (v.seat == seat && !remap.count(v.seatMonitor)) remap[v.seatMonitor] = next++;
        for (DisplayView& v : l.views)
            if (v.seat == seat) v.seatMonitor = std::min(remap[v.seatMonitor], kMaxSeatMonitors - 1);
    }
}

int SeatMonitorCount(const DisplayLayout& l, int seat)
{
    int n = 0;
    for (const DisplayView& v : l.views)
        if (v.seat == seat) n = std::max(n, v.seatMonitor + 1);
    return n;
}

int ActiveKvmView(const DisplayLayout& l, int group)
{
    if (group <= 0) return -1;
    auto it = l.kvmActive.find(group);
    if (it != l.kvmActive.end() && it->second >= 0 && it->second < (int)l.views.size() && l.views[it->second].kvmGroup == group)
        return it->second;
    for (size_t i = 0; i < l.views.size(); ++i)
        if (l.views[i].kvmGroup == group) return (int)i;
    return -1;
}

uint32_t SessionForAccount(const std::string& account)
{
    if (account.empty()) return 0;
    // "test:N": a synthetic frame source (src/tools/testsource) in this session.
    if (account.rfind("test:", 0) == 0) {
        const unsigned long n = strtoul(account.c_str() + 5, nullptr, 10);
        return n ? MSSF_TEST_SESSION_BASE_VALUE + (uint32_t)n : 0;
    }
    WTS_SESSION_INFOW* list = nullptr;
    DWORD count = 0;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &list, &count)) return 0;
    uint32_t found = 0, disconnected = 0;
    for (DWORD i = 0; i < count && !found; ++i) {
        if (list[i].SessionId == 0) continue;
        LPWSTR user = nullptr;
        DWORD bytes = 0;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, list[i].SessionId, WTSUserName, &user, &bytes) && user) {
            if (_wcsicmp(user, Wide(account).c_str()) == 0) {
                if (list[i].State == WTSActive || list[i].State == WTSConnected) found = list[i].SessionId;
                else if (!disconnected) disconnected = list[i].SessionId;
            }
            WTSFreeMemory(user);
        }
    }
    WTSFreeMemory(list);
    return found ? found : disconnected;
}

std::wstring CompositorPipeName(uint32_t session)
{
    return L"\\\\.\\pipe\\MultiseatCompositor-" + std::to_wstring(session);
}

} // namespace multiseat
