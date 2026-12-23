// Device model helpers and the Device Tree window.
//
// The raw PnP tree is accurate but hard to read: one keyboard shows up as a
// "USB Composite Device" with several "USB Input Device" / "HID Keyboard
// Device" children. The default "Physical devices" view collapses that into
// one row per thing you can unplug, named by its USB product string, showing
// what it provides, which seat has it, and which port it is on.
#include "app.h"
#include "audio_probe.h"
#include "ui_common.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <unordered_set>

using namespace ui;

namespace {

constexpr uint32_t Bit(DeviceKind k) { return 1u << (int)k; }
constexpr uint32_t kEndpointKinds = Bit(DeviceKind::Keyboard) | Bit(DeviceKind::Mouse) | Bit(DeviceKind::Gamepad) |
                                    Bit(DeviceKind::Audio) | Bit(DeviceKind::Monitor) | Bit(DeviceKind::Hid);

bool IsContainer(DeviceKind k) { return k == DeviceKind::Controller || k == DeviceKind::RootHub || k == DeviceKind::Hub; }
bool StartsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// "VID_045E&PID_0B12" of a USB instance ID ("" if none).
std::string UsbVidPid(const std::string& id)
{
    const size_t v = id.find("VID_");
    if (v == std::string::npos || id.size() < v + 17) return {};
    return id.substr(v, 17);
}

} // namespace

// A controller behind a wireless adapter: USB\VID_045E&PID_0B12&IG_00\<pairing slot>&00&<controller id>.
// The pairing slot changes when it pairs again; the rest identifies the controller. "" otherwise.
std::string App::ControllerKey(const std::string& id)
{
    if (!StartsWith(id, "USB\\") || id.find("&IG_") == std::string::npos) return {};
    const size_t slash = id.find('\\', 4);
    if (slash == std::string::npos) return {};
    const size_t amp = id.find('&', slash + 1);
    if (amp == std::string::npos) return {};
    return id.substr(0, slash + 1) + "*" + id.substr(amp); // USB\VID_..&PID_..&IG_00\*&00&<id>
}

namespace {

DeviceKind PrimaryKind(uint32_t f)
{
    for (DeviceKind k : { DeviceKind::Keyboard, DeviceKind::Mouse, DeviceKind::Gamepad, DeviceKind::Audio, DeviceKind::Monitor, DeviceKind::Hid })
        if (f & Bit(k)) return k;
    return DeviceKind::UsbDevice;
}

bool IsGenericName(const std::string& s)
{
    static const char* kGeneric[] = { "USB Composite Device", "USB Input Device", "HID-compliant", "Generic USB Hub",
                                      "USB Root Hub", "USB Mass Storage Device", "Unknown USB Device" };
    for (const char* g : kGeneric)
        if (StartsWith(s, g)) return true;
    // Some devices report a placeholder product string, e.g. "USB DEVICE".
    const std::string u = ToUpper(s);
    return s.empty() || u == "USB DEVICE" || u == "USB DEVICE " || u == "HID DEVICE";
}

} // namespace

// ============================================================== model

void App::RefreshDevices()
{
    tree_ = EnumerateDevices();
    monitors_ = EnumerateMonitors();
    RebuildPhysicalModel();
    RelinkControllers();
    for (auto& [id, seat] : assigned_) RememberDevice(id); // keep records of present devices fresh
}

void App::OnDevicesChanged()
{
    // Bursts of WM_DEVICECHANGE arrive on plug/unplug; Frame() re-enumerates
    // once things settle.
    devicesChanged_ = true;
    devicesChangedAt_ = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
}

int App::PhysicalRoot(int idx) const
{
    // Climb from an interface (HID collection, audio endpoint, USB interface)
    // to the physical device: stop at hubs/controllers so pairing a keyboard
    // never grabs the whole hub, and at Bluetooth device nodes so a BT
    // keyboard is not mistaken for the Bluetooth radio.
    int cur = idx;
    for (;;) {
        const DeviceNode& cn = tree_.nodes[cur];
        if (StartsWith(cn.instanceId, "BTHENUM\\") || StartsWith(cn.instanceId, "BTHLE\\")) break;
        const int p = cn.parent;
        if (p < 0) break;
        const DeviceNode& pn = tree_.nodes[p];
        if (IsContainer(pn.kind)) break;
        const std::string& pid = pn.instanceId;
        // VHF\ = Virtual HID Framework children (our virtual keyboards/mice): the HID
        // collection belongs to the VHF node, which is the "device".
        const bool sameDevice = StartsWith(pid, "USB\\") || StartsWith(pid, "HID\\") || StartsWith(pid, "HDAUDIO\\") ||
                                StartsWith(pid, "BTHENUM\\") || StartsWith(pid, "BTHLEDEVICE\\") || StartsWith(pid, "BTHLE\\") ||
                                StartsWith(pid, "VHF\\");
        if (!sameDevice) break;
        // A USB device enumerated by another USB device is a device of its own, unless it is one of
        // that device's interfaces (&MI_xx, same VID/PID): each controller behind an Xbox Wireless
        // Adapter (USB\VID_045E&PID_0B12&IG_00\... under USB\VID_045E&PID_02FE\...) is assigned on
        // its own instead of the whole adapter taking every controller with it.
        if (StartsWith(cn.instanceId, "USB\\") && StartsWith(pid, "USB\\") && UsbVidPid(cn.instanceId) != UsbVidPid(pid)) break;
        cur = p;
    }
    return cur;
}

void App::RebuildPhysicalModel()
{
    functions_.clear();
    viewChildren_.clear();
    usbControllers_.clear();
    otherPhysical_.clear();
    virtualPhysical_.clear();
    const auto& nodes = tree_.nodes;

    // Physical devices = owners of input/audio/display endpoints, plus anything
    // plugged straight into a hub port (storage, webcams...) so ports read true.
    for (size_t i = 0; i < nodes.size(); ++i)
        if (Bit(nodes[i].kind) & kEndpointKinds) functions_[PhysicalRoot((int)i)] |= Bit(nodes[i].kind);
    for (size_t i = 0; i < nodes.size(); ++i) {
        const int p = nodes[i].parent;
        if (p >= 0 && !IsContainer(nodes[i].kind) && (nodes[p].kind == DeviceKind::Hub || nodes[p].kind == DeviceKind::RootHub))
            functions_.try_emplace((int)i, 0u);
    }
    // Vendor-defined HID collections are noise next to a real function.
    for (auto& [n, f] : functions_)
        if (f & ~Bit(DeviceKind::Hid)) f &= ~Bit(DeviceKind::Hid);

    // Condensed USB tree: controllers -> root hubs -> hubs -> physical devices.
    std::unordered_set<int> placed;
    std::function<void(int, int)> collect = [&](int container, int node) {
        for (int c : nodes[node].children) {
            if (IsContainer(nodes[c].kind)) { viewChildren_[container].push_back(c); collect(c, c); }
            // A device can hold devices of its own (the controllers of a wireless adapter).
            else if (functions_.count(c)) { viewChildren_[container].push_back(c); placed.insert(c); collect(c, c); }
            else collect(container, c);
        }
    };
    for (size_t i = 0; i < nodes.size(); ++i)
        if (nodes[i].kind == DeviceKind::Controller) { usbControllers_.push_back((int)i); collect((int)i, (int)i); }

    auto byPort = [&](int a, int b) {
        if (nodes[a].port != nodes[b].port) return nodes[a].port < nodes[b].port;
        return DisplayName(a) < DisplayName(b);
    };
    for (auto& [c, list] : viewChildren_) std::sort(list.begin(), list.end(), byPort);

    // Software devices (virtual audio cables, synthetic gamepads...) are
    // enumerated under SWD or ROOT; keep them apart from real hardware.
    for (auto& [n, f] : functions_) {
        if (placed.count(n)) continue;
        const std::string& id = nodes[n].instanceId;
        (StartsWith(id, "SWD\\") || StartsWith(id, "ROOT\\") || StartsWith(id, "VHF\\") ? virtualPhysical_ : otherPhysical_).push_back(n);
    }
    auto byKind = [&](int a, int b) {
        const int ka = (int)PrimaryKind(functions_[a]), kb = (int)PrimaryKind(functions_[b]);
        return ka != kb ? ka < kb : DisplayName(a) < DisplayName(b);
    };
    std::sort(otherPhysical_.begin(), otherPhysical_.end(), byKind);
    std::sort(virtualPhysical_.begin(), virtualPhysical_.end(), byKind);
}

std::string App::DisplayName(int idx) const
{
    const DeviceNode& n = tree_.nodes[idx];
    if (n.kind == DeviceKind::RootHub) return "Root hub";
    // Multiseat's own virtual devices: VHF\HID_DEVICE_SYSTEM_VHF\...&KBD01 / &MOU01,
    // VHF\VID_045E&PID_02FF&IG_00\...&XPD01 (XInput pad), ...&GPD01 (GameInput pad).
    if (StartsWith(n.instanceId, "VHF\\")) {
        const size_t amp = n.instanceId.find_last_of('&');
        const std::string tag = amp == std::string::npos ? n.instanceId : n.instanceId.substr(amp + 1);
        if (tag.size() == 5 && StartsWith(tag, "KBD")) return "Splitseat virtual keyboard " + tag.substr(3);
        if (tag.size() == 5 && StartsWith(tag, "MOU")) return "Splitseat virtual mouse " + tag.substr(3);
        if (tag.size() == 5 && StartsWith(tag, "XPD")) return "Virtual XInput pad " + std::to_string(atoi(tag.c_str() + 3));
        if (tag.size() == 5 && StartsWith(tag, "GPD")) return "Virtual GameInput pad " + std::to_string(atoi(tag.c_str() + 3));
        return "Virtual HID device (" + tag + ")";
    }
    std::string base = !n.product.empty() && !IsGenericName(n.product) ? n.product : n.name;
    if (IsGenericName(base)) {
        // Look a couple of levels down for a better product string (composite devices).
        std::vector<std::pair<int, int>> q{ { idx, 0 } };
        for (size_t i = 0; i < q.size(); ++i) {
            const DeviceNode& d = tree_.nodes[q[i].first];
            if (q[i].first != idx && !d.product.empty() && !IsGenericName(d.product)) { base = d.product; break; }
            if (q[i].second < 2)
                for (int c : d.children) q.push_back({ c, q[i].second + 1 });
        }
    }
    // Controllers behind a wireless adapter all have the same name: add the end of the controller's
    // own id, which stays the same when it pairs again.
    // (USB\...&IG_00\*&00&000075F7F488ED7E: the varying digits come first, the end is shared.)
    if (const std::string key = ControllerKey(n.instanceId); !key.empty()) {
        if (IsGenericName(base)) base = n.vidPid == "045E:02EA" ? "Xbox One controller" : n.vidPid == "045E:0B12" ? "Xbox Series controller" : "Controller";
        std::string id = key.substr(key.find_last_of('&') + 1);
        id.erase(0, std::min(id.find_first_not_of('0'), id.size()));
        return base + " (" + id.substr(0, 4) + ")";
    }
    // Bluetooth LE controllers: "Bluetooth LE Device 3cfa06618912" -> by kind and address.
    if (StartsWith(n.instanceId, "BTHLE\\DEV_") && StartsWith(base, "Bluetooth LE Device") && functions_.count(idx) &&
        (functions_.at(idx) & Bit(DeviceKind::Gamepad)))
        return "Bluetooth controller (" + ToUpper(n.instanceId.substr(n.instanceId.size() - 4)) + ")";
    if (IsGenericName(base) && !n.vidPid.empty()) base += " (" + n.vidPid + ")";
    return base.empty() ? n.instanceId : base;
}

std::string App::DeviceLabel(const std::string& instanceId) const
{
    const int i = tree_.Find(instanceId);
    if (i >= 0) return DisplayName(i);
    auto r = records_.find(instanceId);
    return r != records_.end() && !r->second.name.empty() ? r->second.name : instanceId;
}

std::string App::FunctionsText(int idx) const
{
    auto it = functions_.find(idx);
    if (it == functions_.end()) return {};
    static const std::pair<DeviceKind, const char*> kNames[] = {
        { DeviceKind::Keyboard, "Keyboard" }, { DeviceKind::Mouse, "Mouse" }, { DeviceKind::Gamepad, "Gamepad" },
        { DeviceKind::Audio, "Audio" }, { DeviceKind::Monitor, "Monitor" }, { DeviceKind::Hid, "HID" } };
    std::string s;
    for (auto& [k, name] : kNames)
        if (it->second & Bit(k)) { if (!s.empty()) s += ", "; s += name; }
    return s.empty() ? "Other USB" : s;
}

std::string App::PortText(int idx) const
{
    const DeviceNode& n = tree_.nodes[idx];
    if (n.kind == DeviceKind::Monitor)
        if (const MonitorInfo* m = MonitorFor(n.instanceId)) return "Display " + std::to_string(m->number);
    return n.port ? "Port " + std::to_string(n.port) : std::string();
}

int App::EffectiveSeat(int idx, bool* inherited) const
{
    // Hub inheritance: the nearest assigned ancestor decides. In the service
    // this is a location-path prefix match; the PnP tree gives the same answer.
    if (inherited) *inherited = false;
    for (int i = idx; i >= 0; i = tree_.nodes[i].parent) {
        auto it = assigned_.find(tree_.nodes[i].instanceId);
        if (it != assigned_.end()) {
            if (inherited) *inherited = (i != idx);
            return it->second;
        }
    }
    return -1;
}

Feed App::FeedFor(const std::string& assignedId) const
{
    Feed f;
    auto it = assigned_.find(assignedId);
    if (it == assigned_.end()) return f;
    f.owner = it->second;
    f.fromId = assignedId;
    f.seats = 1ull << f.owner;
    if (auto p = policy_.find(assignedId); p != policy_.end()) {
        f.mode = p->second.mode;
        // Only a mode that is built shares (the others work as Exclusive); Mix never feeds the
        // Desktop, which plays on Windows' default output itself.
        const int idx = tree_.Find(assignedId);
        const ModeInfo& mi = kModes[(int)f.mode];
        if (mi.shares && idx >= 0 && (mi.works & DeviceKinds(idx))) {
            uint64_t inUse = (1ull << seatCount_) - 1;
            if (f.mode == multiseat::SharingMode::Mix) inUse &= ~1ull;
            f.seats |= p->second.sharedSeats & inUse;
        }
    }
    return f;
}

Feed App::EffectiveFeed(int idx) const
{
    // Ownership and sharing both come from the nearest assigned node, so a
    // hub set to Broadcast broadcasts everything plugged into it.
    for (int i = idx; i >= 0; i = tree_.nodes[i].parent) {
        if (assigned_.count(tree_.nodes[i].instanceId)) {
            Feed f = FeedFor(tree_.nodes[i].instanceId);
            f.inherited = i != idx;
            return f;
        }
    }
    return {};
}

uint32_t App::DeviceKinds(int idx) const
{
    const DeviceNode& n = tree_.nodes[idx];
    if (auto it = functions_.find(idx); it != functions_.end())
        return it->second ? it->second : KindBit(DeviceKind::UsbDevice);
    if (IsContainer(n.kind)) return kInputKinds | KindBit(DeviceKind::Audio); // a hub can hold anything
    return KindBit(n.kind);
}

void App::DrawFeedBadges(int idx)
{
    const Feed f = EffectiveFeed(idx);
    if (f.owner < 0) { ImGui::TextDisabled("-"); return; }
    const Seat& o = seats_[f.owner];
    SeatBadge(f.inherited ? (o.name + " (via hub)").c_str() : o.name.c_str(), o.color, !f.inherited);
    // One chip per extra seat this device also feeds.
    std::string also;
    for (int s = 0; s < seatCount_; ++s) {
        if (s == f.owner || !f.Feeds(s)) continue;
        ImGui::SameLine(0, 3);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight();
        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(p.x, p.y + 3), ImVec2(p.x + h * 0.6f, p.y + h - 1), ImGui::GetColorU32(seats_[s].color), 2.0f);
        ImGui::Dummy(ImVec2(h * 0.6f, h));
        also += (also.empty() ? "" : ", ") + seats_[s].name;
    }
    if (!also.empty() && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s: owned by %s, also feeds %s", kModes[(int)f.mode].name, o.name.c_str(), also.c_str());
}

void App::RememberDevice(const std::string& instanceId)
{
    const int idx = tree_.Find(instanceId);
    if (idx < 0) return; // offline: keep whatever we already know
    const DeviceNode& n = tree_.nodes[idx];
    DeviceRecord& r = records_[instanceId];
    // Trimmed as the config file reads them back (some devices pad their names with spaces), or a
    // config would show unsaved changes right after loading.
    auto trim = [](std::string t) {
        const size_t b = t.find_first_not_of(" \t"), e = t.find_last_not_of(" \t");
        return b == std::string::npos ? std::string() : t.substr(b, e - b + 1);
    };
    r.name = trim(DisplayName(idx));
    r.kind = trim(functions_.count(idx) ? FunctionsText(idx) : DeviceKindName(n.kind));
    r.location = n.locationPath;
    r.hardwareKey = n.hardwareKey;
    r.hasSerial = n.hasSerial;
}

void App::Assign(const std::string& instanceId, int seat)
{
    deskOf_.erase(instanceId); // in one place at a time: a seat, a shared desk, or neither
    if (seat < 0) {
        assigned_.erase(instanceId);
        records_.erase(instanceId);
        return;
    }
    assigned_[instanceId] = seat;
    RememberDevice(instanceId);
}

int App::FindRelinkCandidate(const std::string& instanceId) const
{
    auto rit = records_.find(instanceId);
    if (rit == records_.end()) return -1;
    const DeviceRecord& r = rit->second;
    auto pit = policy_.find(instanceId);
    const bool followPort = pit != policy_.end() && pit->second.identity == multiseat::IdentityPolicy::FollowPort;

    int sameModel = -1, sameModelCount = 0;
    for (auto& [idx, f] : functions_) {
        const DeviceNode& n = tree_.nodes[idx];
        if (assigned_.count(n.instanceId)) continue;
        const bool samePort = !r.location.empty() && n.locationPath == r.location;
        const bool sameHw = !r.hardwareKey.empty() && n.hardwareKey == r.hardwareKey;
        if (samePort && (sameHw || followPort)) return idx; // same port: same model, or "follow the port" policy
        if (sameHw) { sameModel = idx; ++sameModelCount; }
    }
    return sameModelCount == 1 ? sameModel : -1; // same model on another port, if unambiguous
}

void App::Relink(const std::string& oldId, const std::string& newId)
{
    auto it = assigned_.find(oldId);
    if (it == assigned_.end()) return;
    const int seat = it->second;
    if (auto p = policy_.find(oldId); p != policy_.end()) { policy_[newId] = p->second; policy_.erase(p); }
    assigned_.erase(it);
    records_.erase(oldId);
    Assign(newId, seat);
    if (selected_ == oldId) selected_ = newId;
}

DeviceKind App::GlyphKind(const std::string& instanceId) const
{
    const int idx = tree_.Find(instanceId);
    if (idx >= 0) {
        const DeviceNode& n = tree_.nodes[idx];
        if (IsContainer(n.kind)) return DeviceKind::Hub;
        if (auto it = functions_.find(idx); it != functions_.end()) return PrimaryKind(it->second);
        if (audio::IsRenderEndpoint(n.instanceId)) return DeviceKind::Audio;
        return DeviceKind::UsbDevice;
    }
    auto r = records_.find(instanceId); // not connected: what it was
    const std::string kind = r != records_.end() ? r->second.kind : std::string();
    if (kind.find("Keyboard") != std::string::npos) return DeviceKind::Keyboard;
    if (kind.find("Mouse") != std::string::npos) return DeviceKind::Mouse;
    if (kind.find("Gamepad") != std::string::npos) return DeviceKind::Gamepad;
    if (kind.find("Audio") != std::string::npos) return DeviceKind::Audio;
    return DeviceKind::UsbDevice;
}

int App::ControllerPlayer(const std::string& instanceId) const
{
    if (!service_.Connected() || !service_.hasDriverReport) return 0;
    for (const auto& g : service_.driverReport.gamepads)
        if (g.instanceId == instanceId) return g.player;
    return 0;
}

// Assigned controllers that paired again into another slot of their adapter keep their seat.
void App::RelinkControllers()
{
    std::vector<std::pair<std::string, std::string>> moves;
    for (auto& [id, seat] : assigned_) {
        const std::string key = ControllerKey(id);
        if (key.empty() || tree_.Find(id) >= 0) continue;
        for (const DeviceNode& n : tree_.nodes)
            if (ControllerKey(n.instanceId) == key && !assigned_.count(n.instanceId)) { moves.emplace_back(id, n.instanceId); break; }
    }
    for (auto& [from, to] : moves) Relink(from, to);
}

void App::DeviceDropTarget(int seat)
{
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kDevicePayload))
            DropDevice(std::string((const char*)p->Data), seat);
        ImGui::EndDragDropTarget();
    }
}

// ============================================================== views

void App::DeviceItemInteractions(int idx)
{
    const DeviceNode& n = tree_.nodes[idx];
    if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) selected_ = n.instanceId;

    // What assigning this item would hand to a seat.
    std::vector<int> below;
    if (IsContainer(n.kind)) {
        std::function<void(int)> walk = [&](int c) {
            auto it = viewChildren_.find(c);
            if (it == viewChildren_.end()) return;
            for (int k : it->second) { if (IsContainer(tree_.nodes[k].kind)) walk(k); else below.push_back(k); }
        };
        walk(idx);
    }

    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kDevicePayload, n.instanceId.c_str(), n.instanceId.size() + 1);
        ImGui::Text("Assign: %s", DisplayName(idx).c_str());
        if (!below.empty()) ImGui::TextColored(kDim, "+ %zu device(s) plugged into it", below.size());
        ImGui::EndDragDropSource();
    }
    if (ImGui::BeginPopupContextItem()) {
        ImGui::TextDisabled("%s", DisplayName(idx).c_str());
        ImGui::Separator();
        for (int s = 0; s < seatCount_; ++s)
            if (ImGui::MenuItem(("Assign to " + seats_[s].name).c_str())) Assign(n.instanceId, s);
        if (ImGui::MenuItem("Unassign", nullptr, false, assigned_.count(n.instanceId) > 0)) Assign(n.instanceId, -1);
        ImGui::Separator();
        // Identify: hear which speaker / see which monitor this is.
        bool anyIdentify = false;
        for (int e : RenderEndpoints(idx)) {
            if (!anyIdentify) { ImGui::Separator(); anyIdentify = true; }
            if (ImGui::MenuItem(("Play test sound: " + tree_.nodes[e].name).c_str())) audio::PlayChime(tree_.nodes[e].instanceId);
        }
        if (n.kind == DeviceKind::Monitor && MonitorFor(n.instanceId)) {
            if (!anyIdentify) ImGui::Separator();
            if (ImGui::MenuItem("Show number on this monitor")) IdentifyMonitors(n.instanceId);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Copy instance ID")) ImGui::SetClipboardText(n.instanceId.c_str());
        ImGui::EndPopup();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && ImGui::BeginTooltip()) {
        ImGui::Text("%s", DisplayName(idx).c_str());
        if (page_ == kPageAdvanced) { // the Room page keeps it short
            ImGui::TextColored(kDim, "%s", n.instanceId.c_str());
            if (!n.locationPath.empty()) ImGui::TextColored(kDim, "Location: %s", n.locationPath.c_str());
        } else {
            ImGui::TextColored(kDim, "Drag it onto a seat; click it to see it work; right-click for more.");
        }
        if (!below.empty()) {
            ImGui::Separator();
            ImGui::Text("Assigning this gives the seat everything plugged into it:");
            for (size_t i = 0; i < below.size() && i < 12; ++i)
                ImGui::BulletText("%s  (%s)", DisplayName(below[i]).c_str(), FunctionsText(below[i]).c_str());
            if (below.size() > 12) ImGui::TextColored(kDim, "...and %zu more", below.size() - 12);
        } else if (StartsWith(n.instanceId, "USB\\VID_")) {
            ImGui::TextColored(n.hasSerial ? kGood : kWarn, n.hasSerial ? "Has a serial number: remembered on any port."
                                                                       : "No serial number: identified by the port it is plugged into.");
        }
        ImGui::EndTooltip();
    }
}

void App::DrawPhysicalNode(int idx, int depth)
{
    const DeviceNode& n = tree_.nodes[idx];
    const bool container = IsContainer(n.kind);

    // Filter: show a row if it, or anything below it, matches.
    if (deviceFilter_[0]) {
        std::function<bool(int)> matches = [&](int i) {
            const DeviceNode& d = tree_.nodes[i];
            if (ContainsI(DisplayName(i), deviceFilter_) || ContainsI(d.instanceId, deviceFilter_) || ContainsI(FunctionsText(i), deviceFilter_))
                return true;
            auto it = viewChildren_.find(i);
            if (it != viewChildren_.end())
                for (int c : it->second) if (matches(c)) return true;
            return false;
        };
        if (!matches(idx)) return;
    }

    auto kids = viewChildren_.find(idx);
    const bool hasKids = kids != viewChildren_.end() && !kids->second.empty();

    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick;
    if (!hasKids) flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    if (selected_ == n.instanceId) flags |= ImGuiTreeNodeFlags_Selected;
    if (container || hasKids) ImGui::SetNextItemOpen(true, deviceFilter_[0] ? ImGuiCond_Always : ImGuiCond_Once);

    char label[512];
    snprintf(label, sizeof(label), "      %s###%s", DisplayName(idx).c_str(), n.instanceId.c_str()); // room for the glyph
    const DeviceKind glyph = container ? DeviceKind::Hub : PrimaryKind(functions_[idx]);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    if (container && !hasKids) ImGui::PushStyleColor(ImGuiCol_Text, kDim);
    const bool open = ImGui::TreeNodeEx(label, flags);
    {
        const float h = ImGui::GetTextLineHeight();
        const Feed feed = EffectiveFeed(idx);
        const ImVec4 gc = feed.owner >= 0 ? seats_[feed.owner].color : kDim;
        DeviceGlyph(ImGui::GetWindowDrawList(), glyph,
                    ImVec2(at.x + ImGui::GetTreeNodeToLabelSpacing() + h * 0.55f, at.y + ImGui::GetStyle().FramePadding.y + h * 0.5f),
                    h * 0.85f, ImGui::GetColorU32(gc));
    }
    if (container && !hasKids) ImGui::PopStyleColor();
    DeviceItemInteractions(idx);

    // Provides, with a green dot while it is in use
    ImGui::TableNextColumn();
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight();
        if (DeviceActive(idx)) ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(p.x + h * 0.35f, p.y + h * 0.5f), h * 0.28f, IM_COL32(61, 220, 132, 255));
        ImGui::Dummy(ImVec2(h * 0.8f, h));
        if (ImGui::IsItemHovered() && DeviceActive(idx)) ImGui::SetTooltip("In use now");
        ImGui::SameLine(0, 2);
    }
    if (container) {
        size_t count = 0;
        if (hasKids) for (int c : kids->second) if (!IsContainer(tree_.nodes[c].kind)) ++count;
        if (n.kind == DeviceKind::Controller) ImGui::TextDisabled("USB controller");
        else if (count) ImGui::TextDisabled("%zu device(s)", count);
        else ImGui::TextDisabled("empty");
    } else {
        ImGui::TextUnformatted(FunctionsText(idx).c_str());
        if (const int number = VirtualPadNumber(idx); number > 0) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.75f, 0.85f, 1.0f, 1), "V%d", number);
            ImGui::SetItemTooltip("Virtual pad %d (Virtual Input window): the number on its Xbox button.", number);
        }
        if (const int player = ControllerPlayer(n.instanceId); player > 0) {
            ImGui::SameLine();
            ImGui::TextColored(kGood, "P%d", player);
            ImGui::SetItemTooltip("Player %d: the number XInput games see for this controller in its seat.\n"
                                  "Splitseat clears it when the controller starts belonging to a seat, so each seat's\n"
                                  "games number their own controllers from player 1.", player);
        }
    }

    // Seat
    ImGui::TableNextColumn();
    DrawFeedBadges(idx);

    // Port
    ImGui::TableNextColumn();
    const std::string port = PortText(idx);
    if (!container && StartsWith(n.instanceId, "USB\\VID_")) {
        // How it is recognised: by its serial number (a tag) or by its port (a plug).
        const bool serial = UsesSerial(idx);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight();
        IdentityIcon(ImGui::GetWindowDrawList(), serial, ImVec2(p.x + h * 0.5f, p.y + h * 0.5f), h * 0.85f,
                     ImGui::GetColorU32(serial || n.hasSerial ? kDim : kWarn));
        ImGui::Dummy(ImVec2(h, h));
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", serial ? "Recognised by its serial number: it keeps its seat on any USB port."
                                   : n.hasSerial ? "Recognised by its USB port (set in its panel): whatever is plugged in there gets its seat."
                                                 : "No serial number: recognised by its port. Moving it to another port makes it look like a new device.");
        ImGui::SameLine(0, 4);
    }
    if (!port.empty()) ImGui::TextUnformatted(port.c_str());

    if (open && hasKids) {
        for (int c : kids->second) DrawPhysicalNode(c, depth + 1);
        ImGui::TreePop();
    }
}

void App::DrawPhysicalView()
{
    const ImGuiTableFlags tf = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY;
    if (!ImGui::BeginTable("phys", 4, tf)) return;
    ImGui::TableSetupColumn("Device", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableSetupColumn("Provides", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("Seat", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 5.5f);
    ImGui::TableSetupColumn("Port", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 4.6f);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();

    // Collapsible section rows spanning the table.
    auto section = [](const char* title, size_t count, bool defaultOpen) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        char label[128];
        snprintf(label, sizeof(label), "%s (%zu)###%s", title, count, title);
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        const bool open = ImGui::TreeNodeEx(label, ImGuiTreeNodeFlags_SpanAllColumns | (defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0));
        ImGui::PopStyleColor();
        return open;
    };
    const size_t usbCount = functions_.size() - otherPhysical_.size() - virtualPhysical_.size();
    if (section("USB", usbCount, true)) {
        for (int c : usbControllers_) DrawPhysicalNode(c, 0);
        ImGui::TreePop();
    }
    if (!otherPhysical_.empty() && section("Bluetooth, onboard audio and displays", otherPhysical_.size(), true)) {
        for (int o : otherPhysical_) DrawPhysicalNode(o, 0);
        ImGui::TreePop();
    }
    if (!virtualPhysical_.empty() && section("Virtual / software devices", virtualPhysical_.size(), false)) {
        for (int o : virtualPhysical_) DrawPhysicalNode(o, 0);
        ImGui::TreePop();
    }
    ImGui::EndTable();
}

void App::DrawPnpNode(int idx)
{
    const DeviceNode& n = tree_.nodes[idx];
    if (relevantOnly_ && !n.relevant) return;

    const bool filtering = deviceFilter_[0] != 0;
    if (filtering) {
        std::vector<int> stack{ idx };
        bool match = false;
        while (!stack.empty() && !match) {
            int i = stack.back(); stack.pop_back();
            const DeviceNode& d = tree_.nodes[i];
            if (ContainsI(d.name, deviceFilter_) || ContainsI(d.instanceId, deviceFilter_) || ContainsI(d.product, deviceFilter_)) match = true;
            for (int c : d.children) stack.push_back(c);
        }
        if (!match) return;
    }

    bool hasVisibleChildren = false;
    for (int c : n.children)
        if (!relevantOnly_ || tree_.nodes[c].relevant) { hasVisibleChildren = true; break; }

    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick | ImGuiTreeNodeFlags_SpanAvailWidth;
    if (!hasVisibleChildren) flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    if (selected_ == n.instanceId) flags |= ImGuiTreeNodeFlags_Selected;
    if (filtering || relevantOnly_ || IsContainer(n.kind))
        ImGui::SetNextItemOpen(true, filtering ? ImGuiCond_Always : ImGuiCond_Once);

    bool inherited = false;
    const int seat = EffectiveSeat(idx, &inherited);
    if (seat >= 0) {
        ImVec4 c = seats_[seat].color;
        if (inherited) c.w = 0.55f;
        ImGui::PushStyleColor(ImGuiCol_Text, c);
    }
    char label[512];
    snprintf(label, sizeof(label), "%s %s%s###%s", KindIcon(n.kind), n.name.empty() ? n.instanceId.c_str() : n.name.c_str(),
             seat >= 0 && !inherited ? "  <assigned>" : "", n.instanceId.c_str());
    const bool open = ImGui::TreeNodeEx(label, flags);
    if (seat >= 0) ImGui::PopStyleColor();
    DeviceItemInteractions(idx);

    if (open && hasVisibleChildren) {
        for (int c : n.children) DrawPnpNode(c);
        ImGui::TreePop();
    }
}

void App::DrawOfflineDevices()
{
    std::vector<std::string> offline;
    for (auto& [id, seat] : assigned_)
        if (tree_.Find(id) < 0) offline.push_back(id);
    if (offline.empty()) return;
    std::sort(offline.begin(), offline.end());

    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.35f, 0.25f, 0.05f, 1));
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "%zu assigned device(s) not connected###offline", offline.size());
    const bool open = ImGui::CollapsingHeader(hdr, ImGuiTreeNodeFlags_DefaultOpen);
    ImGui::PopStyleColor();
    ui::HelpMarker("These stay assigned and become active again as soon as they are plugged back in. "
                   "Relink moves the assignment to a device that looks like the same one (same model, or same port). "
                   "Forget removes the assignment.");
    if (!open) return;

    std::string forget, relinkFrom, relinkTo;
    if (ImGui::BeginTable("offline", 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupColumn("Device", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Seat", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 6.0f);
        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        for (auto& id : offline) {
            ImGui::PushID(id.c_str());
            auto r = records_.find(id);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextColored(kDim, "%s", DeviceLabel(id).c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s\nLast seen at: %s", id.c_str(), r != records_.end() && !r->second.location.empty() ? r->second.location.c_str() : "unknown");
            ImGui::TableNextColumn();
            const int seat = assigned_[id];
            SeatBadge(seats_[seat].name.c_str(), seats_[seat].color, false);
            ImGui::TableNextColumn();
            const int cand = FindRelinkCandidate(id);
            if (cand >= 0) {
                if (ImGui::SmallButton("Relink")) { relinkFrom = id; relinkTo = tree_.nodes[cand].instanceId; }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Move this assignment to:\n%s  (%s)\n%s", DisplayName(cand).c_str(), PortText(cand).c_str(),
                                      tree_.nodes[cand].instanceId.c_str());
                ImGui::SameLine();
            }
            if (ImGui::SmallButton("Forget")) forget = id;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!relinkFrom.empty()) Relink(relinkFrom, relinkTo);
    if (!forget.empty()) Assign(forget, -1);
    ImGui::Spacing();
}

void App::DrawDeviceTree()
{
    if (!ImGui::Begin("Device Tree")) { ImGui::End(); return; }
    if (ImGui::Button("Refresh")) RefreshDevices();
    ImGui::SameLine();
    if (ImGui::Button("Identify monitors")) IdentifyMonitors();
    ImGui::SetItemTooltip("Shows each monitor's number, name and seat on that monitor for a few seconds.\nRight-click a speaker for a test sound.");
    ImGui::SameLine();
    ImGui::RadioButton("Physical devices", &deviceView_, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Full PnP tree", &deviceView_, 1);
    if (deviceView_ == 1) {
        ImGui::SameLine();
        ImGui::Checkbox("Input/USB/AV only", &relevantOnly_);
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##filter", "filter by name, function or instance ID", deviceFilter_, sizeof(deviceFilter_));
    ImGui::TextColored(kDim, "Drag a device or hub onto a seat (or right-click). A hub's seat applies to everything plugged into it.");
    ImGui::Separator();

    DrawOfflineDevices();

    ImGui::BeginChild("tree");
    if (deviceView_ == 0) {
        DrawPhysicalView();
    } else {
        // Skip the PnP tree's synthetic root so top-level buses are visible.
        for (int r : tree_.roots) {
            if (tree_.nodes[r].instanceId == R"(HTREE\ROOT\0)")
                for (int c : tree_.nodes[r].children) DrawPnpNode(c);
            else
                DrawPnpNode(r);
        }
    }
    ImGui::EndChild();
    ImGui::End();
}
