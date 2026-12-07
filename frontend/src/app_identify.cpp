// "Which one is that?" helpers: a test chime for speakers and big on-screen
// numbers for monitors (like Windows' Settings > Display > Identify, but also
// showing the device name and the seat that owns it).
#include "app.h"
#include "audio_probe.h"
#include "ui_common.h"

#include <cstdio>

using namespace ui;

std::vector<int> App::RenderEndpoints(int idx) const
{
    std::vector<int> out, stack{ idx };
    while (!stack.empty()) {
        const int i = stack.back();
        stack.pop_back();
        if (audio::IsRenderEndpoint(tree_.nodes[i].instanceId)) out.push_back(i);
        for (int c : tree_.nodes[i].children) stack.push_back(c);
    }
    return out;
}

const MonitorInfo* App::MonitorFor(const std::string& instanceId) const
{
    for (auto& m : monitors_)
        if (!m.instanceId.empty() && m.instanceId == instanceId) return &m;
    return nullptr;
}

void App::IdentifyMonitors(const std::string& onlyInstanceId)
{
    monitors_ = EnumerateMonitors(); // pick up layout changes since the last refresh
    identifyOnly_ = onlyInstanceId;
    identifyUntil_ = ImGui::GetTime() + 4.0;
}

void App::DrawMonitorIdentify()
{
    const double now = ImGui::GetTime();
    if (now >= identifyUntil_) return;
    const float fade = (float)std::min(1.0, (identifyUntil_ - now) / 0.5); // fade out over the last half second

    for (auto& m : monitors_) {
        if (!identifyOnly_.empty() && m.instanceId != identifyOnly_) continue;
        const int idx = m.instanceId.empty() ? -1 : tree_.Find(m.instanceId);
        const Feed f = idx >= 0 ? EffectiveFeed(idx) : Feed{};
        const ImVec4 accent = f.owner >= 0 ? seats_[f.owner].color : ImVec4(0.85f, 0.85f, 0.85f, 1.0f);

        // Each overlay becomes its own top-most, click-through OS window on that monitor.
        ImGuiWindowClass wc;
        wc.ViewportFlagsOverrideSet = ImGuiViewportFlags_NoAutoMerge | ImGuiViewportFlags_TopMost | ImGuiViewportFlags_NoTaskBarIcon |
                                      ImGuiViewportFlags_NoFocusOnAppearing | ImGuiViewportFlags_NoInputs;
        ImGui::SetNextWindowClass(&wc);
        const ImVec2 center((m.rect.left + m.rect.right) * 0.5f, (m.rect.top + m.rect.bottom) * 0.5f);
        ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fade);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(40, 24));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 4.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12.0f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(accent.x * 0.18f, accent.y * 0.18f, accent.z * 0.18f, 0.94f));
        ImGui::PushStyleColor(ImGuiCol_Border, accent);
        char id[48];
        snprintf(id, sizeof(id), "##identify%d", m.number);
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                                       ImGuiWindowFlags_AlwaysAutoResize;
        if (ImGui::Begin(id, nullptr, flags)) {
            char num[16];
            snprintf(num, sizeof(num), "%d", m.number);
            ImGui::PushFont(nullptr, 220.0f);
            ImGui::TextColored(accent, "%s", num);
            ImGui::PopFont();

            ImGui::PushFont(nullptr, 28.0f);
            ImGui::TextUnformatted(idx >= 0 ? DisplayName(idx).c_str() : "Unknown monitor");
            ImGui::PopFont();
            ImGui::TextColored(kDim, "Display %d  |  %ldx%ld%s", m.number, m.rect.right - m.rect.left, m.rect.bottom - m.rect.top,
                               m.primary ? "  |  primary" : "");
            if (!m.adapter.empty()) ImGui::TextColored(kDim, "on %s", m.adapter.c_str());
            ImGui::Spacing();
            if (f.owner >= 0) {
                ImGui::PushFont(nullptr, 24.0f);
                SeatBadge(f.inherited ? (seats_[f.owner].name + " (via hub)").c_str() : seats_[f.owner].name.c_str(), accent, true);
                if (f.mode != multiseat::SharingMode::Exclusive) {
                    ImGui::SameLine();
                    ImGui::TextColored(kDim, "%s", kModes[(int)f.mode].name);
                }
                ImGui::PopFont();
            } else {
                ImGui::TextColored(kDim, "Not assigned to a seat");
            }
        }
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(4);
    }
}

void App::DrawIdentifyControls(int idx)
{
    const DeviceNode& n = tree_.nodes[idx];
    const std::vector<int> speakers = RenderEndpoints(idx);
    const MonitorInfo* mon = n.kind == DeviceKind::Monitor ? MonitorFor(n.instanceId) : nullptr;
    if (speakers.empty() && !mon && n.kind != DeviceKind::Monitor) return;

    ImGui::SeparatorText("Identify");
    for (int e : speakers) {
        const std::string& id = tree_.nodes[e].instanceId;
        ImGui::PushID(id.c_str());
        const bool playing = audio::IsPlaying(id);
        ImGui::BeginDisabled(playing);
        if (ImGui::Button(playing ? "Playing..." : "Play test sound")) audio::PlayChime(id);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextUnformatted(tree_.nodes[e].name.c_str());
        ImGui::PopID();
    }
    if (!speakers.empty()) {
        const std::string err = audio::LastError();
        if (!err.empty()) ImGui::TextColored(kWarn, "%s", err.c_str());
    }
    if (mon) {
        if (ImGui::Button("Show number on this monitor")) IdentifyMonitors(n.instanceId);
        ImGui::SameLine();
        ImGui::TextColored(kDim, "Display %d, %ldx%ld%s", mon->number, mon->rect.right - mon->rect.left, mon->rect.bottom - mon->rect.top,
                           mon->primary ? ", primary" : "");
    } else if (n.kind == DeviceKind::Monitor) {
        ImGui::TextColored(kDim, "Not part of the desktop right now (disabled or not active).");
    }
}
