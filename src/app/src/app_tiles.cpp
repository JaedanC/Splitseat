// Device tiles (the Room page, the tray) and what is in use now.
//
// A tile stands for one device wherever it is shown: its seat's colour as the border, a green dot
// while it is in use, small icons for how Splitseat recognises it (serial number or USB port) and
// how it is shared, and a + for its parts (a sound device's outputs and inputs, a hub's devices).
// Drag a tile, or one of its parts, onto a seat; click it to inspect it.
//
// In use: input this session sees (Raw Input), the input filter's packet counters for keyboards
// and mice routed to seats (the service's driver report), and sound endpoints' levels.
#include "app.h"
#include "audio_probe.h"
#include "rawinput.h"
#include "ui_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace ui;

namespace {

constexpr double kActiveFor = 0.6; // seconds a device counts as "in use" after its last input or sound

bool IsContainerKind(DeviceKind k) { return k == DeviceKind::Controller || k == DeviceKind::RootHub || k == DeviceKind::Hub; }
bool StartsWithText(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
bool IsEndpointId(const std::string& id) { return audio::IsRenderEndpoint(id) || audio::IsCaptureEndpoint(id); }

DeviceKind MainKindOf(uint32_t f)
{
    for (DeviceKind k : { DeviceKind::Keyboard, DeviceKind::Mouse, DeviceKind::Gamepad, DeviceKind::Audio, DeviceKind::Monitor, DeviceKind::Hid })
        if (f & KindBit(k)) return k;
    return DeviceKind::UsbDevice;
}

ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }

const ImVec4 kTile = { 0.15f, 0.16f, 0.19f, 1 };
const ImVec4 kTileFree = { 0.12f, 0.13f, 0.15f, 1 };
const ImVec4 kTileHi = { 0.21f, 0.22f, 0.26f, 1 };
const ImVec4 kInUse = { 0.24f, 0.86f, 0.52f, 1 };

std::string FitText(const std::string& s, float width)
{
    if (width <= 0) return {};
    if (ImGui::CalcTextSize(s.c_str()).x <= width) return s;
    std::string t = s;
    while (!t.empty() && ImGui::CalcTextSize((t + "...").c_str()).x > width) t.pop_back();
    return t + "...";
}

} // namespace

// ------------------------------------------------------------------ icons

void ui::IdentityIcon(ImDrawList* dl, bool serial, ImVec2 c, float size, ImU32 col)
{
    const float s = size * 0.5f, t = std::max(1.0f, size * 0.1f);
    if (serial) { // a tag: recognised by the device itself
        const ImVec2 pts[5] = { ImVec2(c.x - s, c.y), ImVec2(c.x - s * 0.35f, c.y - s * 0.7f), ImVec2(c.x + s, c.y - s * 0.7f),
                                ImVec2(c.x + s, c.y + s * 0.7f), ImVec2(c.x - s * 0.35f, c.y + s * 0.7f) };
        dl->AddPolyline(pts, 5, col, ImDrawFlags_Closed, t);
        dl->AddCircleFilled(ImVec2(c.x - s * 0.25f, c.y), s * 0.18f, col);
    } else { // a plug: recognised by the port it is in
        dl->AddLine(ImVec2(c.x - s * 0.35f, c.y - s), ImVec2(c.x - s * 0.35f, c.y - s * 0.45f), col, t);
        dl->AddLine(ImVec2(c.x + s * 0.35f, c.y - s), ImVec2(c.x + s * 0.35f, c.y - s * 0.45f), col, t);
        dl->AddRect(ImVec2(c.x - s * 0.65f, c.y - s * 0.45f), ImVec2(c.x + s * 0.65f, c.y + s * 0.35f), col, s * 0.25f, 0, t);
        dl->AddLine(ImVec2(c.x, c.y + s * 0.35f), ImVec2(c.x, c.y + s), col, t);
    }
}

void ui::ModeIcon(ImDrawList* dl, multiseat::SharingMode m, ImVec2 c, float size, ImU32 col)
{
    using M = multiseat::SharingMode;
    const float s = size * 0.5f, t = std::max(1.0f, size * 0.1f);
    switch (m) {
    case M::Broadcast: // a dot with waves
        dl->AddCircleFilled(c, s * 0.18f, col);
        for (float r : { s * 0.5f, s * 0.9f }) {
            dl->PathArcTo(c, r, -0.8f, 0.8f, 8); dl->PathStroke(col, 0, t);
            dl->PathArcTo(c, r, 3.14159f - 0.8f, 3.14159f + 0.8f, 8); dl->PathStroke(col, 0, t);
        }
        break;
    case M::Kvm: // arrows both ways
        dl->AddLine(ImVec2(c.x - s, c.y - s * 0.35f), ImVec2(c.x + s, c.y - s * 0.35f), col, t);
        dl->AddLine(ImVec2(c.x + s, c.y - s * 0.35f), ImVec2(c.x + s * 0.5f, c.y - s * 0.8f), col, t);
        dl->AddLine(ImVec2(c.x + s, c.y + s * 0.35f), ImVec2(c.x - s, c.y + s * 0.35f), col, t);
        dl->AddLine(ImVec2(c.x - s, c.y + s * 0.35f), ImVec2(c.x - s * 0.5f, c.y + s * 0.8f), col, t);
        break;
    case M::SplitKeys: case M::SplitScreen: // two halves
        dl->AddRect(ImVec2(c.x - s, c.y - s * 0.6f), ImVec2(c.x - s * 0.1f, c.y + s * 0.6f), col, s * 0.15f, 0, t);
        dl->AddRect(ImVec2(c.x + s * 0.1f, c.y - s * 0.6f), ImVec2(c.x + s, c.y + s * 0.6f), col, s * 0.15f, 0, t);
        break;
    case M::Mix: // three sliders
        for (int i = 0; i < 3; ++i) {
            const float x = c.x - s * 0.7f + i * s * 0.7f, k = c.y + (i == 1 ? -s * 0.4f : s * 0.3f);
            dl->AddLine(ImVec2(x, c.y - s), ImVec2(x, c.y + s), col, t);
            dl->AddLine(ImVec2(x - s * 0.28f, k), ImVec2(x + s * 0.28f, k), col, t * 1.6f);
        }
        break;
    case M::FanOut: // one to three
        for (float y : { -s * 0.8f, 0.0f, s * 0.8f }) dl->AddLine(ImVec2(c.x - s * 0.8f, c.y), ImVec2(c.x + s * 0.8f, c.y + y), col, t);
        dl->AddCircleFilled(ImVec2(c.x - s * 0.8f, c.y), s * 0.2f, col);
        break;
    case M::Passthrough: // straight through
        dl->AddLine(ImVec2(c.x - s, c.y), ImVec2(c.x + s, c.y), col, t);
        dl->AddLine(ImVec2(c.x + s, c.y), ImVec2(c.x + s * 0.45f, c.y - s * 0.5f), col, t);
        dl->AddLine(ImVec2(c.x + s, c.y), ImVec2(c.x + s * 0.45f, c.y + s * 0.5f), col, t);
        dl->AddLine(ImVec2(c.x - s * 0.4f, c.y - s * 0.8f), ImVec2(c.x - s * 0.4f, c.y + s * 0.8f), col, t);
        break;
    default: break;
    }
}

// ------------------------------------------------------------------ what goes where

bool App::UsesSerial(int idx) const
{
    const DeviceNode& n = tree_.nodes[idx];
    auto p = policy_.find(n.instanceId);
    const bool followDevice = p == policy_.end() || p->second.identity == multiseat::IdentityPolicy::FollowDevice;
    return followDevice && n.hasSerial;
}

std::vector<int> App::DeviceParts(int idx) const
{
    std::vector<int> out;
    const DeviceNode& n = tree_.nodes[idx];
    if (IsContainerKind(n.kind)) {
        // A hub: the devices plugged into it (through further hubs too).
        std::vector<int> stack{ idx };
        while (!stack.empty()) {
            const int i = stack.back();
            stack.pop_back();
            auto it = viewChildren_.find(i);
            if (it == viewChildren_.end()) continue;
            for (int c : it->second) {
                if (IsContainerKind(tree_.nodes[c].kind)) { stack.push_back(c); continue; }
                auto f = functions_.find(c);
                if (f != functions_.end() && MainKindOf(f->second) == DeviceKind::Monitor) continue;
                out.push_back(c);
            }
        }
        return out;
    }
    auto f = functions_.find(idx);
    if (f == functions_.end() && !IsEndpointId(n.instanceId)) return out;
    if (f != functions_.end() && !(f->second & KindBit(DeviceKind::Audio))) return out;
    // A sound device: each of its outputs and inputs, when it has more than one.
    std::vector<int> stack{ idx };
    while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        if (i != idx && IsEndpointId(tree_.nodes[i].instanceId)) out.push_back(i);
        for (int c : tree_.nodes[i].children) stack.push_back(c);
    }
    if (out.size() < 2) out.clear();
    std::sort(out.begin(), out.end(), [&](int a, int b) { return tree_.nodes[a].name < tree_.nodes[b].name; });
    return out;
}

std::vector<App::RoomTile> App::CollectRoomTiles() const
{
    std::vector<RoomTile> out;
    std::set<int> listed;
    auto assignedAbove = [&](int idx) {
        for (int p = tree_.nodes[idx].parent; p >= 0; p = tree_.nodes[p].parent)
            if (assigned_.count(tree_.nodes[p].instanceId)) return p;
        return -1;
    };
    auto add = [&](int idx, int partOf) {
        if (!listed.insert(idx).second) return;
        RoomTile t;
        t.idx = idx;
        t.id = tree_.nodes[idx].instanceId;
        t.seat = EffectiveFeed(idx).owner;
        if (t.seat < 0) t.desk = DeskOfNode(idx);
        t.partOf = partOf;
        out.push_back(t);
    };
    for (const auto& [idx, f] : functions_) {
        const std::string& id = tree_.nodes[idx].instanceId;
        const bool direct = assigned_.count(id) > 0;
        // Software devices only once assigned; Splitseat's virtual pads always, to be dragged onto a seat.
        if (std::find(virtualPhysical_.begin(), virtualPhysical_.end(), idx) != virtualPhysical_.end() && !direct &&
            VirtualPadNumber(idx) == 0)
            continue;
        const DeviceKind k = MainKindOf(f);
        if (k == DeviceKind::Monitor) continue;                                        // on the Screens picture
        if ((k == DeviceKind::Hid || k == DeviceKind::UsbDevice) && !direct) continue; // vendor and storage devices: when assigned
        const int above = assignedAbove(idx);
        if (above >= 0 && !direct) continue;                                           // a part of its hub's tile
        if (!direct && !deskOf_.count(id))                                             // a part of its desk hub's tile
            if (const int d = DeskOfNode(idx); d >= 0) {
                bool deskAbove = false;
                for (int p = tree_.nodes[idx].parent; p >= 0 && !deskAbove; p = tree_.nodes[p].parent) deskAbove = deskOf_.count(tree_.nodes[p].instanceId) > 0;
                if (deskAbove) continue;
            }
        add(idx, above >= 0 && EffectiveFeed(above).owner != EffectiveFeed(idx).owner ? above : -1);
    }
    for (const auto& [id, seat] : assigned_) {
        const int idx = tree_.Find(id);
        if (idx < 0) { // not connected now: it keeps its seat
            RoomTile t;
            t.id = id;
            t.seat = seat;
            out.push_back(t);
            continue;
        }
        if (listed.count(idx)) continue;
        // Its own tile only if it is in another seat than what it is part of.
        int parent = -1;
        for (int p = tree_.nodes[idx].parent; p >= 0 && parent < 0; p = tree_.nodes[p].parent)
            if (functions_.count(p) || assigned_.count(tree_.nodes[p].instanceId)) parent = p;
        if (parent >= 0 && EffectiveFeed(parent).owner == seat && !IsContainerKind(tree_.nodes[idx].kind)) continue;
        add(idx, parent >= 0 && !IsContainerKind(tree_.nodes[idx].kind) ? parent : -1);
    }
    for (const auto& [id, desk] : deskOf_) { // desk devices that are unplugged: still shown in their desk
        if (tree_.Find(id) >= 0) {
            if (const int idx = tree_.Find(id); !listed.count(idx) && !IsContainerKind(tree_.nodes[idx].kind)) add(idx, -1);
            continue;
        }
        RoomTile t;
        t.id = id;
        t.desk = desk;
        out.push_back(t);
    }
    std::sort(out.begin(), out.end(), [&](const RoomTile& a, const RoomTile& b) {
        auto rank = [&](const RoomTile& t) {
            const DeviceKind k = t.idx >= 0 && functions_.count(t.idx) ? MainKindOf(functions_.at(t.idx)) : GlyphKind(t.id);
            switch (k) {
            case DeviceKind::Keyboard: return 0;
            case DeviceKind::Mouse: return 1;
            case DeviceKind::Gamepad: return 2;
            case DeviceKind::Audio: return 3;
            default: return 4;
            }
        };
        const int ra = rank(a), rb = rank(b);
        return ra != rb ? ra < rb : DeviceLabel(a.id) < DeviceLabel(b.id);
    });
    return out;
}

void App::DropDevice(const std::string& id, int seat)
{
    const int idx = tree_.Find(id);
    if (seat >= 0 && idx >= 0) {
        // Dropped where the device it is part of already is: it follows that device again.
        for (int p = tree_.nodes[idx].parent; p >= 0; p = tree_.nodes[p].parent) {
            auto it = assigned_.find(tree_.nodes[p].instanceId);
            if (it == assigned_.end()) continue;
            if (it->second == seat && assigned_.count(id)) { Assign(id, -1); return; }
            break;
        }
    }
    Assign(id, seat);
}

// ------------------------------------------------------------------ in use

void App::UpdateActivity(double now)
{
    for (const auto& [h, st] : g_rawInput.devices)
        if (now - st.lastEventTime < kActiveFor && !st.instanceId.empty()) activeAt_[st.instanceId] = std::max(activeAt_[st.instanceId], st.lastEventTime);
    // Keyboards and mice routed to a seat never reach this session: the input filter counts them.
    if (service_.Connected() && service_.hasDriverReport)
        for (const auto& d : service_.driverReport.devices) {
            if (!d.inputFiltered) continue;
            auto [it, fresh] = packetsSeen_.try_emplace(d.instanceId, d.packets);
            if (!fresh && it->second != d.packets) activeAt_[d.instanceId] = now;
            it->second = d.packets;
        }
    // Game controllers. Raw input reports only changes: a button or hat held counts too.
    for (const auto& [h, st] : g_rawInput.devices)
        if (!st.preparsed.empty() && !st.instanceId.empty() && (!st.padButtons.empty() || st.hat >= 0)) activeAt_[st.instanceId] = now;
    // XInput controllers send no raw input: read each one this session may open ~10 times a
    // second (opened and closed again each time) ...
    if (now >= nextPadPoll_) {
        nextPadPoll_ = now + 0.1;
        if (now >= nextPadList_) {
            nextPadList_ = now + 2.0;
            padPaths_.clear();
            for (const auto& d : multiseat::xusb::Enumerate()) padPaths_.emplace_back(d.path, d.instanceId);
        }
        for (const auto& [path, id] : padPaths_) {
            multiseat::xusb::State st;
            if (!multiseat::xusb::ReadStateOnce(path, st)) { padLast_.erase(path); continue; }
            auto it = padLast_.find(path);
            if (multiseat::xusb::InUse(st, it != padLast_.end() ? &it->second : nullptr)) activeAt_[id] = now;
            padLast_[path] = st;
        }
    }
    // ... and the service reports the ones this session may not open (other seats').
    for (auto it = service_.padActiveAt.begin(); it != service_.padActiveAt.end();) {
        if (now - it->second > 5.0) { it = service_.padActiveAt.erase(it); continue; }
        if (now - it->second < kActiveFor) activeAt_[it->first] = std::max(activeAt_[it->first], it->second);
        ++it;
    }
    // Sound: every endpoint's level, and a recording on the inspected microphone so its level shows.
    if (now >= nextLevelWatch_) {
        nextLevelWatch_ = now + 1.0;
        std::vector<std::string> endpoints, listen;
        for (const auto& n : tree_.nodes)
            if (IsEndpointId(n.instanceId)) endpoints.push_back(n.instanceId);
        const int sel = tree_.Find(selected_);
        if (sel >= 0) {
            std::vector<int> stack{ sel };
            while (!stack.empty()) {
                const int i = stack.back();
                stack.pop_back();
                if (audio::IsCaptureEndpoint(tree_.nodes[i].instanceId)) listen.push_back(tree_.nodes[i].instanceId);
                for (int c : tree_.nodes[i].children) stack.push_back(c);
            }
        }
        audio::WatchLevels(endpoints, listen);
    }
    if (now >= nextLevelSample_) {
        nextLevelSample_ = now + 1.0 / 15;
        for (const auto& n : tree_.nodes) {
            if (!IsEndpointId(n.instanceId)) continue;
            const float level = audio::Level(n.instanceId);
            if (level > 0.01f) activeAt_[n.instanceId] = now;
            auto& h = levelHistory_[n.instanceId];
            h.push_back(level);
            while (h.size() > 90) h.pop_front();
        }
    }
    activeNodes_.clear();
    for (auto it = activeAt_.begin(); it != activeAt_.end();) {
        if (now - it->second > 5.0) { it = activeAt_.erase(it); continue; }
        if (now - it->second < kActiveFor)
            for (int i = tree_.Find(it->first); i >= 0 && activeNodes_.insert(i).second; i = tree_.nodes[i].parent) {}
        ++it;
    }
}

// ------------------------------------------------------------------ a tile

void App::DrawDeviceTile(const RoomTile& t, float width)
{
    const float fs = ImGui::GetFontSize();
    const float headH = fs * 2.7f, partH = fs * 1.75f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const int idx = t.idx;
    const Feed f = idx >= 0 ? EffectiveFeed(idx) : FeedFor(t.id);
    const bool assigned = f.owner >= 0;
    const ImVec4 seatCol = assigned ? seats_[f.owner].color : kDim;
    const std::vector<int> parts = idx >= 0 ? DeviceParts(idx) : std::vector<int>{};
    const bool open = !parts.empty() && openTiles_.count(t.id);
    std::vector<int> alsoFeeds;
    for (int s = 0; s < seatCount_; ++s)
        if (s != f.owner && f.Feeds(s)) alsoFeeds.push_back(s);
    // A part that belongs to another seat: the + gets a dot in that seat's colour.
    int partElsewhere = -1;
    for (int p : parts) {
        const int o = EffectiveFeed(p).owner;
        if (o != f.owner && o >= 0) partElsewhere = o;
    }
    const float feedsH = alsoFeeds.empty() ? 0.0f : fs * 1.0f;
    const float total = headH + feedsH + (open ? parts.size() * (partH + fs * 0.3f) + fs * 0.3f : 0.0f);
    const ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + width, a.y + total);

    ImGui::PushID(t.id.c_str());
    ImGui::SetNextItemAllowOverlap();
    ImGui::InvisibleButton("tile", ImVec2(width, headH));
    const bool hovered = ImGui::IsItemHovered();
    if (idx >= 0) {
        DeviceItemInteractions(idx); // drag, select, right-click menu, tooltip
    } else {
        if (ImGui::IsItemClicked()) selected_ = t.id;
        if (ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload(kDevicePayload, t.id.c_str(), t.id.size() + 1);
            ImGui::Text("Assign: %s", DeviceLabel(t.id).c_str());
            ImGui::EndDragDropSource();
        }
        ImGui::SetItemTooltip("%s\nNot connected now. It keeps its seat and goes back to it when plugged in.", DeviceLabel(t.id).c_str());
        if (ImGui::BeginPopupContextItem()) {
            for (int s = 0; s < seatCount_; ++s)
                if (ImGui::MenuItem(("Assign to " + seats_[s].name).c_str())) Assign(t.id, s);
            if (ImGui::MenuItem("Unassign (forget it)")) Assign(t.id, -1);
            ImGui::EndPopup();
        }
    }
    if (!parts.empty()) {
        ImGui::SetCursorScreenPos(ImVec2(a.x + fs * 0.45f, a.y + (headH - fs * 1.25f) * 0.5f));
        if (ImGui::InvisibleButton("parts", ImVec2(fs * 1.25f, fs * 1.25f))) {
            if (open) openTiles_.erase(t.id); else openTiles_.insert(t.id);
        }
        ImGui::SetItemTooltip(open ? "Hide its parts" : "Show its parts: drag one onto a seat on its own");
    }

    // ---- the header
    const bool selected = selected_ == t.id;
    const float r = fs * 0.45f;
    dl->AddRectFilled(a, b, Col(selected ? kTileHi : hovered ? ImVec4(0.18f, 0.19f, 0.23f, 1) : assigned ? kTile : kTileFree), r);
    dl->AddRect(a, b, Col(seatCol, assigned ? (f.inherited ? 0.6f : 1.0f) : 0.45f), r, 0, assigned ? 1.6f : 1.0f);
    float x = a.x + fs * 0.5f;
    if (!parts.empty()) {
        const ImVec2 pa(a.x + fs * 0.45f, a.y + (headH - fs * 1.25f) * 0.5f), pb(pa.x + fs * 1.25f, pa.y + fs * 1.25f);
        dl->AddRectFilled(pa, pb, Col(ImVec4(0.2f, 0.21f, 0.25f, 1)), fs * 0.25f);
        dl->AddRect(pa, pb, Col(kDim, 0.7f), fs * 0.25f);
        const char* g = open ? "-" : "+";
        dl->AddText(ImVec2((pa.x + pb.x - ImGui::CalcTextSize(g).x) * 0.5f, pa.y + (fs * 1.25f - fs) * 0.5f), IM_COL32_WHITE, g);
        if (partElsewhere >= 0) {
            dl->AddCircleFilled(ImVec2(pb.x, pa.y), fs * 0.27f, Col(kTile));
            dl->AddCircleFilled(ImVec2(pb.x, pa.y), fs * 0.2f, Col(seats_[partElsewhere].color));
        }
        x = pb.x + fs * 0.35f;
    }
    const DeviceKind kind = idx >= 0 && functions_.count(idx) ? MainKindOf(functions_.at(idx))
                          : idx >= 0 && IsContainerKind(tree_.nodes[idx].kind) ? DeviceKind::Hub
                          : idx >= 0 && IsEndpointId(t.id) ? DeviceKind::Audio
                          : GlyphKind(t.id);
    DeviceGlyph(dl, kind, ImVec2(x + fs * 0.6f, a.y + headH * 0.5f), fs * 1.05f, Col(assigned ? seatCol : ImVec4(0.8f, 0.81f, 0.84f, 1)));
    const float tx = x + fs * 1.5f;

    // Right: in use, recognised by, shared, player.
    float rx = b.x - fs * 0.75f;
    const ImVec2 dotC(rx, a.y + headH * 0.5f);
    const bool active = idx >= 0 && DeviceActive(idx);
    if (active) {
        dl->AddCircleFilled(dotC, fs * 0.42f, Col(kInUse, 0.25f));
        dl->AddCircleFilled(dotC, fs * 0.26f, Col(kInUse));
    } else {
        dl->AddCircle(dotC, fs * 0.24f, Col(kDim, 0.7f), 12, 1.2f);
    }
    auto iconTip = [&](ImVec2 c, const char* tip) {
        if (hovered && std::fabs(ImGui::GetMousePos().x - c.x) < fs * 0.5f && std::fabs(ImGui::GetMousePos().y - c.y) < fs * 0.6f) ImGui::SetTooltip("%s", tip);
    };
    iconTip(dotC, active ? "In use now" : "Quiet: no input or sound right now");
    rx -= fs * 1.2f;
    if (idx >= 0 && StartsWithText(t.id, "USB\\")) {
        const bool serial = UsesSerial(idx);
        const ImVec2 c(rx, a.y + headH * 0.5f);
        IdentityIcon(dl, serial, c, fs * 0.95f, Col(kDim));
        iconTip(c, serial ? "Recognised by its serial number: it keeps its seat on any USB port"
                          : "Recognised by its USB port: plugged in elsewhere, it looks like a new device");
        rx -= fs * 1.25f;
    }
    if (f.mode != multiseat::SharingMode::Exclusive && assigned) {
        const ImVec2 c(rx, a.y + headH * 0.5f);
        ModeIcon(dl, f.mode, c, fs * 0.95f, Col(kDim));
        iconTip(c, kModes[(int)f.mode].name);
        rx -= fs * 1.25f;
    }
    // A virtual pad's number (Virtual Input window), as on its drawn Xbox button.
    if (const int number = idx >= 0 ? VirtualPadNumber(idx) : 0; number > 0) {
        char p[8];
        snprintf(p, sizeof(p), "V%d", number);
        const float w = ImGui::CalcTextSize(p).x + fs * 0.5f;
        const ImVec2 pa(rx - w + fs * 0.4f, a.y + (headH - fs * 1.15f) * 0.5f);
        dl->AddRect(pa, ImVec2(pa.x + w, pa.y + fs * 1.15f), Col(ImVec4(0.75f, 0.85f, 1.0f, 0.9f)), fs * 0.3f);
        dl->AddText(ImVec2(pa.x + fs * 0.25f, pa.y + fs * 0.07f), IM_COL32_WHITE, p);
        iconTip(ImVec2(pa.x + w * 0.5f, pa.y + fs * 0.55f), "Virtual pad: the number on its Xbox button in the Virtual Input window");
        rx = pa.x - fs * 0.4f;
    }
    const int player = idx >= 0 ? ControllerPlayer(t.id) : 0;
    if (player > 0) {
        char p[8];
        snprintf(p, sizeof(p), "P%d", player);
        const float w = ImGui::CalcTextSize(p).x + fs * 0.5f;
        const ImVec2 pa(rx - w + fs * 0.4f, a.y + (headH - fs * 1.15f) * 0.5f);
        dl->AddRectFilled(pa, ImVec2(pa.x + w, pa.y + fs * 1.15f), Col(seatCol, 0.3f), fs * 0.3f);
        dl->AddText(ImVec2(pa.x + fs * 0.25f, pa.y + fs * 0.07f), IM_COL32_WHITE, p);
        rx = pa.x - fs * 0.4f;
    }

    // Name and what it is.
    std::string sub;
    if (idx < 0) sub = "Not connected";
    else if (t.partOf >= 0) sub = "Part of " + DisplayName(t.partOf);
    else if (!parts.empty()) {
        int elsewhere = 0;
        for (int p : parts) elsewhere += EffectiveFeed(p).owner != f.owner;
        sub = std::to_string(parts.size()) + (IsContainerKind(tree_.nodes[idx].kind) ? " devices" : " parts") +
              (elsewhere ? ", " + std::to_string(elsewhere) + " on another seat" : "");
    } else if (IsEndpointId(t.id)) sub = audio::IsCaptureEndpoint(t.id) ? "Microphone" : "Sound output";
    else sub = FunctionsText(idx);
    if (f.inherited && idx >= 0 && t.partOf < 0) sub += " (via " + DeviceLabel(f.fromId) + ")";
    const std::string name = idx >= 0 ? DisplayName(idx) : DeviceLabel(t.id);
    dl->AddText(ImVec2(tx, a.y + fs * 0.32f), Col(idx < 0 ? kDim : ImVec4(1, 1, 1, 1)), FitText(name, rx - tx - fs * 0.2f).c_str());
    dl->AddText(ImVec2(tx, a.y + fs * 1.38f), Col(kDim), FitText(sub, rx - tx - fs * 0.2f).c_str());

    // Other seats it feeds (broadcast, KVM...).
    float y = a.y + headH;
    if (!alsoFeeds.empty()) {
        float px = tx;
        dl->AddText(ImVec2(px, y - fs * 0.15f), Col(kDim), "also");
        px += ImGui::CalcTextSize("also").x + fs * 0.35f;
        for (int s : alsoFeeds) {
            dl->AddRectFilled(ImVec2(px, y + fs * 0.15f), ImVec2(px + fs * 0.9f, y + fs * 0.45f), Col(seats_[s].color), fs * 0.15f);
            px += fs * 1.1f;
        }
        y += feedsH;
    }

    // ---- the parts, each its own drag source
    if (open) {
        y += fs * 0.15f;
        for (int p : parts) {
            const Feed pf = EffectiveFeed(p);
            const ImVec4 pc = pf.owner >= 0 ? seats_[pf.owner].color : kDim;
            const ImVec2 pa(a.x + fs * 1.6f, y), pb(b.x - fs * 0.45f, y + partH);
            ImGui::SetCursorScreenPos(pa);
            ImGui::PushID(p);
            ImGui::InvisibleButton("part", ImVec2(pb.x - pa.x, partH));
            const bool ph = ImGui::IsItemHovered();
            DeviceItemInteractions(p);
            ImGui::PopID();
            dl->AddRectFilled(pa, pb, Col(selected_ == tree_.nodes[p].instanceId ? kTileHi : ph ? ImVec4(0.17f, 0.18f, 0.21f, 1) : kTileFree), fs * 0.3f);
            dl->AddRect(pa, pb, Col(pc, pf.owner >= 0 ? 1.0f : 0.45f), fs * 0.3f, 0, 1.3f);
            for (int g = 0; g < 3; ++g) // a grip
                for (int k = 0; k < 2; ++k)
                    dl->AddCircleFilled(ImVec2(pa.x + fs * (0.45f + k * 0.3f), pa.y + partH * 0.5f + (g - 1) * fs * 0.28f), fs * 0.07f, Col(kDim));
            const std::string where = pf.owner >= 0 ? seats_[pf.owner].name : "Not assigned";
            const float ww = ImGui::CalcTextSize(where.c_str()).x;
            const float textX = pa.x + fs * 1.1f;
            const bool pActive = DeviceActive(p);
            float right = pb.x - fs * 0.4f;
            if (pActive) { dl->AddCircleFilled(ImVec2(right - fs * 0.2f, pa.y + partH * 0.5f), fs * 0.2f, Col(kInUse)); right -= fs * 0.6f; }
            dl->AddText(ImVec2(right - ww, pa.y + (partH - fs) * 0.5f), Col(pc), where.c_str());
            dl->AddText(ImVec2(textX, pa.y + (partH - fs) * 0.5f), IM_COL32_WHITE, FitText(DisplayName(p), right - ww - textX - fs * 0.4f).c_str());
            y += partH + fs * 0.3f;
        }
    }
    ImGui::SetCursorScreenPos(a);
    ImGui::Dummy(ImVec2(width, total));
    ImGui::PopID();
}
