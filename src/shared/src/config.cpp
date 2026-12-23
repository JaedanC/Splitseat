#include <multiseat/config.h>
#include <multiseat/strings.h>

#include <windows.h>
#include <shlobj.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace multiseat {
namespace {

const char* kModeTokens[] = { "exclusive", "broadcast", "kvm", "split-keys", "split-screen", "mix", "fan-out", "passthrough" };
constexpr int kModeCount = (int)(sizeof(kModeTokens) / sizeof(kModeTokens[0]));

std::string Trim(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

} // namespace

std::string SeatLabel(int index)
{
    return index <= 0 ? std::string("Desktop") : "Seat " + std::to_string(index);
}

void Config::Reset()
{
    seatCount = 2;
    for (int i = 0; i < kMaxSeats; ++i) {
        seats[i] = SeatConfig{};
        seats[i].name = SeatLabel(i);
        seats[i].account = i == 0 ? std::string() : "seat" + std::to_string(i);
    }
    hotkeyViews = kDefaultHotkeyViews;
    hotkeyNext = kDefaultHotkeyNext;
    hotkeyDesk = kDefaultHotkeyDesk;
    steamPerSeat = true;
    audioLatencyMs = 250;
    signInTogether = true;
    keepSignedIn = false;
    ownNetwork = false;
    ownNetworkAdapter.clear();
    ownNetworkNotify = true;
    wifiBridge = false;
    ownNetworkNat = false;
    assigned.clear();
    policy.clear();
    records.clear();
    desks.clear();
    deskDevices.clear();
    display = DisplayLayout{};
}

static const char* NetModeToken(NetMode m)
{
    switch (m) {
    case NetMode::Dhcp: return "dhcp";
    case NetMode::Static: return "static";
    case NetMode::Own: return "own";
    default: return "shared";
    }
}

std::string SerializeConfig(const Config& c)
{
    std::ostringstream o;
    o << "# Splitseat configuration\n";
    o << "version=" << kConfigVersion << "\n";
    o << "seats=" << c.seatCount << "\n";
    o << "hotkey_views=" << c.hotkeyViews << "\n";
    o << "hotkey_next=" << c.hotkeyNext << "\n";
    o << "hotkey_desk=" << c.hotkeyDesk << "\n";
    o << "steam_per_seat=" << (c.steamPerSeat ? 1 : 0) << "\n";
    o << "audio_latency_ms=" << c.audioLatencyMs << "\n";
    o << "sign_in_together=" << (c.signInTogether ? 1 : 0) << "\n";
    o << "keep_signed_in=" << (c.keepSignedIn ? 1 : 0) << "\n";
    o << "own_network=" << (c.ownNetwork ? 1 : 0) << "\n";
    if (!c.ownNetworkAdapter.empty()) o << "own_network_adapter=" << c.ownNetworkAdapter << "\n";
    o << "own_network_watch=" << (c.ownNetworkNotify ? "notify" : "poll") << "\n";
    o << "wifi_bridge=" << (c.wifiBridge ? 1 : 0) << "\n";
    o << "own_network_type=" << (c.ownNetworkNat ? "nat" : "bridge") << "\n";

    for (int s = 0; s < kMaxSeats; ++s) {
        const SeatConfig& seat = c.seats[s];
        o << "\n[seat " << (s + 1) << "]\n";
        o << "name=" << seat.name << "\n";
        o << "account=" << seat.account << "\n";
        o << "enabled=" << (seat.enabled ? 1 : 0) << "\n";
        o << "network=" << NetModeToken(seat.netMode) << "\n";
        if (!seat.staticIp.empty()) o << "static_ip=" << seat.staticIp << "\n";
        if (!seat.audioOutput.empty()) o << "audio_output=" << seat.audioOutput << "\n";
        if (seat.mixVolume != 100) o << "mix_volume=" << seat.mixVolume << "\n";
        if (seat.mixPan) o << "mix_pan=" << seat.mixPan << "\n";
        if (!seat.dhcpAdapter.empty()) o << "dhcp_adapter=" << seat.dhcpAdapter << "\n";
        if (!seat.staticAdapter.empty()) o << "static_adapter=" << seat.staticAdapter << "\n";
        if (seat.dualStack) o << "dual_stack=1\n";
        char aff[32];
        snprintf(aff, sizeof(aff), "0x%llX", (unsigned long long)seat.affinity);
        o << "affinity=" << aff << "\n";
    }

    for (size_t d = 0; d < c.desks.size() && d < (size_t)kMaxDesks; ++d) {
        o << "\n[desk " << (d + 1) << "]\n";
        o << "name=" << c.desks[d].name << "\n";
        o << "seats=" << c.desks[d].seats << "\n";
        if (!c.desks[d].monitor.empty()) o << "monitor=" << c.desks[d].monitor << "\n";
    }

    // Every device with an assignment, a desk or a non-default policy, sorted for stable diffs.
    std::map<std::string, int> ids;
    for (auto& [id, seat] : c.assigned) ids[id] = seat + 1;
    for (auto& [id, desk] : c.deskDevices) ids.try_emplace(id, 0);
    for (auto& [id, pol] : c.policy)
        if (!pol.IsDefault()) ids.try_emplace(id, 0);
    for (auto& [id, seat1] : ids) {
        o << "\n[device " << id << "]\n";
        o << "seat=" << seat1 << "\n";
        if (auto d = c.deskDevices.find(id); d != c.deskDevices.end() && !seat1) o << "desk=" << (d->second + 1) << "\n";
        if (auto r = c.records.find(id); r != c.records.end()) {
            o << "name=" << r->second.name << "\n";
            if (!r->second.kind.empty()) o << "kind=" << r->second.kind << "\n";
            if (!r->second.location.empty()) o << "location=" << r->second.location << "\n";
            if (!r->second.hardwareKey.empty()) o << "hardware=" << r->second.hardwareKey << "\n";
            o << "serial=" << (r->second.hasSerial ? 1 : 0) << "\n";
        }
        if (auto p = c.policy.find(id); p != c.policy.end() && !p->second.IsDefault()) {
            o << "mode=" << kModeTokens[(int)p->second.mode] << "\n";
            o << "identity=" << (p->second.identity == IdentityPolicy::FollowPort ? "port" : "device") << "\n";
            if (p->second.sharedSeats) o << "shared_seats=" << p->second.sharedSeats << "\n";
        }
    }
    if (!c.display.views.empty()) o << "\n[display]\n" << SerializeDisplayLayout(c.display);
    return o.str();
}

bool ParseConfig(const std::string& text, Config& c, std::string& err)
{
    if (text.find("version=") == std::string::npos) { err = "Not a Splitseat config (no version line)."; return false; }
    c.Reset();

    enum { None, SeatSec, DeviceSec, DisplaySec, DeskSec } section = None;
    int seatIdx = -1, deskIdx = -1;
    std::string dev;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            const std::string head = line.substr(1, line.size() - 2);
            if (head.rfind("seat ", 0) == 0) {
                section = SeatSec;
                seatIdx = atoi(head.c_str() + 5) - 1;
                if (seatIdx < 0 || seatIdx >= kMaxSeats) section = None;
            } else if (head.rfind("device ", 0) == 0) {
                section = DeviceSec;
                dev = ToUpper(Trim(head.substr(7)));
            } else if (head == "display") {
                section = DisplaySec;
            } else if (head.rfind("desk ", 0) == 0) {
                section = DeskSec;
                deskIdx = atoi(head.c_str() + 5) - 1;
                if (deskIdx < 0 || deskIdx >= kMaxDesks) section = None;
                else if ((int)c.desks.size() <= deskIdx) c.desks.resize(deskIdx + 1);
            } else {
                section = None; // unknown section: skip (newer file)
            }
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = Trim(line.substr(0, eq)), val = Trim(line.substr(eq + 1));

        if (section == None) {
            if (key == "version" && atoi(val.c_str()) > kConfigVersion) { err = "Config was written by a newer version."; return false; }
            if (key == "seats") c.seatCount = std::clamp(atoi(val.c_str()), 1, kMaxSeats);
            Hotkey h;
            if (key == "hotkey_views" && ParseHotkey(val, h)) c.hotkeyViews = FormatHotkey(h);
            if (key == "hotkey_next" && ParseHotkey(val, h)) c.hotkeyNext = FormatHotkey(h);
            if (key == "hotkey_desk" && ParseHotkey(val, h)) c.hotkeyDesk = FormatHotkey(h);
            if (key == "steam_per_seat") c.steamPerSeat = val != "0";
            if (key == "audio_latency_ms") c.audioLatencyMs = std::clamp(atoi(val.c_str()), 60, 1000);
            if (key == "sign_in_together") c.signInTogether = val != "0";
            if (key == "keep_signed_in") c.keepSignedIn = val != "0";
            if (key == "own_network") c.ownNetwork = val != "0";
            if (key == "own_network_adapter") c.ownNetworkAdapter = val;
            if (key == "own_network_watch") c.ownNetworkNotify = val != "poll";
            if (key == "wifi_bridge") c.wifiBridge = val != "0";
            if (key == "own_network_type") c.ownNetworkNat = val == "nat";
        } else if (section == SeatSec) {
            SeatConfig& s = c.seats[seatIdx];
            if (key == "name") s.name = val;
            else if (key == "account") s.account = val;
            else if (key == "enabled") s.enabled = val != "0";
            else if (key == "network") s.netMode = val == "dhcp" ? NetMode::Dhcp : val == "static" ? NetMode::Static : val == "own" ? NetMode::Own : NetMode::Shared;
            else if (key == "static_ip") s.staticIp = val;
            else if (key == "audio_output") s.audioOutput = ToUpper(val);
            else if (key == "mix_volume") s.mixVolume = std::clamp(atoi(val.c_str()), 0, 100);
            else if (key == "mix_pan") s.mixPan = std::clamp(atoi(val.c_str()), -100, 100);
            else if (key == "dhcp_adapter") s.dhcpAdapter = val;
            else if (key == "static_adapter") s.staticAdapter = val;
            else if (key == "dual_stack") s.dualStack = val != "0";
            else if (key == "affinity") s.affinity = strtoull(val.c_str(), nullptr, 0);
        } else if (section == DeskSec) {
            DeskConfig& d = c.desks[deskIdx];
            if (key == "name") d.name = val;
            else if (key == "seats") d.seats = strtoull(val.c_str(), nullptr, 10) & ((1ull << kMaxSeats) - 1);
            else if (key == "monitor") d.monitor = ToUpper(val);
        } else if (section == DisplaySec) {
            ParseDisplayLine(key, val, c.display);
        } else if (section == DeviceSec && !dev.empty()) {
            DeviceRecord& r = c.records[dev];
            if (key == "seat") {
                const int s1 = atoi(val.c_str());
                if (s1 >= 1 && s1 <= kMaxSeats) c.assigned[dev] = s1 - 1;
            }
            else if (key == "desk") {
                const int d1 = atoi(val.c_str());
                if (d1 >= 1 && d1 <= kMaxDesks) c.deskDevices[dev] = d1 - 1;
            }
            else if (key == "name") r.name = val;
            else if (key == "kind") r.kind = val;
            else if (key == "location") r.location = val;
            else if (key == "hardware") r.hardwareKey = val;
            else if (key == "serial") r.hasSerial = val != "0";
            else if (key == "mode") {
                for (int m = 0; m < kModeCount; ++m)
                    if (val == kModeTokens[m]) c.policy[dev].mode = (SharingMode)m;
            }
            else if (key == "identity") c.policy[dev].identity = val == "port" ? IdentityPolicy::FollowPort : IdentityPolicy::FollowDevice;
            else if (key == "shared_seats") c.policy[dev].sharedSeats = strtoull(val.c_str(), nullptr, 10);
        }
    }
    // A device is in one place: a seat wins over a desk; a desk that is not there frees it.
    for (auto it = c.deskDevices.begin(); it != c.deskDevices.end();)
        it = c.assigned.count(it->first) || it->second >= (int)c.desks.size() ? c.deskDevices.erase(it) : std::next(it);
    // The Desktop is this PC's own desktop: fixed name, no account, always there, and nothing
    // of its own to show on a monitor. Older files called the seats "Seat 1".."Seat 4" with the
    // desktop as "Seat 1": default names follow the new numbering.
    c.seats[0].name = SeatLabel(0);
    c.seats[0].account.clear();
    c.seats[0].enabled = true;
    for (int i = 1; i < kMaxSeats; ++i)
        if (c.seats[i].name == "Seat " + std::to_string(i + 1) || c.seats[i].name.empty()) c.seats[i].name = SeatLabel(i);
    const size_t views = c.display.views.size();
    for (auto it = c.display.views.begin(); it != c.display.views.end();)
        it = it->seat == 0 ? c.display.views.erase(it) : std::next(it);
    if (c.display.views.size() != views) c.display.kvmActive.clear(); // indices moved: each group shows its first view
    // Records only matter for assigned devices.
    for (auto it = c.records.begin(); it != c.records.end();)
        it = c.assigned.count(it->first) ? std::next(it) : c.records.erase(it);
    return true;
}

bool ReadFileUtf8(const std::string& path, std::string& out)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, Wide(path).c_str(), L"rb") != 0 || !f) return false;
    char buf[4096];
    size_t n;
    out.clear();
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

bool WriteFileAtomic(const std::string& path, const std::string& text)
{
    const std::wstring w = Wide(path);
    const size_t slash = w.find_last_of(L"\\/");
    if (slash != std::wstring::npos) SHCreateDirectoryExW(nullptr, w.substr(0, slash).c_str(), nullptr);
    const std::wstring tmp = w + L".tmp";
    FILE* f = nullptr;
    if (_wfopen_s(&f, tmp.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    return ok && MoveFileExW(tmp.c_str(), w.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

std::string ProgramDataDir()
{
    wchar_t pd[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH)) wcscpy_s(pd, LR"(C:\ProgramData)");
    return Utf8(pd) + R"(\Multiseat)";
}

} // namespace multiseat
