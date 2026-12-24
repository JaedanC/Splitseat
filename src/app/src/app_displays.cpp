// Displays: edit where the seats' screens appear, live. The canvas shows the console's real
// monitors in their desktop arrangement; each view (a seat on a monitor rectangle, or in a
// framed window) is drawn with a live thumbnail of the seat. Drag seats in, drag views to move
// them (across monitors too), drag edges to resize, double-click to fill the monitor,
// right-click for presets (full screen, split, grid, KVM). Every change goes straight to the
// running compositor (MultiseatCompositor) and is part of the config ([display]).
#include "app.h"
#include "app_displays.h"
#include "ui_common.h"

#include <multiseat/strings.h>
#include <multiseat/wire.h>

#include <dxgi1_4.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

using namespace ui;
using Microsoft::WRL::ComPtr;
using multiseat::DisplayLayout;
using multiseat::DisplayView;
using multiseat::ViewFit;
using multiseat::ViewState;

// ================================================================== compositor link
CompositorLink::CompositorLink() : stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
    thread_ = std::thread([this] { Run(); });
}

CompositorLink::~CompositorLink()
{
    SetEvent(stop_);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (ch_) ch_->Close();
    }
    if (thread_.joinable()) thread_.join();
    CloseHandle(stop_);
}

void CompositorLink::Run()
{
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const std::wstring name = multiseat::CompositorPipeName(session);
    while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
        DWORD err = 0;
        auto ch = multiseat::PipeChannel::Connect(name.c_str(), &err);
        if (!ch) { WaitForSingleObject(stop_, 700); continue; }
        {
            std::lock_guard<std::mutex> lock(mu_);
            ch_ = std::move(ch);
        }
        connected_ = true;
        justConnected_ = true;
        std::string msg;
        for (;;) {
            multiseat::PipeChannel* c;
            {
                std::lock_guard<std::mutex> lock(mu_);
                c = ch_.get();
            }
            if (!c || !c->Read(msg, stop_)) break;
            multiseat::Reader r(msg);
            if (r.type() == multiseat::MsgType::CompositorStatus) {
                std::vector<ViewStatus> list(r.count(256));
                for (auto& s : list) {
                    r.u32(); // index (same as position)
                    s.state = (ViewState)r.u8();
                    s.session = r.u32();
                    s.width = r.u32();
                    s.height = r.u32();
                    s.fps = r.u32() / 10.0f;
                    s.latencyAvgMs = r.u32() / 1000.0f;
                    s.latencyMaxMs = r.u32() / 1000.0f;
                    s.dropped = r.u64();
                    s.shown = r.u8() != 0;
                }
                const bool hidden = !r.atEnd() && r.u8() != 0;
                if (r.good()) { std::lock_guard<std::mutex> lock(mu_); status_ = std::move(list); viewsHidden_ = hidden; }
            } else if (r.type() == multiseat::MsgType::CompositorWindowMoved) {
                Moved m;
                m.view = (int)r.u32(); m.x = (int)r.u32(); m.y = (int)r.u32(); m.w = (int)r.u32(); m.h = (int)r.u32();
                if (r.good()) { std::lock_guard<std::mutex> lock(mu_); moved_.push_back(m); }
            }
        }
        connected_ = false;
        std::lock_guard<std::mutex> lock(mu_);
        ch_.reset();
        status_.clear();
    }
}

bool CompositorLink::Send(const std::string& msg)
{
    std::lock_guard<std::mutex> lock(mu_);
    return ch_ && ch_->Write(msg, 200);
}

std::vector<CompositorLink::ViewStatus> CompositorLink::Status()
{
    std::lock_guard<std::mutex> lock(mu_);
    return status_;
}

std::vector<CompositorLink::Moved> CompositorLink::TakeMoved()
{
    std::lock_guard<std::mutex> lock(mu_);
    return std::move(moved_);
}

// ================================================================== previews
void PreviewSet::Seat::Close()
{
    for (auto& t : ring) t.Reset();
    for (auto& m : mutex) m.Reset();
    copy.Reset();
    srv.Reset();
    staging.Reset();
    if (header) UnmapViewOfFile(header);
    if (section) CloseHandle(section);
    header = nullptr;
    section = nullptr;
    generation = 0;
    lastFrame = -1;
}

void PreviewSet::Update(ID3D11Device* device, ID3D11DeviceContext* context, const std::string* accounts, double now, double fps)
{
    ComPtr<ID3D11Device1> dev1;
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&dev1)))) return;
    LUID mine = {};
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC d;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&d)))
            mine = d.AdapterLuid;
    }
    for (int i = 0; i < multiseat::kMaxSeats * multiseat::kMaxSeatMonitors; ++i) {
        Seat& s = seats[i];
        const ULONG monitor = (ULONG)(i % multiseat::kMaxSeatMonitors);
        const std::string& account = accounts[i / multiseat::kMaxSeatMonitors];
        if (s.account != account) { s.Close(); s.account = account; s.session = 0; s.nextCheck = 0; }
        if (now >= s.nextCheck) {
            s.nextCheck = now + 2.0;
            const uint32_t session = multiseat::SessionForAccount(s.account);
            if (session != s.session) { s.Close(); s.session = session; }
            if (s.session && !s.header) {
                wchar_t name[96];
                MssfFormat(name, MssfName::Section, s.session, monitor);
                s.section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
                if (s.section) s.header = (const MSSF_HEADER*)MapViewOfFile(s.section, FILE_MAP_READ, 0, 0, sizeof(MSSF_HEADER));
                if (s.header && s.header->Magic != MSSF_MAGIC) s.Close();
            }
        }
        if (!s.header || !s.header->Generation) continue;
        s.otherAdapter = memcmp(&s.header->Adapter, &mine, sizeof(LUID)) != 0;
        const LONG gen = s.header->Generation;
        constexpr UINT kDown = 4; // other-adapter previews are read back at 1/4 size
        if (gen != s.generation) {
            for (auto& t : s.ring) t.Reset();
            for (auto& m : s.mutex) m.Reset();
            s.copy.Reset();
            s.srv.Reset();
            s.staging.Reset();
            s.generation = 0;
            ID3D11Device1* opener = dev1.Get();
            if (s.otherAdapter) {
                if (!s.xdev || memcmp(&s.xluid, &s.header->Adapter, sizeof(LUID)) != 0) {
                    s.xdev.Reset();
                    s.xctx.Reset();
                    ComPtr<IDXGIFactory4> factory;
                    ComPtr<IDXGIAdapter1> adapter;
                    ComPtr<ID3D11Device> d;
                    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(s.header->Adapter, IID_PPV_ARGS(&adapter))) ||
                        FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, &s.xctx)) ||
                        FAILED(d.As(&s.xdev)))
                        continue;
                    s.xluid = s.header->Adapter;
                }
                opener = s.xdev.Get();
            }
            bool ok = true;
            for (ULONG k = 0; k < MSSF_RING && ok; ++k) {
                wchar_t name[96];
                MssfFormat(name, MssfName::Texture, s.session, monitor, (ULONG)gen, k);
                ok = SUCCEEDED(opener->OpenSharedResourceByName(name, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&s.ring[k]))) &&
                     SUCCEEDED(s.ring[k].As(&s.mutex[k]));
            }
            if (!ok) continue;
            D3D11_TEXTURE2D_DESC d;
            s.ring[0]->GetDesc(&d);
            if (s.otherAdapter) {
                D3D11_TEXTURE2D_DESC st = d;
                st.MiscFlags = 0;
                st.BindFlags = 0;
                st.Usage = D3D11_USAGE_STAGING;
                st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(s.xdev->CreateTexture2D(&st, nullptr, &s.staging))) continue;
                d.Width = std::max(1u, d.Width / kDown);
                d.Height = std::max(1u, d.Height / kDown);
            }
            d.MiscFlags = 0;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device->CreateTexture2D(&d, nullptr, &s.copy)) || FAILED(device->CreateShaderResourceView(s.copy.Get(), nullptr, &s.srv))) continue;
            s.generation = gen;
            s.lastFrame = -1;
        }
        const LONG64 frame = s.header->FrameCount;
        const LONG latest = s.header->Latest;
        const double rate = s.otherAdapter ? std::min(fps, 10.0) : fps;
        if (frame == s.lastFrame || latest < 0 || now - s.lastCopy < 1.0 / rate) continue;
        IDXGIKeyedMutex* m = s.mutex[latest % MSSF_RING].Get();
        if (m->AcquireSync(0, 0) != S_OK) continue;
        if (!s.otherAdapter) {
            context->CopyResource(s.copy.Get(), s.ring[latest % MSSF_RING].Get());
            m->ReleaseSync(0);
        } else {
            s.xctx->CopyResource(s.staging.Get(), s.ring[latest % MSSF_RING].Get());
            m->ReleaseSync(0);
            D3D11_MAPPED_SUBRESOURCE map;
            if (FAILED(s.xctx->Map(s.staging.Get(), 0, D3D11_MAP_READ, 0, &map))) continue;
            D3D11_TEXTURE2D_DESC sd, dd;
            s.staging->GetDesc(&sd);
            s.copy->GetDesc(&dd);
            s.pixels.resize((size_t)dd.Width * dd.Height);
            for (UINT y = 0; y < dd.Height; ++y) {
                const uint32_t* row = (const uint32_t*)((const uint8_t*)map.pData + (size_t)(y * kDown) * map.RowPitch);
                for (UINT x = 0; x < dd.Width; ++x) s.pixels[(size_t)y * dd.Width + x] = row[x * kDown];
            }
            s.xctx->Unmap(s.staging.Get(), 0);
            context->UpdateSubresource(s.copy.Get(), 0, nullptr, s.pixels.data(), dd.Width * 4, 0);
        }
        s.lastFrame = frame;
        s.lastCopy = now;
    }
}

// ================================================================== layout helpers
static std::string MonitorId(const MonitorInfo& m) { return ToUpper(m.instanceId.empty() ? m.gdiName : m.instanceId); }

static const MonitorInfo* FindMonitor(const std::vector<MonitorInfo>& mons, const std::string& id)
{
    for (const auto& m : mons)
        if (MonitorId(m) == id) return &m;
    return nullptr;
}

struct FRect { float x0, y0, x1, y1; float w() const { return x1 - x0; } float h() const { return y1 - y0; } };

static FRect ToF(const RECT& r) { return { (float)r.left, (float)r.top, (float)r.right, (float)r.bottom }; }

// Desktop rectangle of a view (empty if its monitor is not connected).
static bool ViewDesktopRect(const DisplayView& v, const std::vector<MonitorInfo>& mons, FRect& out)
{
    if (v.IsWindow()) { out = { (float)v.winX, (float)v.winY, (float)(v.winX + v.winW), (float)(v.winY + v.winH) }; return true; }
    const MonitorInfo* m = FindMonitor(mons, v.monitor);
    if (!m) return false;
    const FRect r = ToF(m->rect);
    out = { r.x0 + v.x * r.w(), r.y0 + v.y * r.h(), r.x0 + (v.x + v.w) * r.w(), r.y0 + (v.y + v.h) * r.h() };
    return true;
}

// The compositor's framed window border, which a framed view's size includes (see ViewPixels).
static void WindowFrame(float& fw, float& fh)
{
    RECT frame = { 0, 0, 0, 0 };
    AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0);
    fw = (float)(frame.right - frame.left);
    fh = (float)(frame.bottom - frame.top);
}

// Give r, just resized by dragging 'handle' (1 left, 2 right, 4 top, 8 bottom edge), the aspect
// ratio a (width / height). A corner follows whichever side moved further and keeps the opposite
// corner in place; a side sets the other dimension, centred. Shrinks to stay inside bounds.
static FRect KeepAspect(const FRect& r, int handle, float a, const FRect* bounds)
{
    const bool hx = (handle & 3) != 0, hy = (handle & 12) != 0;
    float w = r.w(), h = r.h();
    if (hx && hy) { if (w / a > h) h = w / a; else w = h * a; }
    else if (hx) h = w / a;
    else if (hy) w = h * a;
    else return r;
    const float ax = (handle & 1) ? r.x1 : (handle & 2) ? r.x0 : (r.x0 + r.x1) / 2;
    const float ay = (handle & 4) ? r.y1 : (handle & 8) ? r.y0 : (r.y0 + r.y1) / 2;
    if (bounds) {
        const float maxW = (handle & 1) ? ax - bounds->x0 : (handle & 2) ? bounds->x1 - ax : 2 * std::min(ax - bounds->x0, bounds->x1 - ax);
        const float maxH = (handle & 4) ? ay - bounds->y0 : (handle & 8) ? bounds->y1 - ay : 2 * std::min(ay - bounds->y0, bounds->y1 - ay);
        const float s = std::min({ 1.0f, maxW / w, maxH / h });
        if (s > 0) { w *= s; h *= s; }
    }
    FRect o;
    o.x0 = (handle & 1) ? ax - w : (handle & 2) ? ax : ax - w / 2;
    o.y0 = (handle & 4) ? ay - h : (handle & 8) ? ay : ay - h / 2;
    o.x1 = o.x0 + w;
    o.y1 = o.y0 + h;
    return o;
}

// Shrink a fixed-resolution view around its centre to that resolution's aspect ratio, in whole
// pixels, so the seat's screen fills it with no bars (letterbox) or cropping (fill).
static void ShrinkToAspect(DisplayView& v, const std::vector<MonitorInfo>& mons)
{
    if (v.native || v.resW <= 0 || v.resH <= 0) return;
    const float a = (float)v.resW / v.resH;
    if (v.IsWindow()) {
        float fw, fh;
        WindowFrame(fw, fh);
        const float cw = v.winW - fw, ch = v.winH - fh;
        if (cw <= 0 || ch <= 0) return;
        const float nw = cw / ch > a ? roundf(ch * a) : cw, nh = cw / ch > a ? ch : roundf(cw / a);
        v.winX += (int)lroundf((cw - nw) / 2);
        v.winY += (int)lroundf((ch - nh) / 2);
        v.winW = (int)(nw + fw);
        v.winH = (int)(nh + fh);
        return;
    }
    const MonitorInfo* m = FindMonitor(mons, v.monitor);
    if (!m) return;
    const float mw = (float)(m->rect.right - m->rect.left), mh = (float)(m->rect.bottom - m->rect.top);
    const float pw = v.w * mw, ph = v.h * mh;
    if (pw <= 0 || ph <= 0) return;
    const float nw = pw / ph > a ? roundf(ph * a) : roundf(pw), nh = pw / ph > a ? roundf(ph) : roundf(pw / a);
    const float x = roundf(v.x * mw + (pw - nw) / 2), y = roundf(v.y * mh + (ph - nh) / 2);
    v.x = x / mw;
    v.y = y / mh;
    v.w = nw / mw;
    v.h = nh / mh;
}

// Turning "keep aspect" on, or choosing another resolution while it is on, reshapes the view.
static void SetKeepAspect(DisplayView& v, bool on, const std::vector<MonitorInfo>& mons)
{
    v.keepAspect = on;
    if (v.KeepsAspect()) ShrinkToAspect(v, mons);
}

void FixKvmAfterRemove(DisplayLayout& l, int removed)
{
    for (auto it = l.kvmActive.begin(); it != l.kvmActive.end();) {
        if (it->second == removed) { it = l.kvmActive.erase(it); continue; }
        if (it->second > removed) --it->second;
        ++it;
    }
}

static void MoveView(DisplayLayout& l, int from, int to)
{
    if (from == to || from < 0 || to < 0 || from >= (int)l.views.size() || to >= (int)l.views.size()) return;
    // Remember which views are active by identity, reorder, then re-point.
    std::vector<int> order(l.views.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
    DisplayView v = l.views[from];
    l.views.erase(l.views.begin() + from);
    l.views.insert(l.views.begin() + to, v);
    order.erase(order.begin() + from);
    order.insert(order.begin() + to, from);
    for (auto& [g, idx] : l.kvmActive)
        for (size_t i = 0; i < order.size(); ++i)
            if (order[i] == idx) { idx = (int)i; break; }
}

static int NextKvmGroup(const DisplayLayout& l)
{
    int g = 1;
    for (auto& v : l.views) g = std::max(g, v.kvmGroup + 1);
    return g;
}

// A menu item with a tiny drawn monitor in front of its label; the filled parts show where
// the view(s) go. kvm = draw the parts as a stack of cards (seats taking turns).
struct IconPart { float x, y, w, h; ImU32 color; };
static bool IconMenuItem(const char* label, std::initializer_list<IconPart> parts, bool kvm = false, bool selected = false)
{
    const float lh = ImGui::GetTextLineHeight();
    const float iw = lh * 1.7f, ih = lh * 0.95f;
    const float space = ImGui::CalcTextSize(" ").x;
    const std::string padded = std::string((size_t)ceilf((iw + space * 1.5f) / space), ' ') + label;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::MenuItem(padded.c_str(), nullptr, selected);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 a(at.x, at.y + (lh - ih) / 2 + 1), b(a.x + iw, a.y + ih);
    dl->AddRectFilled(a, b, IM_COL32(40, 42, 48, 255), 2);
    if (kvm) {
        int k = 0;
        for (const IconPart& p : parts) {
            const float o = (float)k++ * 2.5f;
            dl->AddRectFilled(ImVec2(a.x + 2 + o, a.y + 2 + o), ImVec2(b.x - 6 + o, b.y - 5 + o), p.color, 1);
            dl->AddRect(ImVec2(a.x + 2 + o, a.y + 2 + o), ImVec2(b.x - 6 + o, b.y - 5 + o), IM_COL32(20, 20, 24, 255), 1);
        }
    } else {
        for (const IconPart& p : parts) {
            const ImVec2 pa(a.x + 1.5f + p.x * (iw - 3), a.y + 1.5f + p.y * (ih - 3)), pb(a.x + 1.5f + (p.x + p.w) * (iw - 3) - 1, a.y + 1.5f + (p.y + p.h) * (ih - 3) - 1);
            dl->AddRectFilled(pa, pb, p.color, 1);
        }
    }
    dl->AddRect(a, b, IM_COL32(150, 155, 165, 255), 2, 0, 1.2f);
    return clicked;
}

static const char* kKvmHelp =
    "KVM group: several seats take turns in the same spot, like a KVM switch box.\n"
    "Views with the same group number (1, 2, ...) share one place on screen and only one of\n"
    "them is shown at a time; switch with the buttons at the top or Ctrl+Alt+PageDown.\n"
    "0 = not in a group: the view is always shown.";

static const char* StateText(ViewState s)
{
    switch (s) {
    case ViewState::Live: return "live";
    case ViewState::NoSignal: return "no signal";
    case ViewState::NoMonitor: return "monitor not connected";
    default: return "no session";
    }
}

// ================================================================== App: compositor plumbing
void App::LayoutChanged()
{
    multiseat::CompactSeatMonitors(layout_);
    if (!compositor_) compositor_ = std::make_unique<CompositorLink>();
    layoutSendPending_ = true;
}

void App::PollCompositor()
{
    UpdateSimulatedMonitors();
    if (!compositor_) compositor_ = std::make_unique<CompositorLink>();
    for (const auto& m : compositor_->TakeMoved()) {
        if (m.view < 0 || m.view >= (int)layout_.views.size() || !layout_.views[m.view].IsWindow()) continue;
        DisplayView& v = layout_.views[m.view];
        v.winX = m.x; v.winY = m.y; v.winW = m.w; v.winH = m.h;
    }
    if (compositor_->TakeJustConnected()) { layoutSendPending_ = true; editorSent_ = (HWND)-1; focusSent_ = -1; hiddenSent_ = -1; desksSent_.assign(1, -1); }
    SyncDeskViews();
    if (compositor_->Connected() && (ViewsHidden() ? 1 : 0) != hiddenSent_) {
        multiseat::Writer w(multiseat::MsgType::CompositorHideViews);
        w.u8(ViewsHidden() ? 1 : 0);
        if (compositor_->Send(w.data())) hiddenSent_ = ViewsHidden() ? 1 : 0;
    }
    // Shared desks: whose turn each is (its views show only then).
    if (compositor_->Connected()) {
        std::vector<int> turns(desks_.size());
        for (size_t d = 0; d < turns.size(); ++d) turns[d] = DeskTurn((int)d);
        if (turns != desksSent_) {
            multiseat::Writer w(multiseat::MsgType::CompositorDesks);
            w.u8((uint8_t)turns.size());
            for (int t : turns) w.u8((uint8_t)t);
            if (compositor_->Send(w.data())) desksSent_ = turns;
        }
    }
    // KVM: views of the seat that has the keyboard and mouse.
    if (compositor_->Connected() && Focus() != focusSent_) {
        multiseat::Writer w(multiseat::MsgType::CompositorFocus);
        w.u8((uint8_t)Focus());
        if (compositor_->Send(w.data())) focusSent_ = Focus();
    }

    // Keep the editor above the views: it is topmost while a compositor runs, and the
    // compositor stacks every view just below it, so dragging a view can never bury it.
    const HWND wantEditor = compositor_->Connected() && keepAbove_ ? hwnd_ : nullptr;
    if (compositor_->Connected() && wantEditor != editorSent_) {
        SetWindowPos(hwnd_, wantEditor ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        multiseat::Writer w(multiseat::MsgType::CompositorEditor);
        w.u64((uint64_t)(ULONG_PTR)wantEditor);
        if (compositor_->Send(w.data())) editorSent_ = wantEditor;
    } else if (!compositor_->Connected() && editorSent_ != (HWND)-1) {
        SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        editorSent_ = (HWND)-1;
    }
    const double now = ImGui::GetTime();
    if (layoutSendPending_ && compositor_->Connected() && now - layoutSentAt_ >= 1.0 / 60.0) {
        multiseat::Writer w(multiseat::MsgType::CompositorLayout);
        w.str(multiseat::SerializeDisplayLayout(layout_));
        std::string accounts;
        for (int s = 0; s < multiseat::kMaxSeats; ++s) accounts += (s ? "|" : "") + SourceAccount(s);
        w.str(accounts);
        if (compositor_->Send(w.data())) { layoutSendPending_ = false; layoutSentAt_ = now; }
    }
}

std::string App::SourceAccount(int seat) const
{
    if (seat < 0 || seat >= multiseat::kMaxSeats) return {};
    return simulate_ ? "test:" + std::to_string(seat + 1) : seats_[seat].account;
}

void App::StartCompositor()
{
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir = self;
    dir = dir.substr(0, dir.find_last_of(L'\\'));
    // --owner: the compositor closes every view by itself if this program exits or crashes.
    std::wstring cmd = L"\"" + dir + L"\\MultiseatCompositor.exe\" --owner " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    // No console window; it logs to %TEMP%\MultiseatCompositor.log.
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        layoutSendPending_ = true;
    } else {
        MessageBoxW(hwnd_, (L"Could not start " + cmd).c_str(), L"Splitseat", MB_ICONERROR);
    }
}

void App::StartTestSources()
{
    wchar_t self[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir = self;
    dir = dir.substr(0, dir.find_last_of(L'\\'));
    StopTestSources();
    for (int s = 0; s < seatCount_; ++s) {
        const int n = s + 1; // seat s is shown as test:<s+1> while simulating
        // One pattern per seat monitor, each at the size the layout gives it.
        std::vector<multiseat::SeatMonitorSpec> specs = SeatSpecs(s);
        if (specs.empty()) specs.push_back({});
        testSpecs_[s] = specs;
        std::wstring sizes;
        for (size_t k = 0; k < specs.size(); ++k)
            sizes += (k ? L"," : L"") + std::to_wstring(specs[k].width) + L"x" + std::to_wstring(specs[k].height);
        std::wstring cmd = L"\"" + dir + L"\\MultiseatTestSource.exe\" " + std::to_wstring(n) + L" " + sizes + L" " + std::to_wstring(specs[0].hz) +
                           L" --owner " + std::to_wstring(GetCurrentProcessId());
        STARTUPINFOW si = { sizeof(si) };
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            testSources_.push_back(pi.hProcess);
        } else {
            MessageBoxW(hwnd_, (L"Could not start " + cmd).c_str(), L"Splitseat", MB_ICONERROR);
            break;
        }
    }
}

bool App::ViewPixels(const DisplayView& v, int& w, int& h, int& hz) const
{
    if (v.IsWindow()) {
        RECT frame = { 0, 0, 0, 0 };
        AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0);
        w = v.winW - (frame.right - frame.left);
        h = v.winH - (frame.bottom - frame.top);
        hz = MonitorRefreshAt(monitors_, POINT{ v.winX + v.winW / 2, v.winY + v.winH / 2 });
        return w > 0 && h > 0;
    }
    const MonitorInfo* m = FindMonitor(monitors_, v.monitor);
    if (!m) return false;
    hz = m->refreshHz;
    const float mw = (float)(m->rect.right - m->rect.left), mh = (float)(m->rect.bottom - m->rect.top);
    w = (int)lroundf((v.x + v.w) * mw) - (int)lroundf(v.x * mw);
    h = (int)lroundf((v.y + v.h) * mh) - (int)lroundf(v.y * mh);
    return true;
}

std::vector<multiseat::SeatMonitorSpec> App::SeatSpecs(int seat) const
{
    return multiseat::SeatMonitorSpecs(layout_, seat, [this](const DisplayView& v, int& w, int& h, int& hz) { return ViewPixels(v, w, h, hz); });
}

// While simulating: when a seat's monitors (count or sizes) change and the layout has been
// still for 0.6 s, restart the test patterns at the new sizes, like the driver resizing.
void App::UpdateSimulatedMonitors()
{
    if (!simulate_ || testSources_.empty()) return;
    const double now = ImGui::GetTime();
    bool differs = false;
    for (int s = 0; s < seatCount_; ++s) {
        std::vector<multiseat::SeatMonitorSpec> specs = SeatSpecs(s);
        if (specs.empty()) specs.push_back({});
        if (!(specs == testWanted_[s])) { testWanted_[s] = specs; testChangedAt_ = now; }
        differs |= !(testWanted_[s] == testSpecs_[s]);
    }
    if (differs && now - testChangedAt_ >= 0.6) StartTestSources();
}

void App::StopTestSources()
{
    for (HANDLE h : testSources_) { TerminateProcess(h, 0); CloseHandle(h); }
    testSources_.clear();
}

void App::StopCompositor()
{
    if (compositor_) compositor_->Send(multiseat::Writer(multiseat::MsgType::CompositorQuit).data());
}

// ================================================================== Multiseat on/off
// On: the service applies routing and starts the seats' sessions, the compositor shows them.
// Off (also what every restart gives): seat sessions signed out, drivers in pass-through,
// views closed. Nothing is left behind: the service starts off, the compositor exits with
// this program.
bool App::IsOn() const
{
    if (service_.Connected() && service_.active >= 0) return service_.active == 1;
    return localOn_;
}

void App::TurnOn()
{
    localOn_ = true;
    // The seats as shown here (accounts, devices, screens) are what turns on.
    if (service_.Connected() && !ServiceInSync()) PushConfigToService();
    if (service_.Connected()) service_.SendActive(true);
    if (!compositor_ || !compositor_->Connected()) StartCompositor();
    if (simulate_ && testSources_.empty()) StartTestSources();
    layoutSendPending_ = true;
}

void App::TurnOff()
{
    localOn_ = false;
    if (service_.Connected() && service_.active == 1) service_.SendActive(false);
    StopCompositor();
    StopTestSources();
}

bool App::ConfirmExit()
{
    const bool serviceOn = service_.Connected() && service_.active == 1;
    if (serviceOn) {
        const int r = MessageBoxW(hwnd_,
                                  L"Splitseat is on. Closing turns it off:\n\n"
                                  L"  - every seat's screen closes,\n"
                                  L"  - seat sessions are signed out (unsaved work in them is lost),\n"
                                  L"  - keyboards, mice and monitors go back to normal.\n\n"
                                  L"Close and turn Splitseat off?",
                                  L"Splitseat", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
        if (r != IDOK) return false;
    }
    TurnOff();
    Sleep(150); // let the quit/off messages leave before the pipes close
    return true;
}

namespace {

// A large two-line button for the top bar: what it is now, and how to change it.
bool BigButton(const char* id, const std::string& title, const std::string& sub, const ImVec4& accent, const ImVec4& bg)
{
    const float fs = ImGui::GetFontSize();
    const ImVec2 ts = ImGui::CalcTextSize(title.c_str()), ss = ImGui::CalcTextSize(sub.c_str());
    const ImVec2 size(std::max(ts.x, ss.x) + fs * 1.6f, fs * 2.6f);
    const ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + size.x, a.y + size.y);
    const bool clicked = ImGui::InvisibleButton(id, size);
    const bool hovered = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float k = held ? 1.35f : hovered ? 1.2f : 1.0f;
    dl->AddRectFilled(a, b, ImGui::GetColorU32(ImVec4(std::min(1.0f, bg.x * k), std::min(1.0f, bg.y * k), std::min(1.0f, bg.z * k), 1)), fs * 0.4f);
    dl->AddRect(a, b, ImGui::GetColorU32(accent), fs * 0.4f, 0, 1.5f);
    dl->AddText(ImVec2(a.x + fs * 0.8f, a.y + fs * 0.3f), IM_COL32_WHITE, title.c_str());
    dl->AddText(ImVec2(a.x + fs * 0.8f, a.y + fs * 1.35f), ImGui::GetColorU32(kDim), sub.c_str());
    return clicked;
}

} // namespace

void App::DrawPowerSwitch()
{
    const bool on = IsOn();
    const bool service = service_.Connected();
    const ImVec4 c = on ? ImVec4(0.55f, 0.22f, 0.20f, 1) : ImVec4(0.20f, 0.58f, 0.30f, 1);
    ImGui::PushStyleColor(ImGuiCol_Button, c);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(c.x + 0.08f, c.y + 0.08f, c.z + 0.08f, 1));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(c.x + 0.15f, c.y + 0.15f, c.z + 0.15f, 1));
    int seats = 0;
    for (int i = 1; i < seatCount_; ++i) seats += seats_[i].enabled;
    char label[64];
    if (on) snprintf(label, sizeof(label), "Stop seats");
    else if (seats == 1) snprintf(label, sizeof(label), "Start 1 seat");
    else snprintf(label, sizeof(label), "Start %d seats", seats);
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f);
    const bool clicked = ImGui::Button(label, ImVec2(ImGui::GetFontSize() * 7.5f, ImGui::GetFontSize() * 2.6f / 1.2f));
    ImGui::PopFont();
    if (clicked) {
        if (on) confirmOff_ = true;
        else TurnOn();
    }
    ImGui::PopStyleColor(3);
    if (ImGui::BeginItemTooltip()) {
        ImGui::TextUnformatted(on ? "Splitseat is on. Click to turn it off." : "Splitseat is off: this is a normal PC. Click to turn it on.");
        ImGui::Separator();
        ImGui::TextUnformatted("On:  seats sign in and their screens appear where the Displays layout puts them;\n"
                               "     their keyboards and mice go to them.");
        ImGui::TextUnformatted("Off: seat sessions are signed out, every seat screen closes, keyboards, mice\n"
                               "     and monitors are back to normal. Restarting the PC or closing this program\n"
                               "     always ends up here: nothing stays switched on.");
        if (!service) ImGui::TextColored(kWarn, "The Splitseat service is not running: on/off only starts and stops the\ncompositor (and simulated seats).");
        ImGui::EndTooltip();
    }
    if (confirmOff_) { ImGui::OpenPopup("Turn Splitseat off?"); confirmOff_ = false; }
    if (ImGui::BeginPopupModal("Turn Splitseat off?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Every seat's screen closes, seat sessions are signed out (unsaved work in them\n"
                               "is lost) and keyboards, mice and monitors go back to normal.");
        if (ImGui::Button("Turn off")) { TurnOff(); ImGui::CloseCurrentPopup(); }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

int App::Focus() const
{
    return service_.Connected() && service_.active == 1 ? service_.focus : 0;
}

std::string App::FocusName(int focus) const
{
    if (focus == multiseat::kFocusAllDesktop) return "All to the " + seats_[0].name;
    if (focus > 0 && focus < multiseat::kMaxSeats) return "All to " + seats_[focus].name;
    return "Each to its own seat";
}

void App::DrawFocusSwitch()
{
    if (!service_.Connected() || service_.active != 1) return;
    const auto& cycle = service_.focusSeats;
    const int focus = service_.focus;
    const ImVec4 c = focus == multiseat::kFocusAssigned ? ImVec4(0.5f, 0.52f, 0.58f, 1)
                     : focus == multiseat::kFocusAllDesktop ? seats_[0].color
                                                            : seats_[std::clamp(focus, 0, multiseat::kMaxSeats - 1)].color;
    if (BigButton("##focus", "Keyboards and mice: " + FocusName(focus), hotkeyNext_ + " or click: the next step",
                  c, ImVec4(0.13f + c.x * 0.12f, 0.14f + c.y * 0.12f, 0.17f + c.z * 0.12f, 1)))
        service_.SendFocus(-1);
    if (ImGui::BeginPopupContextItem("##focusmenu")) {
        for (int f : cycle)
            if (ImGui::MenuItem(FocusName(f).c_str(), nullptr, f == focus)) service_.SendFocus(f);
        ImGui::EndPopup();
    }
    if (ImGui::BeginItemTooltip()) {
        ImGui::TextUnformatted("Normally each keyboard and mouse types into the seat it is assigned to; unassigned ones (and the\n"
                               "Desktop's) type into the Desktop. A seat that lost its own keyboard or mouse can borrow them all:");
        ImGui::Text("%s on any keyboard moves to the next step:", hotkeyNext_.c_str());
        for (int f : cycle) ImGui::BulletText("%s%s", FocusName(f).c_str(), f == focus ? "  (now)" : "");
        if (cycle.size() <= 2) ImGui::TextColored(kWarn, "No seat can borrow them yet: a seat needs to be signed in by Splitseat first.");
        ImGui::Text("%s hides the seat screens and sends everything to the Desktop.", hotkeyViews_.c_str());
        ImGui::TextColored(kDim, "Click for the next step, right-click to pick one.");
        ImGui::EndTooltip();
    }
}

bool App::ViewsHidden() const
{
    if (service_.Connected() && service_.active == 1) return service_.viewsHidden;
    return localHidden_;
}

void App::ToggleViews()
{
    if (service_.Connected() && service_.active == 1) service_.SendViewsHidden(-1);
    else localHidden_ = !localHidden_;
}

// Fallback for keyboards the input filter does not see (Multiseat off, or a keyboard it could
// not attach to): the filter swallows the shortcut on every keyboard it is on.
constexpr int kHotkeyIdViews = 0xB001, kHotkeyIdNext = 0xB002;

void App::UpdateHotkeys()
{
    if (!hwnd_ || (registeredViews_ == hotkeyViews_ && registeredNext_ == hotkeyNext_)) return;
    UnregisterHotKey(hwnd_, kHotkeyIdViews);
    UnregisterHotKey(hwnd_, kHotkeyIdNext);
    auto reg = [&](int id, const std::string& text) {
        multiseat::Hotkey h;
        if (!multiseat::ParseHotkey(text, h)) return;
        UINT mods = MOD_NOREPEAT;
        if (h.mods & multiseat::kHotkeyCtrl) mods |= MOD_CONTROL;
        if (h.mods & multiseat::kHotkeyAlt) mods |= MOD_ALT;
        if (h.mods & multiseat::kHotkeyShift) mods |= MOD_SHIFT;
        if (h.mods & multiseat::kHotkeyWin) mods |= MOD_WIN;
        RegisterHotKey(hwnd_, id, mods, h.key->vk); // taken by another program: the filter still catches it
    };
    reg(kHotkeyIdViews, hotkeyViews_);
    reg(kHotkeyIdNext, hotkeyNext_);
    registeredViews_ = hotkeyViews_;
    registeredNext_ = hotkeyNext_;
}

void App::OnHotkey(int id)
{
    if (id == kHotkeyIdViews) ToggleViews();
    else if (id == kHotkeyIdNext && service_.Connected() && service_.active == 1) service_.SendFocus(-1);
}

void App::DrawScreensSwitch()
{
    if (!IsOn()) return;
    const bool hidden = ViewsHidden();
    if (BigButton("##screens", hidden ? "Seat screens: HIDDEN" : "Seat screens: shown",
                  hotkeyViews_ + " or click: " + (hidden ? "show them" : "hide them"),
                  hidden ? kWarn : ImVec4(0.45f, 0.48f, 0.55f, 1), hidden ? ImVec4(0.42f, 0.30f, 0.06f, 1) : ImVec4(0.15f, 0.16f, 0.19f, 1)))
        ToggleViews();
    if (ImGui::BeginItemTooltip()) {
        if (hidden) {
            ImGui::TextUnformatted("The seat screens are hidden: you are looking at the Desktop, and every keyboard and\n"
                                   "mouse types here (the seats' own ones too). The seats keep running.");
            ImGui::Text("Click, or press %s on any keyboard, to show them again.", hotkeyViews_.c_str());
        } else {
            ImGui::TextUnformatted("The seat screens are shown where the Displays layout puts them, and each seat's\n"
                                   "keyboard and mouse type into it.");
            ImGui::Text("Click, or press %s on any keyboard, to hide them and use the Desktop.", hotkeyViews_.c_str());
        }
        ImGui::TextColored(kDim, "Change the shortcut: Options > Shortcuts...");
        ImGui::EndTooltip();
    }
}

// A short notice in the corner of this window when the screens are hidden or shown again (the
// on-screen notice does the same above everything else).
void App::DrawViewsToast()
{
    const double now = ImGui::GetTime();
    const int hidden = IsOn() ? (ViewsHidden() ? 1 : 0) : -1;
    if (hidden != toastHidden_) {
        if (toastHidden_ >= 0 && hidden >= 0) toastAt_ = now; // a change while on (not turning on/off)
        else if (toastHidden_ < 0 && hidden == 1) toastAt_ = now;
        toastHidden_ = hidden;
    }
    const double age = now - toastAt_;
    if (hidden < 0 || age > 5.0) return;
    const float alpha = (float)std::clamp((5.0 - age) / 0.6, 0.0, 1.0);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float pad = ImGui::GetFontSize();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - pad, vp->WorkPos.y + vp->WorkSize.y - pad), ImGuiCond_Always, ImVec2(1, 1));
    ImGui::SetNextWindowBgAlpha(0.92f * alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad * 0.8f));
    if (ImGui::Begin("##viewstoast", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking)) {
        if (hidden) {
            ImGui::TextColored(kWarn, "Seat screens hidden");
            ImGui::TextUnformatted("You're on the Desktop: every keyboard and mouse types here.");
            ImGui::Text("%s (or the menu bar button) shows them again.", hotkeyViews_.c_str());
        } else {
            ImGui::TextColored(kGood, "Seat screens shown");
            ImGui::Text("Each seat types into its own screen again. %s goes back to the Desktop.", hotkeyViews_.c_str());
        }
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

// Notices on the seat screens: after a KVM switch, when the screens come back (the input moved
// back to the seats), and when Multiseat starts (the reminder: a split-screen setup may give
// nobody the Desktop, so the players need to know the shortcuts).
void App::UpdateViewNotices(double now)
{
    const bool on = IsOn() && service_.Connected() && compositor_ && compositor_->Connected();
    if (!on) {
        if (noticeFocus_ != -2) viewNotices_.Clear();
        noticeFocus_ = -2;
        noticeHidden_ = -1;
        noticeUntil_ = 0;
        noticeDeskTurns_.clear();
        deskNotices_.clear();
        return;
    }
    const int focus = service_.focus, hidden = ViewsHidden() ? 1 : 0;
    auto start = [&](double seconds) { noticeLength_ = seconds; noticeUntil_ = now + seconds; };
    if (noticeFocus_ == -2) {
        if (viewHints_ && !hidden) start(8.0);
    } else if (focus != noticeFocus_ || (!hidden && noticeHidden_ == 1)) {
        start(4.0);
    }
    if (focus != noticeFocus_) noticeFocusAt_ = now;
    noticeFocus_ = focus;
    noticeHidden_ = hidden;

    // Shared desks: a turn that moved (not the first look) shows on the two seats' screens.
    std::vector<int> turns(desks_.size());
    for (size_t d = 0; d < turns.size(); ++d) turns[d] = DeskTurn((int)d);
    if (noticeDeskTurns_.size() == turns.size())
        for (size_t d = 0; d < turns.size(); ++d)
            // Not when the keyboards and mice moved (a desk follows "all to one seat"): that notice says it.
            if (turns[d] != noticeDeskTurns_[d] && now - noticeFocusAt_ > 1.0) {
                std::erase_if(deskNotices_, [&](const DeskNotice& n) { return n.desk == (int)d; });
                deskNotices_.push_back({ (int)d, noticeDeskTurns_[d], turns[d], now + 4.0 });
            }
    noticeDeskTurns_ = turns;
    std::erase_if(deskNotices_, [&](const DeskNotice& n) { return now >= n.until || n.desk >= (int)desks_.size(); });

    std::vector<ViewNotices::Item> items;
    if (hidden) { viewNotices_.Clear(); return; }
    const auto status = compositor_->Status();
    auto colour = [](const ImVec4& c) { return RGB((int)(c.x * 255), (int)(c.y * 255), (int)(c.z * 255)); };
    if (now < noticeUntil_) AddFocusNotices(items, now);
    for (const DeskNotice& n : deskNotices_) {
        const multiseat::DeskConfig& desk = desks_[n.desk];
        const float alpha = (float)std::clamp((n.until - now) / 0.6, 0.0, 1.0);
        // The seat after this one, for the shortcut line.
        int next = n.to;
        for (int k = 1; k <= multiseat::kMaxSeats; ++k) {
            const int s = (n.to + k) % multiseat::kMaxSeats;
            if (s < seatCount_ && ((desk.seats >> s) & 1)) { next = s; break; }
        }
        auto who = [&](int s) { return (s == 0 ? "the " : "") + seats_[s].name; }; // "the Desktop", "Seat 2"
        const std::wstring body = Wide("Its keyboard and mouse type into " + who(n.to) + " now.\n" + hotkeyDesk_ +
                                       " on the desk's keyboard:  " + who(next) + "'s turn");
        auto add = [&](const RECT& rc, int seat) {
            ViewNotices::Item item;
            item.view = rc;
            item.title = Wide(seat == n.to ? desk.name + ": your turn (" + seats_[n.to].name + ")"
                                           : desk.name + ": moved to " + who(n.to));
            item.body = body;
            item.dot = colour(seats_[n.to].color);
            item.alpha = alpha;
            items.push_back(std::move(item));
        };
        for (size_t i = 0; i < layout_.views.size() && i < status.size(); ++i) {
            const DisplayView& v = layout_.views[i];
            FRect r;
            if (!status[i].shown || v.seat <= 0 || v.seat >= seatCount_ || (v.seat != n.from && v.seat != n.to) ||
                !ViewDesktopRect(v, monitors_, r))
                continue;
            add({ (LONG)r.x0, (LONG)r.y0, (LONG)r.x1, (LONG)r.y1 }, v.seat);
        }
        if (n.to == 0) // the Desktop's turn: its screen shows the Desktop again
            if (const MonitorInfo* m = FindMonitor(monitors_, desk.monitor)) add(m->rect, 0);
    }
    viewNotices_.Set(items, 1.0f, now);
}

// The KVM notice on every shown seat screen: where all the keyboards and mice go now.
void App::AddFocusNotices(std::vector<ViewNotices::Item>& items, double now)
{
    const int focus = service_.focus;
    const auto& cycle = service_.focusSeats;
    const auto at = std::find(cycle.begin(), cycle.end(), focus);
    const int next = cycle.empty() ? multiseat::kFocusAssigned : cycle[at == cycle.end() ? 0 : (size_t)(at - cycle.begin() + 1) % cycle.size()];
    auto colour = [](const ImVec4& c) { return RGB((int)(c.x * 255), (int)(c.y * 255), (int)(c.z * 255)); };
    const float alpha = (float)std::clamp((noticeUntil_ - now) / 0.6, 0.0, 1.0);
    const std::wstring body = Wide(hotkeyNext_ + ":  " + FocusName(next) + "\n" + hotkeyViews_ + ":  hide the seat screens, everything to the " + seats_[0].name);
    const auto status = compositor_->Status();
    for (size_t i = 0; i < layout_.views.size() && i < status.size(); ++i) {
        const DisplayView& v = layout_.views[i];
        FRect r;
        if (!status[i].shown || v.seat <= 0 || v.seat >= multiseat::kMaxSeats || !ViewDesktopRect(v, monitors_, r)) continue;
        ViewNotices::Item item;
        item.view = { (LONG)r.x0, (LONG)r.y0, (LONG)r.x1, (LONG)r.y1 };
        std::string title;
        if (focus == multiseat::kFocusAllDesktop) {
            title = "All keyboards and mice: the " + seats_[0].name;
            item.dot = colour(seats_[0].color);
        } else if (focus > 0 && focus < multiseat::kMaxSeats) {
            title = focus == v.seat ? "All keyboards and mice: here (" + seats_[focus].name + ")" : "All keyboards and mice: " + seats_[focus].name;
            item.dot = colour(seats_[focus].color);
        } else {
            title = seats_[v.seat].name + ": its own keyboard and mouse";
            item.dot = colour(seats_[v.seat].color);
        }
        item.title = Wide(title);
        item.body = body;
        item.alpha = alpha;
        items.push_back(std::move(item));
    }
}

void App::DrawShortcutsPopup()
{
    if (openShortcuts_) { ImGui::OpenPopup("Shortcuts"); openShortcuts_ = false; capturing_ = -1; captureError_.clear(); }
    if (!ImGui::BeginPopupModal("Shortcuts", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextUnformatted("These work on every keyboard Splitseat filters, whichever seat it types into,");
    ImGui::TextUnformatted("and on this PC's other keyboards while this window runs.");
    ImGui::Spacing();
    struct Row { const char* what; const char* help; std::string* value; const char* def; };
    constexpr int kRows = 3;
    Row rows[kRows] = {
        { "Show / hide the seat screens", "Hidden: you see the Desktop and every keyboard and mouse types into it.", &hotkeyViews_, multiseat::kDefaultHotkeyViews },
        { "All keyboards + mice: next step", "Each to its own seat > all to Seat 1 > all to Seat 2 ... > all to the Desktop > ...", &hotkeyNext_, multiseat::kDefaultHotkeyNext },
        { "Shared desk: next seat (KVM)", "On a shared desk's own keyboard, while each keyboard and mouse goes to its own seat.", &hotkeyDesk_, multiseat::kDefaultHotkeyDesk },
    };
    if (ImGui::BeginTable("keys", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
        for (int i = 0; i < kRows; ++i) {
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(rows[i].what);
            ImGui::TextColored(kDim, "%s", rows[i].help);
            ImGui::TableNextColumn();
            if (capturing_ == i) ImGui::TextColored(kWarn, "Press the new shortcut...");
            else ImGui::TextUnformatted(rows[i].value->c_str());
            ImGui::TableNextColumn();
            if (ImGui::Button(capturing_ == i ? "Cancel" : "Change")) { capturing_ = capturing_ == i ? -1 : i; captureError_.clear(); }
            ImGui::SameLine();
            ImGui::BeginDisabled(*rows[i].value == rows[i].def);
            if (ImGui::Button("Default")) *rows[i].value = rows[i].def;
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    // Record: the first listed key that goes down, with the modifiers held at that moment.
    static std::vector<char> wasDown;
    static int wasCapturing = -1;
    if (capturing_ < 0) wasCapturing = -1;
    if (capturing_ >= 0) {
        size_t n = 0;
        const multiseat::HotkeyKey* keys = multiseat::HotkeyKeys(n);
        if (wasCapturing != capturing_ || wasDown.size() != n) { // keys already down when recording starts do not count
            wasDown.assign(n, 0);
            for (size_t k = 0; k < n; ++k) wasDown[k] = (GetAsyncKeyState(keys[k].vk) & 0x8000) != 0;
        }
        wasCapturing = capturing_;
        for (size_t k = 0; k < n; ++k) {
            const bool down = (GetAsyncKeyState(keys[k].vk) & 0x8000) != 0;
            const bool pressed = down && !wasDown[k];
            wasDown[k] = down;
            if (!pressed) continue;
            multiseat::Hotkey h;
            h.key = &keys[k];
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) h.mods |= multiseat::kHotkeyCtrl;
            if (GetAsyncKeyState(VK_MENU) & 0x8000) h.mods |= multiseat::kHotkeyAlt;
            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) h.mods |= multiseat::kHotkeyShift;
            if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) h.mods |= multiseat::kHotkeyWin;
            const std::string problem = multiseat::HotkeyProblem(h);
            const std::string text = multiseat::FormatHotkey(h);
            std::string taken;
            for (int r = 0; r < kRows; ++r)
                if (r != capturing_ && *rows[r].value == text) taken = rows[r].what;
            if (!problem.empty()) captureError_ = text + ": " + problem + ".";
            else if (!taken.empty()) captureError_ = text + " is already \"" + taken + "\".";
            else { *rows[capturing_].value = text; capturing_ = -1; captureError_.clear(); }
            break;
        }
    }
    if (!captureError_.empty()) ImGui::TextColored(kBad, "%s", captureError_.c_str());
    ImGui::TextColored(kDim, "Saved with the config; Splitseat uses them as soon as the config is applied (switching on applies it).");
    ImGui::Checkbox("Show a small \"seat screens hidden\" notice at the top of the screen while they are hidden", &notice_.enabled);
    ImGui::Checkbox("Remind the players of these shortcuts on their screens when Splitseat starts", &viewHints_);
    ImGui::TextColored(kDim, "A KVM switch, and the screens coming back, always show a short notice on every seat screen;\n"
                             "a shared desk's switch shows one on the screens of the seats it moved between.");
    if (ImGui::Button("Close")) { capturing_ = -1; ImGui::CloseCurrentPopup(); }
    ImGui::EndPopup();
}

void App::SetKvm(int group, int view)
{
    if (group <= 0) return;
    if (view < 0) { // next
        const int cur = multiseat::ActiveKvmView(layout_, group);
        for (size_t k = 1; k <= layout_.views.size(); ++k) {
            const size_t i = (size_t)(cur + (int)k) % layout_.views.size();
            if (layout_.views[i].kvmGroup == group) { view = (int)i; break; }
        }
    }
    if (view < 0) return;
    layout_.kvmActive[group] = view;
    LayoutChanged();
}

void App::UpdatePreviews()
{
    if (!livePreview_ || !d3dDevice_) return;
    if (!previews_) previews_ = std::make_unique<PreviewSet>();
    std::string accounts[multiseat::kMaxSeats];
    for (int s = 0; s < multiseat::kMaxSeats; ++s) accounts[s] = s < seatCount_ ? SourceAccount(s) : std::string();
    previews_->Update(d3dDevice_, d3dContext_, accounts, ImGui::GetTime(), 30.0);
}

ID3D11ShaderResourceView* App::PreviewFor(int seat, int seatMonitor, float* aspect)
{
    if (!livePreview_ || !previews_ || seat < 0 || seat >= multiseat::kMaxSeats) return nullptr;
    PreviewSet::Seat& s = previews_->seats[seat * multiseat::kMaxSeatMonitors + std::clamp(seatMonitor, 0, multiseat::kMaxSeatMonitors - 1)];
    if (!s.srv || s.lastFrame < 0 || !s.header) return nullptr;
    if (aspect) *aspect = s.header->Height ? (float)s.header->Width / (float)s.header->Height : 16.0f / 9.0f;
    return s.srv.Get();
}

// ================================================================== the window
void App::DrawDisplays()
{
    if (!ImGui::Begin("Displays")) { ImGui::End(); return; }
    RefreshMonitorsThrottled();
    UpdatePreviews();
    DrawDisplayToolbar();
    // Tall enough for the whole view editor (13 rows) or the views table, whichever needs more,
    // leaving the canvas at least 160 px.
    // The monitors take what the settings below leave (the views list sits beside the settings).
    const float editorH = ImGui::GetFrameHeightWithSpacing() * 13 + ImGui::GetTextLineHeightWithSpacing() + ImGui::GetStyle().WindowPadding.y * 2;
    const float tableH = std::max(0.0f, std::min(ImGui::GetContentRegionAvail().y - 160.0f, editorH));
    if (ImGui::BeginChild("##canvas", ImVec2(0, std::max(160.0f, ImGui::GetContentRegionAvail().y - tableH)), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse))
        DrawDisplayCanvas();
    ImGui::EndChild();

    // ---- the selected view's settings, and every view beside them
    ImGui::BeginChild("##edit", ImVec2(ImGui::GetContentRegionAvail().x * 0.45f, 0), ImGuiChildFlags_Borders);
    if (selectedView_ >= 0 && selectedView_ < (int)layout_.views.size()) {
        DisplayView& v = layout_.views[selectedView_];
        bool changed = false;
        ImGui::Text("View %d", selectedView_ + 1);
        ImGui::SetNextItemWidth(-90);
        if (ImGui::BeginCombo("Seat", v.seat < seatCount_ ? seats_[v.seat].name.c_str() : "?")) {
            for (int s = 0; s < seatCount_; ++s)
                if (ImGui::Selectable(seats_[s].name.c_str(), v.seat == s)) { v.seat = s; changed = true; }
            ImGui::EndCombo();
        }
        const MonitorInfo* cur = FindMonitor(monitors_, v.monitor);
        char where[96];
        if (v.IsWindow()) snprintf(where, sizeof(where), "Framed window");
        else if (cur) snprintf(where, sizeof(where), "Monitor %d (%ldx%ld)", cur->number, cur->rect.right - cur->rect.left, cur->rect.bottom - cur->rect.top);
        else snprintf(where, sizeof(where), "Missing monitor");
        ImGui::SetNextItemWidth(-90);
        if (ImGui::BeginCombo("Where", where)) {
            for (const auto& m : monitors_) {
                char label[96];
                snprintf(label, sizeof(label), "Monitor %d (%ldx%ld)%s", m.number, m.rect.right - m.rect.left, m.rect.bottom - m.rect.top, m.primary ? ", primary" : "");
                if (ImGui::Selectable(label, !v.IsWindow() && MonitorId(m) == v.monitor)) { v.monitor = MonitorId(m); changed = true; }
            }
            if (ImGui::Selectable("Framed window", v.IsWindow())) {
                FRect r;
                if (ViewDesktopRect(v, monitors_, r)) { v.winX = (int)r.x0; v.winY = (int)r.y0; v.winW = std::max(320, (int)r.w() / 2); v.winH = std::max(180, (int)r.h() / 2); }
                v.monitor.clear();
                changed = true;
            }
            ImGui::EndCombo();
        }
        static const char* kFitNames[] = { "Letterbox (keep aspect, bars)", "Stretch", "Fill (keep aspect, crop)" };
        int fit = (int)v.fit;
        ImGui::SetNextItemWidth(-90);
        if (ImGui::Combo("Fit", &fit, kFitNames, 3)) { v.fit = (ViewFit)fit; changed = true; }
        if (!v.native) {
            bool keep = v.keepAspect;
            char keepLabel[64];
            snprintf(keepLabel, sizeof(keepLabel), "Keep %dx%d's aspect ratio", v.resW, v.resH);
            if (ImGui::Checkbox(keepLabel, &keep)) { SetKeepAspect(v, keep, monitors_); changed = true; }
            ImGui::SetItemTooltip("Shrinks the view to the seat screen's shape and keeps it while you resize,\n"
                                  "so it is filled exactly. Hold Shift while resizing any view for the same.");
        }
        {
            const int count = multiseat::SeatMonitorCount(layout_, v.seat);
            char curMon[48];
            snprintf(curMon, sizeof(curMon), "Seat monitor %d%s", v.seatMonitor + 1, v.seatMonitor == 0 ? " (primary)" : "");
            ImGui::SetNextItemWidth(-90);
            if (ImGui::BeginCombo("Shows", curMon)) {
                for (int k = 0; k < count; ++k) {
                    char label[48];
                    snprintf(label, sizeof(label), "Seat monitor %d%s", k + 1, k == 0 ? " (primary)" : "");
                    if (ImGui::Selectable(label, v.seatMonitor == k)) { v.seatMonitor = k; changed = true; }
                }
                if (count < multiseat::kMaxSeatMonitors && ImGui::Selectable("A new monitor (extends the seat's desktop)")) { v.seatMonitor = count; changed = true; }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Each seat monitor is a separate screen of the seat (its desktop extends across them).\n"
                                  "Views showing the same seat monitor mirror it.");
            int pw = 0, ph = 0, monitorHz = 60;
            const bool placed = ViewPixels(v, pw, ph, monitorHz);
            char res[64];
            if (v.native && placed) {
                const auto r = multiseat::RoundSeatMonitor(pw, ph);
                snprintf(res, sizeof(res), "Native (%dx%d)", r.width, r.height);
            } else if (v.native) {
                snprintf(res, sizeof(res), "Native");
            } else {
                snprintf(res, sizeof(res), "%dx%d", v.resW, v.resH);
            }
            ImGui::SetNextItemWidth(-90);
            if (ImGui::BeginCombo("Resolution", res)) {
                if (ImGui::Selectable("Native: follows this view's size", v.native)) { v.native = true; changed = true; }
                static const int kRes[][2] = { { 1280, 720 }, { 1600, 900 }, { 1920, 1080 }, { 2560, 1440 }, { 3440, 1440 }, { 3840, 2160 } };
                for (const auto& r : kRes) {
                    char label[32];
                    snprintf(label, sizeof(label), "%d x %d", r[0], r[1]);
                    if (ImGui::Selectable(label, !v.native && v.resW == r[0] && v.resH == r[1])) { v.native = false; v.resW = r[0]; v.resH = r[1]; SetKeepAspect(v, v.keepAspect, monitors_); changed = true; }
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Native: the seat monitor is exactly as big as this view, so nothing is scaled\n"
                                  "(it changes when you resize the view, once you stop dragging).\n"
                                  "A fixed resolution is scaled to fit the view (see Fit).");
            if (!v.native) {
                // 1:1: size the view to exactly the fixed resolution, so nothing is scaled.
                const bool exact = placed && pw == v.resW && ph == v.resH;
                const MonitorInfo* on = v.IsWindow() ? nullptr : FindMonitor(monitors_, v.monitor);
                const long mw = on ? on->rect.right - on->rect.left : 0, mh = on ? on->rect.bottom - on->rect.top : 0;
                const bool fits = v.IsWindow() || (on && v.resW <= mw && v.resH <= mh);
                char label[80];
                if (exact) snprintf(label, sizeof(label), "1:1 pixels (%dx%d)", v.resW, v.resH);
                else snprintf(label, sizeof(label), "Size the view to %dx%d (1:1 pixels)", v.resW, v.resH);
                ImGui::BeginDisabled(exact || !fits);
                if (ImGui::Button(label)) {
                    if (v.IsWindow()) {
                        RECT frame = { 0, 0, 0, 0 }; // the compositor's framed window (see ViewPixels)
                        AdjustWindowRectEx(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0);
                        v.winW = v.resW + (frame.right - frame.left);
                        v.winH = v.resH + (frame.bottom - frame.top);
                    } else {
                        // Keep the centre; whole pixels, so the compositor's rounding gives exactly resW x resH.
                        const long cx = lroundf((v.x + v.w / 2) * mw), cy = lroundf((v.y + v.h / 2) * mh);
                        const long px = std::clamp<long>(cx - v.resW / 2, 0, mw - v.resW), py = std::clamp<long>(cy - v.resH / 2, 0, mh - v.resH);
                        v.x = (float)px / mw;
                        v.y = (float)py / mh;
                        v.w = (float)v.resW / mw;
                        v.h = (float)v.resH / mh;
                    }
                    changed = true;
                }
                ImGui::EndDisabled();
                if (!fits) ImGui::SetItemTooltip("%dx%d is bigger than this monitor: it can only be shown scaled down.", v.resW, v.resH);
                else if (!exact) ImGui::SetItemTooltip("The view is %dx%d now, so the seat's %dx%d screen is scaled.", pw, ph, v.resW, v.resH);
            }
            char hzText[48];
            if (v.hz > 0) snprintf(hzText, sizeof(hzText), "%d Hz", v.hz);
            else snprintf(hzText, sizeof(hzText), "Match the monitor (%d Hz)", std::clamp(monitorHz, multiseat::kMinSeatHz, multiseat::kMaxSeatHz));
            ImGui::SetNextItemWidth(-90);
            if (ImGui::BeginCombo("Refresh rate", hzText)) {
                char label[48];
                snprintf(label, sizeof(label), "Match the monitor (%d Hz)", std::clamp(monitorHz, multiseat::kMinSeatHz, multiseat::kMaxSeatHz));
                if (ImGui::Selectable(label, v.hz == 0)) { v.hz = 0; changed = true; }
                static const int kHz[] = { 30, 60, 75, 100, 120, 144, 165, 180, 200, 240 };
                for (int hz : kHz) {
                    snprintf(label, sizeof(label), "%d Hz", hz);
                    if (ImGui::Selectable(label, v.hz == hz)) { v.hz = hz; changed = true; }
                }
                ImGui::Separator();
                int custom = v.hz > 0 ? v.hz : std::clamp(monitorHz, multiseat::kMinSeatHz, multiseat::kMaxSeatHz);
                ImGui::SetNextItemWidth(120);
                if (ImGui::InputInt("Other (Hz)", &custom, 1, 10, ImGuiInputTextFlags_EnterReturnsTrue)) {
                    v.hz = std::clamp(custom, multiseat::kMinSeatHz, multiseat::kMaxSeatHz);
                    changed = true;
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("How many frames a second the seat's screen runs at (%d to %d Hz).\n"
                                  "Match the monitor: the refresh rate of the physical monitor this view is on,\n"
                                  "so a 240 Hz monitor shows the seat at 240 Hz. Games in the seat see it as\n"
                                  "their monitor's refresh rate.", multiseat::kMinSeatHz, multiseat::kMaxSeatHz);
        }
        if (!v.IsWindow()) {
            float rect[4] = { v.x * 100, v.y * 100, v.w * 100, v.h * 100 };
            ImGui::SetNextItemWidth(-90);
            if (ImGui::DragFloat4("x y w h %", rect, 0.25f, 0, 100, "%.1f")) {
                v.w = std::clamp(rect[2] / 100, 0.02f, 1.0f); v.h = std::clamp(rect[3] / 100, 0.02f, 1.0f);
                v.x = std::clamp(rect[0] / 100, 0.0f, 1 - v.w); v.y = std::clamp(rect[1] / 100, 0.0f, 1 - v.h);
                changed = true;
            }
        } else {
            int r[4] = { v.winX, v.winY, v.winW, v.winH };
            ImGui::SetNextItemWidth(-90);
            if (ImGui::DragInt4("x y w h px", r, 1.0f)) { v.winX = r[0]; v.winY = r[1]; v.winW = std::max(64, r[2]); v.winH = std::max(36, r[3]); changed = true; }
        }
        ImGui::SetNextItemWidth(-90);
        if (ImGui::Checkbox("Only while this seat has the keyboard and mouse", &v.focusOnly)) changed = true;
        ImGui::SetItemTooltip("On: this screen appears when Ctrl+Alt+PageDown gives this seat the PC's own keyboard and\n"
                              "mouse, and disappears when they move on (for a seat that shares your screen and keyboard).\n"
                              "Off: always shown (a seat with its own monitor, keyboard and mouse).");
        ImGui::SetNextItemWidth(-90);
        if (ImGui::InputInt("KVM group", &v.kvmGroup)) { v.kvmGroup = std::clamp(v.kvmGroup, 0, 16); changed = true; }
        ImGui::SetItemTooltip("%s", kKvmHelp);
        if (v.kvmGroup) {
            const bool shown = multiseat::ActiveKvmView(layout_, v.kvmGroup) == selectedView_;
            ImGui::BeginDisabled(shown);
            if (ImGui::Button(shown ? "Shown in its KVM group" : "Show this one in its KVM group")) SetKvm(v.kvmGroup, selectedView_);
            ImGui::EndDisabled();
        }
        if (ImGui::Button("To front")) { MoveView(layout_, selectedView_, (int)layout_.views.size() - 1); selectedView_ = (int)layout_.views.size() - 1; changed = true; }
        ImGui::SameLine();
        if (ImGui::Button("To back")) { MoveView(layout_, selectedView_, 0); selectedView_ = 0; changed = true; }
        ImGui::SameLine();
        if (ImGui::Button("Remove")) { layout_.views.erase(layout_.views.begin() + selectedView_); FixKvmAfterRemove(layout_, selectedView_); selectedView_ = -1; changed = true; }
        if (changed) LayoutChanged();
    } else {
        ImGui::TextColored(kDim, "Select a view to edit it.");
        ImGui::TextColored(kDim, "Drag a seat button onto a monitor to add one.");
    }
    ImGui::EndChild();
    ImGui::SameLine();
    const auto status = compositor_ ? compositor_->Status() : std::vector<CompositorLink::ViewStatus>{};
    if (ImGui::BeginTable("##views", 8, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_Resizable,
                          ImVec2(0, 0))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 22);
        ImGui::TableSetupColumn("Seat");
        ImGui::TableSetupColumn("Where");
        ImGui::TableSetupColumn("Fit");
        ImGui::TableSetupColumn("KVM group", ImGuiTableColumnFlags_WidthFixed, 70);
        ImGui::TableSetupColumn("State");
        ImGui::TableSetupColumn("fps", ImGuiTableColumnFlags_WidthFixed, 40);
        ImGui::TableSetupColumn("latency (avg / max)");
        ImGui::TableHeadersRow();
        static const char* kFit[] = { "letterbox", "stretch", "fill" };
        for (int i = (int)layout_.views.size() - 1; i >= 0; --i) { // front first
            const DisplayView& v = layout_.views[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char id[16];
            snprintf(id, sizeof(id), "%d##row", i + 1);
            if (ImGui::Selectable(id, selectedView_ == i, ImGuiSelectableFlags_SpanAllColumns)) selectedView_ = i;
            if (ImGui::BeginPopupContextItem()) { selectedView_ = i; DrawViewMenu(i); ImGui::EndPopup(); }
            ImGui::TableNextColumn();
            ImGui::TextColored(seats_[std::clamp(v.seat, 0, multiseat::kMaxSeats - 1)].color, "%s", v.seat < seatCount_ ? seats_[v.seat].name.c_str() : "?");
            ImGui::TableNextColumn();
            if (v.IsWindow()) ImGui::TextUnformatted("window");
            else if (const MonitorInfo* m = FindMonitor(monitors_, v.monitor))
                ImGui::Text("monitor %d  %.0f%%,%.0f%% %.0fx%.0f%%", m->number, v.x * 100, v.y * 100, v.w * 100, v.h * 100);
            else ImGui::TextColored(kWarn, "monitor missing");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(kFit[(int)v.fit]);
            ImGui::TableNextColumn();
            if (v.kvmGroup) ImGui::Text("%d%s", v.kvmGroup, multiseat::ActiveKvmView(layout_, v.kvmGroup) == i ? "*" : "");
            ImGui::TableNextColumn();
            if (i < (int)status.size()) {
                const auto& s = status[i];
                ImGui::TextColored(s.state == ViewState::Live ? kGood : kDim, "%s%s", StateText(s.state), s.shown ? "" : " (hidden)");
                ImGui::TableNextColumn();
                ImGui::Text("%.0f", s.fps);
                ImGui::TableNextColumn();
                if (s.state == ViewState::Live) ImGui::Text("%.2f / %.2f ms%s", s.latencyAvgMs, s.latencyMaxMs, s.dropped ? "  drops" : "");
            } else {
                ImGui::TextDisabled("-");
                ImGui::TableNextColumn();
                ImGui::TableNextColumn();
            }
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

void App::DrawDisplayToolbar()
{
    const bool connected = compositor_ && compositor_->Connected();
    // Row 1: is anything on screen, and the safety controls.
    if (connected) {
        ImGui::TextColored(kGood, "Seat screens are being shown");
        ImGui::SetItemTooltip("The compositor is running: the views below are live on your monitors.\n"
                              "Turn Splitseat off (menu bar) to close them all.");
        ImGui::SameLine();
        const bool hidden = ViewsHidden();
        if (ImGui::Button(hidden ? "Show seat screens" : "Hide seat screens")) ToggleViews();
        ImGui::SetItemTooltip("Hides (or shows again) every seat screen at once, without changing the layout. While\n"
                              "they are hidden every keyboard and mouse types into the Desktop. From any keyboard: %s.",
                              hotkeyViews_.c_str());
    } else {
        ImGui::TextColored(kDim, IsOn() ? "Seat screens are not shown (compositor not running)" : "Splitseat is off: nothing is shown");
        ImGui::SameLine();
        if (ImGui::Button("Show seat screens now")) StartCompositor();
        ImGui::SetItemTooltip("Starts the compositor, which puts the views below on your monitors.\n"
                              "It closes when Splitseat is turned off or this program exits.");
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Keep this window above the views", &keepAbove_)) { editorSent_ = (HWND)-1; ImGui::MarkIniSettingsDirty(); }
    ImGui::SetItemTooltip("While seat screens are shown, this window stays on top of them, so dragging a\n"
                          "view over it can never hide it.");

    // Row 2: editing.
    if (ImGui::Checkbox("Simulate seats", &simulate_)) {
        if (simulate_) StartTestSources(); else StopTestSources();
        LayoutChanged();
    }
    ImGui::SetItemTooltip("Shows a moving test pattern in place of each seat's screen (Seat 1 orange, Seat 2\n"
                          "green, ...), so you can try layouts without seat sessions or drivers.\n"
                          "The bar sweeping across shows smoothness; the blocks count frames (jumps = dropped).\n"
                          "Changes nothing in the config.");
    ImGui::SameLine();
    ImGui::Checkbox("Live preview", &livePreview_);
    ImGui::SetItemTooltip("Show what each seat is showing inside its view in the editor.");
    ImGui::SameLine();
    ImGui::Checkbox("Snap", &snap_);
    ImGui::SetItemTooltip("Edges snap to the monitor's edges, middle and thirds while dragging. Hold Alt to drag freely.\n"
                          "Hold Shift while resizing to keep the view's aspect ratio (a fixed resolution's, if it has one).");
    ImGui::SameLine();
    if (ImGui::Button("Clear layout") && !layout_.views.empty()) { layout_ = DisplayLayout{}; selectedView_ = -1; LayoutChanged(); }

    // Seats to drag in.
    ImGui::TextColored(kDim, "Drag onto a monitor:");
    for (int s = 0; s < seatCount_; ++s) {
        if (s == 0) continue; // the Desktop is this PC's own desktop: it is already on the monitors
        ImGui::SameLine();
        const ImVec4 c = seats_[s].color;
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(c.x * 0.35f, c.y * 0.35f, c.z * 0.35f, 1));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(c.x * 0.5f, c.y * 0.5f, c.z * 0.5f, 1));
        ImGui::Button(seats_[s].name.c_str());
        ImGui::PopStyleColor(2);
        if (ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload("MS_SEAT_VIEW", &s, sizeof(s));
            ImGui::Text("Show %s here", seats_[s].name.c_str());
            ImGui::EndDragDropSource();
        }
    }
    // KVM groups: quick switch.
    std::vector<int> groups;
    for (auto& v : layout_.views)
        if (v.kvmGroup && std::find(groups.begin(), groups.end(), v.kvmGroup) == groups.end()) groups.push_back(v.kvmGroup);
    for (int g : groups) {
        ImGui::TextColored(kDim, "KVM group %d shows:", g);
        ImGui::SetItemTooltip("%s", kKvmHelp);
        const int active = multiseat::ActiveKvmView(layout_, g);
        for (int i = 0; i < (int)layout_.views.size(); ++i) {
            if (layout_.views[i].kvmGroup != g) continue;
            ImGui::SameLine();
            ImGui::PushID(i * 100 + g);
            const int seat = layout_.views[i].seat;
            if (ImGui::RadioButton(seat < seatCount_ ? seats_[seat].name.c_str() : "?", active == i)) SetKvm(g, i);
            ImGui::PopID();
        }
    }
    if (!groups.empty()) { ImGui::SameLine(); ImGui::TextColored(kDim, "(Ctrl+Alt+PageDown cycles)"); }
}

// ------------------------------------------------------------------ canvas
void App::DrawDisplayCanvas()
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 size = ImGui::GetContentRegionAvail();
    if (size.x < 50 || size.y < 50) return;

    // Desktop area to show: every monitor plus every framed window.
    FRect bounds = { 1e9f, 1e9f, -1e9f, -1e9f };
    auto grow = [&](const FRect& r) { bounds = { std::min(bounds.x0, r.x0), std::min(bounds.y0, r.y0), std::max(bounds.x1, r.x1), std::max(bounds.y1, r.y1) }; };
    for (const auto& m : monitors_) grow(ToF(m.rect));
    for (const auto& v : layout_.views) { FRect r; if (v.IsWindow() && ViewDesktopRect(v, monitors_, r)) grow(r); }
    if (bounds.x0 > bounds.x1) bounds = { 0, 0, 1920, 1080 };
    const float pad = 24;
    const float scale = std::min((size.x - 2 * pad) / bounds.w(), (size.y - 2 * pad) / bounds.h());
    const ImVec2 off(origin.x + pad + ((size.x - 2 * pad) - bounds.w() * scale) / 2 - bounds.x0 * scale,
                     origin.y + pad + ((size.y - 2 * pad) - bounds.h() * scale) / 2 - bounds.y0 * scale);
    auto toC = [&](float x, float y) { return ImVec2(off.x + x * scale, off.y + y * scale); };
    auto fromC = [&](ImVec2 p) { return ImVec2((p.x - off.x) / scale, (p.y - off.y) / scale); };

    ImGui::InvisibleButton("##canvasbtn", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const ImVec2 mouseD = fromC(mouse); // desktop coordinates under the mouse

    // ---- monitors
    for (const auto& m : monitors_) {
        const FRect r = ToF(m.rect);
        const ImVec2 a = toC(r.x0, r.y0), b = toC(r.x1, r.y1);
        dl->AddRectFilled(a, b, IM_COL32(32, 34, 40, 255), 3);
        dl->AddRect(a, b, IM_COL32(110, 115, 125, 255), 3, 0, 1.5f);
        char label[160];
        snprintf(label, sizeof(label), "%d", m.number);
        ImGui::PushFont(nullptr, ImGui::GetFontSize() * 2.2f);
        dl->AddText(ImVec2(a.x + 8, a.y + 4), IM_COL32(150, 155, 165, 255), label);
        ImGui::PopFont();
        snprintf(label, sizeof(label), "%ldx%ld%s  %s", m.rect.right - m.rect.left, m.rect.bottom - m.rect.top, m.primary ? "  primary" : "", m.adapter.c_str());
        dl->AddText(ImVec2(a.x + 8, b.y - ImGui::GetTextLineHeight() - 4), IM_COL32(120, 125, 135, 255), label);
        // A monitor assigned to a seat in the device tree: hint.
        auto as = assigned_.find(ToUpper(m.instanceId));
        if (as != assigned_.end() && as->second < seatCount_) {
            snprintf(label, sizeof(label), "assigned to %s", seats_[as->second].name.c_str());
            dl->AddText(ImVec2(a.x + 8, a.y + ImGui::GetFontSize() * 2.6f), ImGui::GetColorU32(seats_[as->second].color), label);
        }
    }

    // ---- views, back to front
    const auto status = compositor_ ? compositor_->Status() : std::vector<CompositorLink::ViewStatus>{};
    std::vector<FRect> rects(layout_.views.size());
    std::vector<bool> placed(layout_.views.size());
    for (size_t i = 0; i < layout_.views.size(); ++i) {
        const DisplayView& v = layout_.views[i];
        FRect r;
        placed[i] = ViewDesktopRect(v, monitors_, r);
        if (!placed[i]) continue;
        rects[i] = r;
        const bool hiddenKvm = v.kvmGroup && multiseat::ActiveKvmView(layout_, v.kvmGroup) != (int)i;
        ImVec2 a = toC(r.x0, r.y0), b = toC(r.x1, r.y1);
        if (hiddenKvm) { a.x += 6; a.y += 6; b.x += 6; b.y += 6; } // stacked behind the shown one
        const ImVec4 c = seats_[std::clamp(v.seat, 0, multiseat::kMaxSeats - 1)].color;
        const ImU32 col = ImGui::GetColorU32(c), dim = ImGui::GetColorU32(ImVec4(c.x * 0.18f, c.y * 0.18f, c.z * 0.18f, hiddenKvm ? 0.6f : 1.0f));
        dl->AddRectFilled(a, b, dim);
        float aspect = 16.0f / 9.0f;
        if (ID3D11ShaderResourceView* srv = hiddenKvm ? nullptr : PreviewFor(v.seat, v.seatMonitor, &aspect)) {
            ImVec2 ia = a, ib = b, uv0(0, 0), uv1(1, 1);
            const float vw = b.x - a.x, vh = b.y - a.y, va = vw / std::max(1.0f, vh);
            if (v.fit == ViewFit::Letterbox) {
                if (va > aspect) { const float w = vh * aspect; ia.x = a.x + (vw - w) / 2; ib.x = ia.x + w; }
                else { const float h = vw / aspect; ia.y = a.y + (vh - h) / 2; ib.y = ia.y + h; }
            } else if (v.fit == ViewFit::Fill) {
                if (va > aspect) { const float f = aspect / va; uv0.y = (1 - f) / 2; uv1.y = 1 - uv0.y; }
                else { const float f = va / aspect; uv0.x = (1 - f) / 2; uv1.x = 1 - uv0.x; }
            }
            dl->AddImage(ImTextureRef((ImTextureID)(intptr_t)srv), ia, ib, uv0, uv1);
        }
        if (v.IsWindow()) dl->AddRectFilled(a, ImVec2(b.x, a.y + 6), col); // framed: a title bar strip
        const bool sel = selectedView_ == (int)i;
        dl->AddRect(a, b, col, 0, 0, sel ? 3.0f : 1.5f);
        char label[200], who[96];
        // "Seat 2" or, when the seat has several monitors, "Seat 2 · monitor 2"; plus its resolution.
        const char* seatName = v.seat < seatCount_ ? seats_[v.seat].name.c_str() : "?";
        if (multiseat::SeatMonitorCount(layout_, v.seat) > 1) snprintf(who, sizeof(who), "%s, monitor %d", seatName, v.seatMonitor + 1);
        else snprintf(who, sizeof(who), "%s", seatName);
        if (i < status.size() && status[i].width) {
            const size_t n = strlen(who);
            snprintf(who + n, sizeof(who) - n, "  %ux%u", status[i].width, status[i].height);
        }
        const char* st = i < status.size() ? StateText(status[i].state) : (compositor_ && compositor_->Connected() ? "" : "compositor not running");
        if (i < status.size() && status[i].state == ViewState::Live)
            snprintf(label, sizeof(label), "%s  %.0f fps  %.1f ms%s", who, status[i].fps, status[i].latencyAvgMs, hiddenKvm ? "  (KVM, hidden)" : "");
        else
            snprintf(label, sizeof(label), "%s  %s%s%s", who, st, v.IsWindow() ? "  (window)" : "", hiddenKvm ? "  (KVM, hidden)" : "");
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddRectFilled(ImVec2(a.x + 4, a.y + 8), ImVec2(a.x + 12 + ts.x, a.y + 10 + ts.y), IM_COL32(0, 0, 0, 170), 3);
        dl->AddText(ImVec2(a.x + 8, a.y + 9), col, label);
        if (sel) // resize handles
            for (ImVec2 p : { a, ImVec2(b.x, a.y), b, ImVec2(a.x, b.y) }) dl->AddRectFilled(ImVec2(p.x - 4, p.y - 4), ImVec2(p.x + 4, p.y + 4), col);
    }

    // ---- hit testing (front to back; hidden KVM members cannot be grabbed)
    auto hit = [&](ImVec2 p, int* handle) -> int {
        for (int i = (int)layout_.views.size() - 1; i >= 0; --i) {
            if (!placed[i]) continue;
            const DisplayView& v = layout_.views[i];
            if (v.kvmGroup && multiseat::ActiveKvmView(layout_, v.kvmGroup) != i) continue;
            const ImVec2 a = toC(rects[i].x0, rects[i].y0), b = toC(rects[i].x1, rects[i].y1);
            const float g = 6;
            if (p.x < a.x - g || p.x > b.x + g || p.y < a.y - g || p.y > b.y + g) continue;
            int h = 0;
            if (fabsf(p.x - a.x) <= g) h |= 1;
            if (fabsf(p.x - b.x) <= g) h |= 2;
            if (fabsf(p.y - a.y) <= g) h |= 4;
            if (fabsf(p.y - b.y) <= g) h |= 8;
            if (!h && (p.x < a.x || p.x > b.x || p.y < a.y || p.y > b.y)) continue;
            *handle = h;
            return i;
        }
        return -1;
    };
    int hoverHandle = 0;
    const int hoverView = hovered ? hit(mouse, &hoverHandle) : -1;
    if (drag_.view < 0 && hoverView >= 0) {
        const int h = hoverHandle;
        if (h == 5 || h == 10) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
        else if (h == 6 || h == 9) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNESW);
        else if (h & 3) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        else if (h & 12) ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
        else ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    }

    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        selectedView_ = hoverView;
        if (hoverView >= 0) {
            drag_.view = hoverView;
            drag_.handle = hoverHandle;
            drag_.startMouse = mouseD;
            drag_.start = layout_.views[hoverView];
        }
    }
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && hoverView >= 0 && !layout_.views[hoverView].IsWindow()) {
        DisplayView& v = layout_.views[hoverView];
        const bool full = v.x == 0 && v.y == 0 && v.w == 1 && v.h == 1;
        if (full) { v.x = 0.25f; v.y = 0.25f; v.w = 0.5f; v.h = 0.5f; } else { v.x = 0; v.y = 0; v.w = 1; v.h = 1; }
        drag_.view = -1;
        LayoutChanged();
    }
    if (drag_.view >= 0 && drag_.view < (int)layout_.views.size() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        DisplayView& v = layout_.views[drag_.view];
        const ImVec2 d(mouseD.x - drag_.startMouse.x, mouseD.y - drag_.startMouse.y);
        const bool doSnap = snap_ && !ImGui::GetIO().KeyAlt;
        const float snapPx = 10 / scale; // 10 canvas pixels, in desktop pixels
        FRect start;
        DisplayView before = v;
        v = drag_.start;
        if (ViewDesktopRect(drag_.start, monitors_, start)) {
            FRect r = start;
            if (drag_.handle == 0) { r.x0 += d.x; r.x1 += d.x; r.y0 += d.y; r.y1 += d.y; }
            else {
                if (drag_.handle & 1) r.x0 = std::min(r.x0 + d.x, r.x1 - 64);
                if (drag_.handle & 2) r.x1 = std::max(r.x1 + d.x, r.x0 + 64);
                if (drag_.handle & 4) r.y0 = std::min(r.y0 + d.y, r.y1 - 36);
                if (drag_.handle & 8) r.y1 = std::max(r.y1 + d.y, r.y0 + 36);
            }
            // Resizing keeps an aspect ratio: always for a "keep aspect" view (its resolution's),
            // and while Shift is held (a fixed resolution's, else the view's shape when the drag began).
            float aspect = 0;
            float fw = 0, fh = 0;
            if (v.IsWindow()) WindowFrame(fw, fh);
            if (drag_.handle && (v.KeepsAspect() || ImGui::GetIO().KeyShift)) {
                if (!v.native && v.resW > 0 && v.resH > 0) aspect = (float)v.resW / v.resH;
                else if (start.w() - fw > 0 && start.h() - fh > 0) aspect = (start.w() - fw) / (start.h() - fh);
            }
            if (v.IsWindow()) {
                if (aspect > 0) { // on the client area, inside the frame
                    FRect c = KeepAspect({ r.x0, r.y0, r.x1 - fw, r.y1 - fh }, drag_.handle, aspect, nullptr);
                    r = { roundf(c.x0), roundf(c.y0), roundf(c.x0) + roundf(c.w()) + fw, roundf(c.y0) + roundf(c.h()) + fh };
                }
                v.winX = (int)lroundf(r.x0); v.winY = (int)lroundf(r.y0); v.winW = (int)lroundf(r.w()); v.winH = (int)lroundf(r.h());
            } else {
                // The monitor under the view's centre owns it (moving across monitors).
                const MonitorInfo* m = FindMonitor(monitors_, v.monitor);
                if (drag_.handle == 0) {
                    const float cx = (r.x0 + r.x1) / 2, cy = (r.y0 + r.y1) / 2;
                    for (const auto& mm : monitors_)
                        if (cx >= mm.rect.left && cx < mm.rect.right && cy >= mm.rect.top && cy < mm.rect.bottom) { m = &mm; break; }
                }
                if (m) {
                    const FRect mr = ToF(m->rect);
                    float w = std::min(r.w(), mr.w()), h = std::min(r.h(), mr.h());
                    float x0 = std::clamp(r.x0, mr.x0, mr.x1 - w), y0 = std::clamp(r.y0, mr.y0, mr.y1 - h);
                    if (drag_.handle) { // resizing stays inside the monitor
                        x0 = std::max(r.x0, mr.x0); y0 = std::max(r.y0, mr.y0);
                        w = std::min(r.x1, mr.x1) - x0; h = std::min(r.y1, mr.y1) - y0;
                    }
                    if (doSnap) {
                        // Snap edges to the monitor's edges, centre lines and thirds.
                        const float xs[] = { mr.x0, mr.x0 + mr.w() / 3, mr.x0 + mr.w() / 2, mr.x0 + mr.w() * 2 / 3, mr.x1 };
                        const float ys[] = { mr.y0, mr.y0 + mr.h() / 3, mr.y0 + mr.h() / 2, mr.y0 + mr.h() * 2 / 3, mr.y1 };
                        auto snapTo = [&](float val, const float* lines) { for (int k = 0; k < 5; ++k) if (fabsf(val - lines[k]) < snapPx) return lines[k]; return val; };
                        if (drag_.handle == 0) {
                            const float sx0 = snapTo(x0, xs), sx1 = snapTo(x0 + w, xs);
                            x0 = sx0 != x0 ? sx0 : sx1 != x0 + w ? sx1 - w : x0;
                            const float sy0 = snapTo(y0, ys), sy1 = snapTo(y0 + h, ys);
                            y0 = sy0 != y0 ? sy0 : sy1 != y0 + h ? sy1 - h : y0;
                        } else {
                            float x1 = x0 + w, y1 = y0 + h;
                            if (drag_.handle & 1) x0 = snapTo(x0, xs);
                            if (drag_.handle & 2) x1 = snapTo(x1, xs);
                            if (drag_.handle & 4) y0 = snapTo(y0, ys);
                            if (drag_.handle & 8) y1 = snapTo(y1, ys);
                            w = x1 - x0; h = y1 - y0;
                        }
                    }
                    if (aspect > 0) { // after snapping: the dragged edge may snap, the other side follows; whole pixels
                        const FRect k = KeepAspect({ x0, y0, x0 + w, y0 + h }, drag_.handle, aspect, &mr);
                        x0 = roundf(k.x0); y0 = roundf(k.y0); w = roundf(k.w()); h = roundf(k.h());
                    }
                    v.monitor = MonitorId(*m);
                    v.x = std::clamp((x0 - mr.x0) / mr.w(), 0.0f, 1.0f);
                    v.y = std::clamp((y0 - mr.y0) / mr.h(), 0.0f, 1.0f);
                    v.w = std::clamp(w / mr.w(), 0.02f, 1.0f - v.x);
                    v.h = std::clamp(h / mr.h(), 0.02f, 1.0f - v.y);
                    // Draw snap guides for the monitor being edited.
                    dl->AddRect(toC(mr.x0, mr.y0), toC(mr.x1, mr.y1), IM_COL32(255, 255, 255, 90), 3.0f, 0, 2.0f);
                }
            }
        }
        const multiseat::DisplayLayout tmp{ { v }, {} }, tmp2{ { before }, {} };
        if (!(tmp == tmp2)) LayoutChanged();
    }
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) drag_.view = -1;

    // ---- context menus
    static int menuView = -1;
    static std::string menuMonitor;
    if (hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        menuView = hoverView;
        menuMonitor.clear();
        if (hoverView < 0)
            for (const auto& m : monitors_)
                if (mouseD.x >= m.rect.left && mouseD.x < m.rect.right && mouseD.y >= m.rect.top && mouseD.y < m.rect.bottom) menuMonitor = MonitorId(m);
        if (hoverView >= 0) selectedView_ = hoverView;
        if (hoverView >= 0 || !menuMonitor.empty()) ImGui::OpenPopup("##displaymenu");
    }
    if (ImGui::BeginPopup("##displaymenu")) {
        if (menuView >= 0 && menuView < (int)layout_.views.size()) DrawViewMenu(menuView);
        else if (const MonitorInfo* m = FindMonitor(monitors_, menuMonitor)) DrawMonitorMenu(*m);
        ImGui::EndPopup();
    }

    // ---- delete key
    if (selectedView_ >= 0 && selectedView_ < (int)layout_.views.size() && ImGui::IsWindowFocused() && ImGui::IsKeyPressed(ImGuiKey_Delete)) {
        layout_.views.erase(layout_.views.begin() + selectedView_);
        FixKvmAfterRemove(layout_, selectedView_);
        selectedView_ = -1;
        LayoutChanged();
    }

    // ---- dropping a seat
    ImGui::SetCursorScreenPos(origin);
    ImGui::Dummy(size);
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("MS_SEAT_VIEW")) {
            const int seat = *(const int*)p->Data;
            DisplayView v;
            v.seat = seat;
            v.seatMonitor = std::min(multiseat::SeatMonitorCount(layout_, seat), multiseat::kMaxSeatMonitors - 1);
            const MonitorInfo* target = nullptr;
            for (const auto& m : monitors_)
                if (mouseD.x >= m.rect.left && mouseD.x < m.rect.right && mouseD.y >= m.rect.top && mouseD.y < m.rect.bottom) target = &m;
            if (target) {
                v.monitor = MonitorId(*target);
                bool empty = true;
                for (auto& o : layout_.views) empty &= o.monitor != v.monitor;
                if (!empty) { // a quarter-size view centred where it was dropped
                    const FRect mr = ToF(target->rect);
                    v.w = v.h = 0.5f;
                    v.x = std::clamp((mouseD.x - mr.x0) / mr.w() - 0.25f, 0.0f, 0.5f);
                    v.y = std::clamp((mouseD.y - mr.y0) / mr.h() - 0.25f, 0.0f, 0.5f);
                }
            } else {
                v.winX = (int)mouseD.x; v.winY = (int)mouseD.y;
            }
            layout_.views.push_back(v);
            selectedView_ = (int)layout_.views.size() - 1;
            LayoutChanged();
        }
        ImGui::EndDragDropTarget();
    }
    if (monitors_.empty()) dl->AddText(ImVec2(origin.x + 10, origin.y + 10), IM_COL32(200, 200, 200, 255), "No monitors found.");
}

void App::DrawViewMenu(int i)
{
    DisplayView& v = layout_.views[i];
    bool changed = false;
    if (ImGui::BeginMenu("Seat")) {
        for (int s = 0; s < seatCount_; ++s)
            if (ImGui::MenuItem(seats_[s].name.c_str(), nullptr, v.seat == s)) { v.seat = s; changed = true; }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Shows seat monitor")) {
        const int count = multiseat::SeatMonitorCount(layout_, v.seat);
        ImGui::TextDisabled("Each seat monitor is a separate screen of the seat; views of the same one mirror it.");
        for (int k = 0; k < count; ++k) {
            char label[64];
            snprintf(label, sizeof(label), "Seat monitor %d%s", k + 1, k == 0 ? " (primary)" : "");
            if (ImGui::MenuItem(label, nullptr, v.seatMonitor == k)) { v.seatMonitor = k; changed = true; }
        }
        if (count < multiseat::kMaxSeatMonitors && ImGui::MenuItem("A new monitor (extends the seat's desktop)")) { v.seatMonitor = count; changed = true; }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Resolution")) {
        int pw = 0, ph = 0, phz = 60;
        char nativeLabel[96] = "Native: follows this view's size";
        if (ViewPixels(v, pw, ph, phz)) {
            const auto r = multiseat::RoundSeatMonitor(pw, ph);
            snprintf(nativeLabel, sizeof(nativeLabel), "Native: follows this view's size (now %dx%d)", r.width, r.height);
        }
        if (ImGui::MenuItem(nativeLabel, nullptr, v.native)) { v.native = true; changed = true; }
        static const int kRes[][2] = { { 1280, 720 }, { 1600, 900 }, { 1920, 1080 }, { 2560, 1440 }, { 3440, 1440 }, { 3840, 2160 } };
        for (const auto& r : kRes) {
            char label[32];
            snprintf(label, sizeof(label), "%d x %d (scaled to fit)", r[0], r[1]);
            if (ImGui::MenuItem(label, nullptr, !v.native && v.resW == r[0] && v.resH == r[1])) { v.native = false; v.resW = r[0]; v.resH = r[1]; SetKeepAspect(v, v.keepAspect, monitors_); changed = true; }
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Fit")) {
        static const char* k[] = { "Letterbox (keep aspect, bars)", "Stretch", "Fill (keep aspect, crop)" };
        for (int f = 0; f < 3; ++f)
            if (ImGui::MenuItem(k[f], nullptr, (int)v.fit == f)) { v.fit = (ViewFit)f; changed = true; }
        ImGui::Separator();
        char keep[96] = "Keep the resolution's aspect ratio";
        if (!v.native) snprintf(keep, sizeof(keep), "Keep %dx%d's aspect ratio", v.resW, v.resH);
        ImGui::BeginDisabled(v.native);
        if (ImGui::MenuItem(keep, nullptr, v.keepAspect && !v.native)) { SetKeepAspect(v, !v.keepAspect, monitors_); changed = true; }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip(v.native ? "Only for a fixed resolution (see Resolution): a native one already matches the view."
                                       : "Shrinks the view to the seat screen's shape and keeps it while you resize,\n"
                                         "so it is filled exactly. Hold Shift while resizing any view for the same.");
        ImGui::EndMenu();
    }
    if (!v.IsWindow()) {
        ImGui::Separator();
        struct Preset { const char* name; float x, y, w, h; };
        static const Preset presets[] = { { "Fill monitor", 0, 0, 1, 1 },       { "Left half", 0, 0, 0.5f, 1 },      { "Right half", 0.5f, 0, 0.5f, 1 },
                                          { "Top half", 0, 0, 1, 0.5f },        { "Bottom half", 0, 0.5f, 1, 0.5f }, { "Top-left quarter", 0, 0, 0.5f, 0.5f },
                                          { "Top-right quarter", 0.5f, 0, 0.5f, 0.5f }, { "Bottom-left quarter", 0, 0.5f, 0.5f, 0.5f },
                                          { "Bottom-right quarter", 0.5f, 0.5f, 0.5f, 0.5f } };
        const ImU32 sc = ImGui::GetColorU32(seats_[std::clamp(v.seat, 0, multiseat::kMaxSeats - 1)].color);
        for (const auto& p : presets) {
            const bool here = v.x == p.x && v.y == p.y && v.w == p.w && v.h == p.h;
            if (IconMenuItem(p.name, { { p.x, p.y, p.w, p.h, sc } }, false, here)) { v.x = p.x; v.y = p.y; v.w = p.w; v.h = p.h; changed = true; }
        }
        if (ImGui::BeginMenu("Move to monitor")) {
            for (const auto& m : monitors_) {
                char label[64];
                snprintf(label, sizeof(label), "Monitor %d", m.number);
                if (ImGui::MenuItem(label, nullptr, MonitorId(m) == v.monitor)) { v.monitor = MonitorId(m); changed = true; }
            }
            ImGui::EndMenu();
        }
        if (ImGui::MenuItem("Show as a framed window")) {
            FRect r;
            if (ViewDesktopRect(v, monitors_, r)) { v.winX = (int)r.x0 + 40; v.winY = (int)r.y0 + 40; v.winW = std::max(320, (int)r.w() / 2); v.winH = std::max(180, (int)r.h() / 2); }
            v.monitor.clear();
            changed = true;
        }
    } else if (!monitors_.empty() && ImGui::BeginMenu("Put on monitor (full)")) {
        for (const auto& m : monitors_) {
            char label[64];
            snprintf(label, sizeof(label), "Monitor %d", m.number);
            if (ImGui::MenuItem(label)) { v.monitor = MonitorId(m); v.x = v.y = 0; v.w = v.h = 1; changed = true; }
        }
        ImGui::EndMenu();
    }
    ImGui::Separator();
    if (ImGui::BeginMenu("KVM group (take turns in one spot)")) {
        ImGui::TextDisabled("Seats in the same group share one spot; one is shown at a time.");
        if (ImGui::MenuItem("None (always shown)", nullptr, v.kvmGroup == 0)) { v.kvmGroup = 0; changed = true; }
        std::vector<int> groups;
        for (auto& o : layout_.views)
            if (o.kvmGroup && std::find(groups.begin(), groups.end(), o.kvmGroup) == groups.end()) groups.push_back(o.kvmGroup);
        for (int g : groups) {
            char label[32];
            snprintf(label, sizeof(label), "Group %d", g);
            if (ImGui::MenuItem(label, nullptr, v.kvmGroup == g)) { v.kvmGroup = g; changed = true; }
        }
        if (ImGui::MenuItem("New group")) { v.kvmGroup = NextKvmGroup(layout_); changed = true; }
        ImGui::EndMenu();
    }
    if (v.kvmGroup && ImGui::MenuItem("Show this one (KVM)")) SetKvm(v.kvmGroup, i);
    if (ImGui::MenuItem("Bring to front")) { MoveView(layout_, i, (int)layout_.views.size() - 1); selectedView_ = (int)layout_.views.size() - 1; changed = true; }
    if (ImGui::MenuItem("Send to back")) { MoveView(layout_, i, 0); selectedView_ = 0; changed = true; }
    if (ImGui::MenuItem("Mirror (another view of the same seat monitor)")) { DisplayView c = v; c.kvmGroup = 0; layout_.views.push_back(c); changed = true; }
    if (ImGui::MenuItem("Remove", "Del")) {
        layout_.views.erase(layout_.views.begin() + i);
        FixKvmAfterRemove(layout_, i);
        selectedView_ = -1;
        changed = true;
    }
    if (changed) LayoutChanged();
}

void App::DrawMonitorMenu(const MonitorInfo& m)
{
    const std::string id = MonitorId(m);
    ImGui::TextDisabled("Monitor %d (%ldx%ld)", m.number, m.rect.right - m.rect.left, m.rect.bottom - m.rect.top);
    ImGui::Separator();
    auto clear = [&] {
        for (int i = (int)layout_.views.size() - 1; i >= 0; --i)
            if (layout_.views[i].monitor == id) { layout_.views.erase(layout_.views.begin() + i); FixKvmAfterRemove(layout_, i); }
        selectedView_ = -1;
    };
    auto add = [&](int seat, float x, float y, float w, float h, int kvm = 0) {
        DisplayView v;
        v.seat = seat; v.monitor = id; v.x = x; v.y = y; v.w = w; v.h = h; v.kvmGroup = kvm;
        layout_.views.push_back(v);
    };
    bool changed = false;
    auto col = [&](int s) { return ImGui::GetColorU32(seats_[std::clamp(s, 0, multiseat::kMaxSeats - 1)].color); };
    const int seats = seatCount_ - 1; // seats besides the Desktop (index 1..)
    if (seats < 1) ImGui::TextDisabled("Add a seat (Seats menu) to place its screen here.");
    if (seats >= 1 && ImGui::BeginMenu("Full screen")) {
        for (int s = 1; s < seatCount_; ++s)
            if (IconMenuItem(seats_[s].name.c_str(), { { 0, 0, 1, 1, col(s) } })) { clear(); add(s, 0, 0, 1, 1); changed = true; }
        ImGui::EndMenu();
    }
    if (seats >= 2) {
        if (IconMenuItem("Split: side by side (Seat 1 | Seat 2)", { { 0, 0, 0.5f, 1, col(1) }, { 0.5f, 0, 0.5f, 1, col(2) } })) {
            clear(); add(1, 0, 0, 0.5f, 1); add(2, 0.5f, 0, 0.5f, 1); changed = true;
        }
        if (IconMenuItem("Split: top and bottom (Seat 1 / Seat 2)", { { 0, 0, 1, 0.5f, col(1) }, { 0, 0.5f, 1, 0.5f, col(2) } })) {
            clear(); add(1, 0, 0, 1, 0.5f); add(2, 0, 0.5f, 1, 0.5f); changed = true;
        }
    }
    if (seats >= 3 && IconMenuItem("Split: three across", { { 0, 0, 0.333f, 1, col(1) }, { 0.333f, 0, 0.334f, 1, col(2) }, { 0.667f, 0, 0.333f, 1, col(3) } })) {
        clear(); add(1, 0, 0, 0.3333f, 1); add(2, 0.3333f, 0, 0.3334f, 1); add(3, 0.6667f, 0, 0.3333f, 1); changed = true;
    }
    if (seats >= 2 && IconMenuItem("KVM: every seat full screen, taking turns", { { 0, 0, 1, 1, col(1) }, { 0, 0, 1, 1, col(2) } }, true)) {
        clear();
        const int g = NextKvmGroup(layout_);
        for (int s = 1; s < seatCount_; ++s) add(s, 0, 0, 1, 1, g);
        layout_.kvmActive[g] = (int)layout_.views.size() - seats;
        changed = true;
    }
    auto as = assigned_.find(ToUpper(m.instanceId));
    if (as != assigned_.end() && as->second > 0 && as->second < seatCount_) {
        char label[96];
        snprintf(label, sizeof(label), "Full screen: %s (assigned in the device tree)", seats_[as->second].name.c_str());
        if (ImGui::MenuItem(label)) { clear(); add(as->second, 0, 0, 1, 1); changed = true; }
    }
    ImGui::Separator();
    if (ImGui::MenuItem("Clear this monitor")) { clear(); changed = true; }
    if (changed) LayoutChanged();
}
