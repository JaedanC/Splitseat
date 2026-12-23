// Shared desks (KVM): a keyboard, mouse, sound device and screen that the seats take turns at.
//
// A desk's devices are assigned to no seat, so while it is the Desktop's turn (and while
// Splitseat is off) they simply work here. When it is another seat's turn the service routes the
// desk's keyboard and mouse to that seat and plays its sound on the desk's sound device, and the
// compositor shows that seat on the desk's screen: the frontend keeps one full-screen view per
// seat of the desk there (DisplayView::desk), of which only the one whose turn it is shows. The
// next-seat shortcut pressed on the desk's own keyboard moves the desk on (service:
// PolicyEngine::SetDeskSeat).
#include "app.h"
#include "ui_common.h"

#include <algorithm>
#include <cstdio>

using namespace ui;

namespace {
const ImVec4 kDeskColour(0.80f, 0.82f, 0.88f, 1.0f);
const ImVec4 kPanel = { 0.13f, 0.14f, 0.17f, 1 }; // as the seat cards (app_room.cpp)
ImU32 Col(const ImVec4& c, float alpha = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha)); }
}

int App::DeskOfNode(int idx) const
{
    for (int n = idx; n >= 0; n = tree_.nodes[n].parent) {
        const std::string& id = tree_.nodes[n].instanceId;
        if (assigned_.count(id)) return -1; // a seat decides
        if (auto it = deskOf_.find(id); it != deskOf_.end()) return it->second < (int)desks_.size() ? it->second : -1;
    }
    return -1;
}

int App::DeskTurn(int desk) const
{
    if (!service_.Connected() || service_.active != 1 || desk < 0 || desk >= (int)service_.deskTurns.size()) return 0;
    return service_.deskTurns[desk];
}

void App::PutInDesk(const std::string& id, int desk)
{
    if (desk < 0 || desk >= (int)desks_.size()) return;
    Assign(id, -1);
    deskOf_[id] = desk;
    RememberDevice(id);
}

void App::RemoveDesk(int desk)
{
    if (desk < 0 || desk >= (int)desks_.size()) return;
    for (auto it = deskOf_.begin(); it != deskOf_.end();) {
        if (it->second == desk) { records_.erase(it->first); it = deskOf_.erase(it); continue; }
        if (it->second > desk) --it->second;
        ++it;
    }
    desks_.erase(desks_.begin() + desk);
    for (int i = (int)layout_.views.size() - 1; i >= 0; --i) {
        auto& v = layout_.views[i];
        if (v.desk == desk + 1) { layout_.views.erase(layout_.views.begin() + i); FixKvmAfterRemove(layout_, i); continue; }
        if (v.desk > desk + 1) --v.desk;
    }
    LayoutChanged();
}

void App::DeskDropTarget(int desk)
{
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload(kDevicePayload)) PutInDesk(std::string((const char*)p->Data), desk);
        ImGui::EndDragDropTarget();
    }
}

void App::SyncDeskViews()
{
    // Wanted: for each desk with a screen, a full-screen view of each of its seats (not the
    // Desktop: its turn shows the PC's own desktop, no view).
    struct Want { int desk, seat; std::string monitor; bool found = false; };
    std::vector<Want> want;
    for (int d = 0; d < (int)desks_.size(); ++d) {
        if (desks_[d].monitor.empty()) continue;
        for (int s = 1; s < seatCount_; ++s)
            if ((desks_[d].seats >> s) & 1) want.push_back({ d + 1, s, desks_[d].monitor });
    }
    bool changed = false;
    for (int i = (int)layout_.views.size() - 1; i >= 0; --i) {
        const auto& v = layout_.views[i];
        if (v.desk <= 0) continue;
        auto w = std::find_if(want.begin(), want.end(), [&](const Want& x) { return !x.found && x.desk == v.desk && x.seat == v.seat && x.monitor == v.monitor; });
        if (w != want.end()) { w->found = true; continue; }
        layout_.views.erase(layout_.views.begin() + i);
        FixKvmAfterRemove(layout_, i);
        changed = true;
    }
    for (const Want& w : want) {
        if (w.found) continue;
        multiseat::DisplayView v;
        v.seat = w.seat;
        v.monitor = w.monitor;
        v.desk = w.desk;
        v.x = 0; v.y = 0; v.w = 1; v.h = 1;
        v.seatMonitor = 0; // the seat's main screen, mirrored here
        layout_.views.push_back(v);
        changed = true;
    }
    if (changed) { selectedView_ = -1; LayoutChanged(); }
}

void App::DrawDeskCard(int d, float width, const std::vector<RoomTile>& tiles)
{
    const float fs = ImGui::GetFontSize();
    multiseat::DeskConfig& desk = desks_[d];
    const ImGuiPayload* dragging = ImGui::GetDragDropPayload();
    const bool draggingDevice = dragging && dragging->IsDataType(kDevicePayload);
    const int turn = DeskTurn(d);
    const bool on = IsOn() && service_.active == 1;

    ImGui::PushID(1000 + d);
    ImGui::PushStyleColor(ImGuiCol_Border, turn >= 0 && turn < seatCount_ ? seats_[turn].color : kDeskColour);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kPanel);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, fs * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 2.5f);
    ImGui::BeginChild("desk", ImVec2(width, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::PushTextWrapPos(0.0f);

    // ---- its name, and remove
    {
        DeviceGlyphHere(DeviceKind::Monitor, Col(kDeskColour));
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", desk.name.c_str());
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - fs * 1.8f);
        if (ImGui::InputText("##name", buf, sizeof(buf))) desk.name = buf;
        ImGui::SetItemTooltip("The shared desk's name");
        ImGui::SameLine();
        if (ImGui::SmallButton("x")) ImGui::OpenPopup("remove");
        ImGui::SetItemTooltip("Remove this shared desk (its devices go back to Not assigned)");
        if (ImGui::BeginPopup("remove")) {
            ImGui::Text("Remove %s?", desk.name.c_str());
            ImGui::TextColored(kDim, "Its devices go back to Not assigned.");
            if (ImGui::Button("Remove")) {
                RemoveDesk(d);
                ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
                ImGui::PopTextWrapPos();
                ImGui::EndChild();
                ImGui::PopID();
                return;
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }

    // ---- whose turn: one button per seat of the desk (switching works while Splitseat is on)
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kDim, on ? "Now:" : "Takes turns:");
    const float lineEnd = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
    float right = ImGui::GetItemRectMax().x;
    int members = 0;
    for (int s = 0; s < seatCount_; ++s) {
        if (!((desk.seats >> s) & 1)) continue;
        ++members;
        const bool now = turn == s;
        const float w = ImGui::CalcTextSize(seats_[s].name.c_str()).x + ImGui::GetStyle().FramePadding.x * 2;
        if (right + ImGui::GetStyle().ItemSpacing.x + w <= lineEnd) ImGui::SameLine();
        const ImVec4 c = seats_[s].color;
        ImGui::PushStyleColor(ImGuiCol_Button, now ? ImVec4(c.x * 0.55f, c.y * 0.55f, c.z * 0.55f, 1) : ImVec4(0.15f, 0.16f, 0.19f, 1));
        ImGui::PushStyleColor(ImGuiCol_Text, now ? ImVec4(1, 1, 1, 1) : c);
        ImGui::PushID(s);
        if (ImGui::Button(seats_[s].name.c_str()) && on && !now) service_.SendDeskSeat(d, s);
        ImGui::PopID();
        ImGui::PopStyleColor(2);
        right = ImGui::GetItemRectMax().x;
        if (on) ImGui::SetItemTooltip(now ? "%s has the desk now" : "Give the desk to %s", seats_[s].name.c_str());
        else ImGui::SetItemTooltip("While Splitseat is off the desk is the Desktop's.\nOn: click a seat to give it the desk.");
    }
    if (!members) ImGui::TextColored(kWarn, "Tick the seats that share it below.");
    ImGui::TextColored(kDim, "Next seat: %s on its keyboard (while each keyboard and mouse goes to its own seat).", hotkeyDesk_.c_str());

    // ---- its devices
    ImGui::Spacing();
    int shown = 0;
    for (const RoomTile& t : tiles) {
        if (t.desk != d) continue;
        DrawDeviceTile(t, ImGui::GetContentRegionAvail().x);
        ++shown;
    }
    if (!shown) ImGui::TextColored(kDim, draggingDevice ? "Drop it here." : "Drag the desk's keyboard, mouse and headset or speakers here.");

    // ---- its screen
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    {
        std::string current = "No screen";
        for (const auto& m : monitors_) {
            const std::string id = ToUpper(m.instanceId.empty() ? m.gdiName : m.instanceId);
            if (id == desk.monitor) {
                char b[96];
                snprintf(b, sizeof(b), "Screen: Display %d (%ldx%ld)", m.number, m.rect.right - m.rect.left, m.rect.bottom - m.rect.top);
                current = b;
            }
        }
        if (!desk.monitor.empty() && current == "No screen") current = "Screen: not connected";
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##screen", current.c_str())) {
            if (ImGui::Selectable("No screen", desk.monitor.empty())) desk.monitor.clear();
            for (const auto& m : monitors_) {
                const std::string id = ToUpper(m.instanceId.empty() ? m.gdiName : m.instanceId);
                char b[96];
                snprintf(b, sizeof(b), "Display %d (%ldx%ld)%s", m.number, m.rect.right - m.rect.left, m.rect.bottom - m.rect.top,
                         m.primary ? ", main" : "");
                if (ImGui::Selectable(b, id == desk.monitor)) desk.monitor = id;
            }
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("The desk's screen shows the seat whose turn it is (the Desktop's turn: this PC's own desktop).");
    }

    // ---- which seats share it
    ImGui::TextColored(kDim, "Shared by:");
    right = ImGui::GetItemRectMax().x;
    for (int s = 0; s < seatCount_; ++s) {
        const float w = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(seats_[s].name.c_str()).x;
        if (right + ImGui::GetStyle().ItemSpacing.x + w <= lineEnd) ImGui::SameLine();
        bool in = (desk.seats >> s) & 1;
        ImGui::PushID(100 + s);
        ImGui::PushStyleColor(ImGuiCol_CheckMark, seats_[s].color);
        if (ImGui::Checkbox(seats_[s].name.c_str(), &in)) desk.seats = in ? desk.seats | (1ull << s) : desk.seats & ~(1ull << s);
        ImGui::PopStyleColor();
        ImGui::PopID();
        right = ImGui::GetItemRectMax().x;
    }

    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    if (draggingDevice && ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()))
        ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), Col(kDeskColour), fs * 0.5f, 0, 3.0f);
    DeskDropTarget(d);
    ImGui::PopID();
}
