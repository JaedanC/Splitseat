// MultiseatCompositor: puts seats' screens on the console's physical monitors.
//
// Frames come from the seat display driver (shared/include/multiseat/seatframes.h); where
// they appear comes from a DisplayLayout (shared/include/multiseat/display_layout.h): a list
// of views, each one seat in a rectangle of a monitor or in a framed window. The frontend
// edits the layout live over the control pipe (CompositorPipeName(session)); the compositor
// can also start from a config file (--config). Runs in the console session.
//
// Each view is its own window with a flip-model swap chain: borderless and topmost on its
// monitor (one covering the whole monitor can be scanned out directly), or framed (test
// mode). A seat shown in several views is one frame source. A view is redrawn as soon as its
// seat's driver announces a frame.
//
// KVM: the service moves the PC's own keyboard and mouse between the Desktop and the seats
// (the "next seat" shortcut, caught by the input filter); the frontend tells us who has them
// (CompositorFocus). Views marked "focus" are shown only while their seat has them, and each
// KVM group shows the focused seat's view. The "show/hide screens" shortcut hides every view
// (CompositorHideViews), so the Desktop underneath is visible. The Desktop (seat index 0) has
// no frames of its own: views of it are never shown.
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <cfgmgr32.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <multiseat/config.h>
#include <multiseat/display_layout.h>
#include <multiseat/seat_colors.h>
#include <multiseat/pipe.h>
#include <multiseat/seatdisplay_ioctl.h>
#include <multiseat/seatframes.h>
#include <multiseat/strings.h>
#include <multiseat/wire.h>
#include <probes.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <atomic>
#include <cstdio>
#include <share.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace multiseat;

static LARGE_INTEGER g_qpf;
static HINSTANCE g_inst;
static HWND g_msgWnd;
constexpr UINT WM_APP_PIPE = WM_APP + 1;    // lParam: std::string* message
constexpr UINT WM_APP_CLIENT = WM_APP + 2;  // a frontend connected

static void Log(const char* fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1200];
    const int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, msg);
    fputs(line, stdout);
    fflush(stdout);
    // Started by the frontend without a console: also %TEMP%\MultiseatCompositor.log.
    static FILE* f = [] {
        wchar_t p[MAX_PATH];
        GetTempPathW(MAX_PATH, p);
        wcscat_s(p, L"MultiseatCompositor.log");
        FILE* file = nullptr;
        file = _wfsopen(p, L"a", _SH_DENYNO); // others may read it while we run
        return file;
    }();
    if (f && n > 0) { fwrite(line, 1, (size_t)n, f); fflush(f); }
}

static const std::array<multiseat::Rgb, kMaxSeats> kSeatColors = multiseat::SeatColors(); // as the frontend's

static const char kShader[] = R"(
Texture2D frame : register(t0);
SamplerState linearSampler : register(s0);
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut vs(uint id : SV_VertexID)
{
    VsOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 ps(VsOut i) : SV_Target { return float4(frame.Sample(linearSampler, i.uv).rgb, 1); }
)";

// ------------------------------------------------------------------ a D3D device + drawing state
struct Gpu {
    LUID luid = {};
    ComPtr<IDXGIFactory6> factory;
    ComPtr<ID3D11Device1> device;
    ComPtr<ID3D11DeviceContext1> context;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;

    // adapter = null: the default adapter.
    bool Create(const LUID* adapter)
    {
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
        ComPtr<IDXGIAdapter1> a;
        if (adapter) {
            if (FAILED(factory->EnumAdapterByLuid(*adapter, IID_PPV_ARGS(&a)))) return false;
        } else if (FAILED(factory->EnumAdapters1(0, &a))) {
            return false;
        }
        DXGI_ADAPTER_DESC1 ad;
        a->GetDesc1(&ad);
        luid = ad.AdapterLuid;
        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        if (FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                     &dev, nullptr, &ctx)) ||
            FAILED(dev.As(&device)) || FAILED(ctx.As(&context)))
            return false;
        ComPtr<ID3DBlob> vsb, psb, err;
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsb, &err)) ||
            FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psb, &err)))
            return false;
        device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        D3D11_SAMPLER_DESC smp = {};
        smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        smp.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&smp, &sampler);
        // At most one queued frame: lowest latency (we present the newest frame as soon as it
        // exists, so a deeper queue would only add delay). Views' swap chains have their own
        // limit of one each (View::latencyWait); this device-wide one is the fallback.
        ComPtr<IDXGIDevice1> dxgiDevice;
        if (SUCCEEDED(device.As(&dxgiDevice))) dxgiDevice->SetMaximumFrameLatency(1);
        Log("GPU '%s'", Utf8(ad.Description).c_str());
        return vs && ps && sampler;
    }
};

// ------------------------------------------------------------------ one seat's frames
struct Source {
    int seat = 0;
    int monitor = 0; // the seat monitor
    uint32_t session = 0;
    HANDLE section = nullptr, event = nullptr;
    const MSSF_HEADER* header = nullptr;
    std::shared_ptr<Gpu> gpu; // on the frames' adapter
    struct Slot { ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<IDXGIKeyedMutex> mutex; };
    Slot ring[MSSF_RING];
    LONG generation = 0;
    LONG64 lastFrame = -1;
    uint32_t gpuGen = 0; // bumps when 'gpu' is replaced; views rebuild their swap chains

    ~Source() { Close(); }
    void Close()
    {
        for (auto& s : ring) s = Slot();
        generation = 0;
        if (header) UnmapViewOfFile(header);
        if (section) CloseHandle(section);
        if (event) CloseHandle(event);
        header = nullptr; section = event = nullptr;
    }
    bool Live() const { return header && header->Generation && header->Latest >= 0 && generation; }

    // (Re)connect to the seat's session; call every couple of seconds.
    void Refresh(uint32_t newSession)
    {
        if (newSession != session) { Close(); session = newSession; }
        if (!session) return;
        if (!header) {
            wchar_t name[96];
            MssfFormat(name, MssfName::Section, session, (ULONG)monitor);
            section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
            if (!section) return;
            header = static_cast<const MSSF_HEADER*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, sizeof(MSSF_HEADER)));
            MssfFormat(name, MssfName::Event, session, (ULONG)monitor);
            event = OpenEventW(SYNCHRONIZE, FALSE, name);
            if (!header || !event || header->Magic != MSSF_MAGIC || header->Version != MSSF_VERSION) { Close(); return; }
            Log("%s monitor %d: frames of session %lu", SeatLabel(seat).c_str(), monitor + 1, session);
        }
        EnsureRing();
    }

    // Open the current texture generation on a device of the frames' adapter.
    bool EnsureRing()
    {
        if (!header) return false;
        const LONG gen = header->Generation;
        if (!gen) return false;
        if (gen == generation && gpu) return true;
        LUID want = header->Adapter;
        if (!gpu || memcmp(&gpu->luid, &want, sizeof(LUID)) != 0) {
            auto g = std::make_shared<Gpu>();
            if (!g->Create(&want)) { Log("%s: cannot open the frames' adapter", SeatLabel(seat).c_str()); return false; }
            gpu = g;
            ++gpuGen;
        }
        for (auto& s : ring) s = Slot();
        generation = 0;
        for (ULONG i = 0; i < MSSF_RING; ++i) {
            wchar_t name[96];
            MssfFormat(name, MssfName::Texture, session, (ULONG)monitor, (ULONG)gen, i);
            HRESULT hr = gpu->device->OpenSharedResourceByName(name, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&ring[i].tex));
            if (SUCCEEDED(hr)) hr = ring[i].tex.As(&ring[i].mutex);
            if (SUCCEEDED(hr)) hr = gpu->device->CreateShaderResourceView(ring[i].tex.Get(), nullptr, &ring[i].srv);
            if (FAILED(hr)) { Log("%s: cannot open %s: 0x%08lx", SeatLabel(seat).c_str(), Utf8(name).c_str(), hr); return false; }
        }
        generation = gen;
        Log("%s monitor %d: %lux%lu frames (generation %ld)", SeatLabel(seat).c_str(), monitor + 1, header->Width, header->Height, gen);
        return true;
    }
};

// ------------------------------------------------------------------ one view
struct View {
    DisplayView cfg;
    int index = 0;
    HWND hwnd = nullptr;
    bool shown = true;
    ViewState state = ViewState::NoSession;
    std::shared_ptr<Gpu> gpu;
    uint32_t gpuGen = 0;
    ComPtr<IDXGISwapChain1> swapChain;
    // Signalled while this swap chain can queue a frame (its own frame latency of 1). Per swap
    // chain, not per device: with the device's limit, views on one GPU shared a single queued
    // frame, so the second view of a mirrored seat lost most of its presents.
    HANDLE latencyWait = nullptr;
    ComPtr<ID3D11RenderTargetView> rtv;
    bool resize = false;
    bool moving = false; // the user is dragging a framed window
    // stats since the last status report
    uint32_t frames = 0;
    uint32_t skipped = 0; // presents skipped because the monitor was still busy (lifetime)
    double latSum = 0, latMax = 0;
    float fps = 0, latAvgReported = 0, latMaxReported = 0;

    void DropSwapChain()
    {
        rtv.Reset();
        swapChain.Reset();
        if (latencyWait) { CloseHandle(latencyWait); latencyWait = nullptr; }
    }

    ~View()
    {
        DropSwapChain();
        if (!hwnd) return;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        DestroyWindow(hwnd);
    }
};

// ------------------------------------------------------------------ the compositor
class Compositor {
public:
    bool Init(const std::string& configPath);
    void Run();

private:
    void ApplyLayout(const DisplayLayout& layout);
    void PlaceView(View& v);
    void RestackAndShow();
    // The taskbar (also topmost) comes forward whenever the Desktop uses it: put every seat
    // screen it overlaps back above it. Checked a few times a second and on every foreground change.
    void KeepAboveTaskbar();
    ULONGLONG nextTaskbarCheck_ = 0;
    bool foregroundChanged_ = false;
    static void CALLBACK OnForeground(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    bool EnsureSwapChain(View& v);
    void Render(View& v);
    void RenderSeat(int seat);
    void RenderSource(const Source& src);
    void RefreshSources();
    void SendStatus();
    void OnPipeMessage(const std::string& msg);
    void PipeThread();
    static LRESULT CALLBACK ViewProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK MsgProc(HWND, UINT, WPARAM, LPARAM);

    DisplayLayout layout_;
    std::vector<std::string> accounts_ = std::vector<std::string>(kMaxSeats);
    std::vector<std::unique_ptr<View>> views_;
    std::unique_ptr<Source> sources_[kMaxSeats * kMaxSeatMonitors]; // [seat * kMaxSeatMonitors + seat monitor]
    Source* SourceFor(const DisplayView& v) const
    {
        if (v.seat < 0 || v.seat >= kMaxSeats) return nullptr;
        return sources_[v.seat * kMaxSeatMonitors + std::clamp(v.seatMonitor, 0, kMaxSeatMonitors - 1)].get();
    }
    // ---- the seats' monitors, sent to their display drivers (IOCTL_MSSD_SET_MONITORS)
    struct SeatDisplayState {
        std::vector<SeatMonitorSpec> wanted, applied;
        uint32_t appliedSession = 0;
        ULONGLONG changedAt = 0, nextTry = 0;
        ULONGLONG mismatchSince = 0; // frames not at the applied size since (0 = they are)
    };
    SeatDisplayState seatDisplays_[kMaxSeats];
    std::unique_ptr<PipeChannel> service_; // to the Multiseat service (seat monitors)
    bool ViewPixels(const DisplayView& v, int& w, int& h, int& hz) const;
    void UpdateSeatDisplays();
    bool SendSeatMonitors(int seat, uint32_t session, const std::vector<SeatMonitorSpec>& specs);
    std::shared_ptr<Gpu> fallback_; // for views of seats without frames
    std::vector<MonitorInfo> monitors_;
    std::mutex clientMu_;
    std::unique_ptr<PipeChannel> client_;
    HANDLE stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread pipeThread_;
    HWND editor_ = nullptr;   // the frontend's window: views stay below it
    bool hidden_ = false;     // every view hidden (the show/hide shortcut, through the frontend)
    int focus_ = -1;          // seat with the PC's keyboard and mouse; -1 = not told (show every view)
    std::vector<int> deskTurns_; // shared desks: whose turn each is (CompositorDesks; not told = the Desktop's)
public:
    HANDLE owner_ = nullptr;  // --owner: exit when this process exits
private:
};

static Compositor* g_comp;

bool Compositor::Init(const std::string& configPath)
{
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = ViewProc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"MultiseatCompositorView";
    RegisterClassExW(&wc);
    WNDCLASSEXW mc = { sizeof(mc) };
    mc.lpfnWndProc = MsgProc;
    mc.hInstance = g_inst;
    mc.lpszClassName = L"MultiseatCompositorMsg";
    RegisterClassExW(&mc);
    g_msgWnd = CreateWindowExW(0, mc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_inst, nullptr);
    // The shortcuts (show/hide the screens, next seat) are caught by the input filter and the
    // frontend; the frontend tells us what to show (CompositorHideViews, CompositorFocus).

    fallback_ = std::make_shared<Gpu>();
    if (!fallback_->Create(nullptr)) { Log("no D3D11 device"); return false; }
    for (int i = 0; i < kMaxSeats * kMaxSeatMonitors; ++i) {
        sources_[i] = std::make_unique<Source>();
        sources_[i]->seat = i / kMaxSeatMonitors;
        sources_[i]->monitor = i % kMaxSeatMonitors;
    }

    if (!configPath.empty()) {
        std::string text, err;
        Config c;
        if (!ReadFileUtf8(configPath, text) || !ParseConfig(text, c, err)) { Log("cannot read %s %s", configPath.c_str(), err.c_str()); return false; }
        for (int s = 0; s < kMaxSeats; ++s) accounts_[s] = c.seats[s].account;
        ApplyLayout(c.display);
        Log("layout from %s: %zu view(s)", configPath.c_str(), c.display.views.size());
    }

    // The control pipe also makes this the only compositor in the session.
    DWORD session = 0, err = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    HANDLE first = PipeChannel::CreateServerInstance(CompositorPipeName(session).c_str(), true, &err);
    if (first == INVALID_HANDLE_VALUE || !first) {
        Log("another compositor is already running in session %lu (error %lu)", session, err);
        return false;
    }
    // PipeThread takes over the first instance through client_.
    {
        std::lock_guard<std::mutex> lock(clientMu_);
        client_ = std::make_unique<PipeChannel>(first);
    }
    pipeThread_ = std::thread([this] { PipeThread(); });
    Log("compositor ready (session %lu); control pipe %s", session, Utf8(CompositorPipeName(session)).c_str());
    return true;
}

void Compositor::PipeThread()
{
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const std::wstring name = CompositorPipeName(session);
    PipeChannel* ch;
    {
        std::lock_guard<std::mutex> lock(clientMu_);
        ch = client_.get();
    }
    for (;;) {
        // Wait for a frontend on the current instance.
        if (!ch) {
            DWORD err = 0;
            HANDLE h = PipeChannel::CreateServerInstance(name.c_str(), false, &err);
            if (!h || h == INVALID_HANDLE_VALUE) { if (WaitForSingleObject(stop_, 1000) == WAIT_OBJECT_0) return; continue; }
            std::lock_guard<std::mutex> lock(clientMu_);
            client_ = std::make_unique<PipeChannel>(h);
            ch = client_.get();
        }
        if (!PipeChannel::WaitForClient(ch->handle(), stop_)) {
            if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) return;
        } else {
            PostMessageW(g_msgWnd, WM_APP_CLIENT, 0, 0);
            std::string msg;
            while (ch->Read(msg, stop_)) PostMessageW(g_msgWnd, WM_APP_PIPE, 0, (LPARAM) new std::string(std::move(msg)));
            if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) return;
        }
        std::lock_guard<std::mutex> lock(clientMu_);
        client_.reset();
        ch = nullptr;
    }
}

void Compositor::OnPipeMessage(const std::string& msg)
{
    Reader r(msg);
    switch (r.type()) {
    case MsgType::CompositorLayout: {
        const std::string text = r.str(), accounts = r.str();
        if (!r.good()) return;
        size_t start = 0;
        for (int s = 0; s < kMaxSeats; ++s) {
            const size_t bar = accounts.find('|', start);
            accounts_[s] = accounts.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
            if (bar == std::string::npos) break;
            start = bar + 1;
        }
        ApplyLayout(ParseDisplayLayout(text));
        break;
    }
    case MsgType::CompositorKvmSwitch: {
        const uint32_t group = r.u32(), view = r.u32();
        if (!r.good() || !group) return;
        if (view == 0xFFFFFFFF) {
            const int cur = ActiveKvmView(layout_, (int)group);
            for (size_t k = 1; k <= layout_.views.size(); ++k) {
                const size_t i = (cur + k) % layout_.views.size();
                if (layout_.views[i].kvmGroup == (int)group) { layout_.kvmActive[group] = (int)i; break; }
            }
        } else if (view < layout_.views.size()) {
            layout_.kvmActive[group] = (int)view;
        }
        RestackAndShow();
        SendStatus();
        break;
    }
    case MsgType::CompositorQuit: PostQuitMessage(0); break;
    case MsgType::CompositorEditor: {
        const uint64_t h = r.u64();
        if (!r.good()) return;
        editor_ = (HWND)(ULONG_PTR)h;
        RestackAndShow();
        break;
    }
    case MsgType::CompositorFocus: {
        const int seat = r.u8();
        if (!r.good()) return;
        focus_ = seat;
        // Each KVM group shows the focused seat, if it has a view there.
        for (size_t i = 0; i < layout_.views.size(); ++i)
            if (layout_.views[i].kvmGroup && layout_.views[i].seat == seat) layout_.kvmActive[layout_.views[i].kvmGroup] = (int)i;
        Log("keyboard and mouse: %s", SeatLabel(seat).c_str());
        RestackAndShow();
        SendStatus();
        break;
    }
    case MsgType::CompositorDesks: {
        std::vector<int> turns(r.u8());
        for (auto& t : turns) t = r.u8();
        if (!r.good()) return;
        deskTurns_ = std::move(turns);
        RestackAndShow();
        SendStatus();
        break;
    }
    case MsgType::CompositorHideViews: {
        const bool hide = r.u8() != 0;
        if (!r.good()) return;
        hidden_ = hide;
        Log("views %s", hidden_ ? "hidden" : "shown");
        RestackAndShow();
        SendStatus();
        break;
    }
    default: break;
    }
}

void Compositor::ApplyLayout(const DisplayLayout& layout)
{
    layout_ = layout;
    monitors_ = EnumerateMonitors();
    // Reuse windows where the view keeps its kind (monitor vs framed) and seat, so moving
    // and resizing does not recreate swap chains.
    std::vector<std::unique_ptr<View>> old = std::move(views_);
    views_.clear();
    for (size_t i = 0; i < layout_.views.size(); ++i) {
        const DisplayView& d = layout_.views[i];
        std::unique_ptr<View> v;
        for (auto& o : old) {
            if (o && o->cfg.seat == d.seat && o->cfg.IsWindow() == d.IsWindow()) { v = std::move(o); break; }
        }
        if (!v) v = std::make_unique<View>();
        v->cfg = d;
        v->index = (int)i;
        views_.push_back(std::move(v));
    }
    old.clear(); // destroys the windows of removed views
    RefreshSources();
    for (auto& v : views_) PlaceView(*v);
    RestackAndShow();
    for (auto& v : views_) Render(*v);
    SendStatus();
}

// Same identity as the frontend: the monitor's PnP instance ID, or its GDI name without one.
static const MonitorInfo* FindMonitor(const std::vector<MonitorInfo>& mons, const std::string& id)
{
    for (const auto& m : mons)
        if (EqualsI(m.instanceId.empty() ? m.gdiName : m.instanceId, id)) return &m;
    return nullptr;
}

void Compositor::PlaceView(View& v)
{
    RECT r;
    DWORD style, ex;
    wchar_t title[64];
    swprintf_s(title, L"%s", Wide(SeatLabel(v.cfg.seat)).c_str());
    if (v.cfg.IsWindow()) {
        style = WS_OVERLAPPEDWINDOW;
        ex = 0;
        r = { v.cfg.winX, v.cfg.winY, v.cfg.winX + v.cfg.winW, v.cfg.winY + v.cfg.winH };
        v.state = v.state == ViewState::NoMonitor ? ViewState::NoSession : v.state;
    } else {
        const MonitorInfo* m = FindMonitor(monitors_, v.cfg.monitor);
        if (!m) { v.state = ViewState::NoMonitor; if (v.hwnd) ShowWindow(v.hwnd, SW_HIDE); return; }
        if (v.state == ViewState::NoMonitor) v.state = ViewState::NoSession;
        const float mw = (float)(m->rect.right - m->rect.left), mh = (float)(m->rect.bottom - m->rect.top);
        r.left = m->rect.left + (LONG)lroundf(v.cfg.x * mw);
        r.top = m->rect.top + (LONG)lroundf(v.cfg.y * mh);
        r.right = m->rect.left + (LONG)lroundf((v.cfg.x + v.cfg.w) * mw);
        r.bottom = m->rect.top + (LONG)lroundf((v.cfg.y + v.cfg.h) * mh);
        style = WS_POPUP;
        ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    }
    if (!v.hwnd) {
        v.hwnd = CreateWindowExW(ex, L"MultiseatCompositorView", title, style, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr,
                                 nullptr, g_inst, &v);
        v.swapChain.Reset();
        v.rtv.Reset();
    } else {
        SetWindowTextW(v.hwnd, title);
        SetWindowLongPtrW(v.hwnd, GWLP_USERDATA, (LONG_PTR)&v);
        RECT cur;
        GetWindowRect(v.hwnd, &cur);
        if (!EqualRect(&cur, &r) && !v.moving)
            SetWindowPos(v.hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void Compositor::RestackAndShow()
{
    for (auto& v : views_) {
        if (!v->hwnd || v->state == ViewState::NoMonitor) continue;
        const int active = ActiveKvmView(layout_, v->cfg.kvmGroup);
        const bool deskTurn = v->cfg.desk <= 0 || (v->cfg.desk <= (int)deskTurns_.size() && deskTurns_[v->cfg.desk - 1] == v->cfg.seat);
        v->shown = !hidden_ && v->cfg.seat > 0 && (v->cfg.kvmGroup == 0 || active == v->index) &&
                   (!v->cfg.focusOnly || focus_ < 0 || focus_ == v->cfg.seat) && deskTurn;
        if (!v->shown) ShowWindow(v->hwnd, SW_HIDE);
    }
    // With an editor registered, views go just below it (front to back, each one after the
    // previous), so the editor can never be covered. Otherwise back to front, each topmost
    // window placed last ends up above the others.
    const bool below = editor_ && IsWindow(editor_);
    HWND after = editor_;
    const int n = (int)views_.size();
    for (int k = 0; k < n; ++k) {
        View& v = *views_[below ? n - 1 - k : k];
        if (!v.hwnd || !v.shown || v.state == ViewState::NoMonitor) continue;
        if (v.cfg.IsWindow()) {
            if (!IsWindowVisible(v.hwnd)) ShowWindow(v.hwnd, SW_SHOWNOACTIVATE);
        } else {
            SetWindowPos(v.hwnd, below ? after : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (below) after = v.hwnd;
        }
        Render(v);
    }
}

void CALLBACK Compositor::OnForeground(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
{
    if (g_comp) g_comp->foregroundChanged_ = true;
}

void Compositor::KeepAboveTaskbar()
{
    if (hidden_) return;
    std::vector<HWND> bars;
    EnumWindows([](HWND h, LPARAM p) -> BOOL {
        wchar_t cls[32];
        if (IsWindowVisible(h) && GetClassNameW(h, cls, 32) && (!wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd")))
            ((std::vector<HWND>*)p)->push_back(h);
        return TRUE;
    }, (LPARAM)&bars);
    for (auto& v : views_) {
        if (!v->hwnd || !v->shown || v->cfg.IsWindow() || v->state == ViewState::NoMonitor || !IsWindowVisible(v->hwnd)) continue;
        RECT vr;
        GetWindowRect(v->hwnd, &vr);
        for (HWND bar : bars) {
            RECT br, both;
            if (!GetWindowRect(bar, &br) || !IntersectRect(&both, &vr, &br)) continue;
            bool barAbove = false; // is the taskbar higher in the z-order than the view?
            for (HWND h = GetWindow(v->hwnd, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV))
                if (h == bar) { barAbove = true; break; }
            if (!barAbove) continue;
            // Just above the taskbar: whatever is above it (notices, the editor) stays above the view.
            HWND above = GetWindow(bar, GW_HWNDPREV);
            SetWindowPos(v->hwnd, above ? above : HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

void Compositor::RefreshSources()
{
    bool used[kMaxSeats * kMaxSeatMonitors] = {};
    for (auto& v : views_)
        if (Source* src = SourceFor(v->cfg)) used[src->seat * kMaxSeatMonitors + src->monitor] = true;
    uint32_t sessionOf[kMaxSeats] = {};
    for (int s = 0; s < kMaxSeats; ++s)
        for (int k = 0; k < kMaxSeatMonitors; ++k)
            if (used[s * kMaxSeatMonitors + k]) { sessionOf[s] = SessionForAccount(accounts_[s]); break; }
    for (int i = 0; i < kMaxSeats * kMaxSeatMonitors; ++i) {
        Source& src = *sources_[i];
        const bool wasLive = src.Live();
        src.Refresh(used[i] ? sessionOf[src.seat] : 0);
        if (src.Live() != wasLive) RenderSource(src);
    }
    for (auto& v : views_) {
        if (v->state == ViewState::NoMonitor) continue;
        const Source* src = SourceFor(v->cfg);
        v->state = !src || !src->session ? ViewState::NoSession : src->Live() ? ViewState::Live : ViewState::NoSignal;
    }
}

bool Compositor::EnsureSwapChain(View& v)
{
    const Source* src = SourceFor(v.cfg);
    std::shared_ptr<Gpu> want = src && src->gpu ? src->gpu : fallback_;
    const uint32_t wantGen = src && src->gpu ? src->gpuGen : 0;
    if (v.swapChain && v.gpu == want && v.gpuGen == wantGen) {
        if (v.resize) {
            v.resize = false;
            RECT rc;
            GetClientRect(v.hwnd, &rc);
            v.rtv.Reset();
            v.gpu->context->OMSetRenderTargets(0, nullptr, nullptr);
            if (FAILED(v.swapChain->ResizeBuffers(0, (UINT)std::max(1L, rc.right), (UINT)std::max(1L, rc.bottom), DXGI_FORMAT_UNKNOWN,
                                                  v.latencyWait ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0)))
                return false;
        }
    } else {
        v.DropSwapChain();
        v.gpu = want;
        v.gpuGen = wantGen;
        v.resize = false;
        RECT rc;
        GetClientRect(v.hwnd, &rc);
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = (UINT)std::max(1L, rc.right);
        sd.Height = (UINT)std::max(1L, rc.bottom);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        if (FAILED(v.gpu->factory->CreateSwapChainForHwnd(v.gpu->device.Get(), v.hwnd, &sd, nullptr, nullptr, &v.swapChain))) {
            sd.Flags = 0; // without the waitable object: the device's frame latency applies
            if (FAILED(v.gpu->factory->CreateSwapChainForHwnd(v.gpu->device.Get(), v.hwnd, &sd, nullptr, nullptr, &v.swapChain))) return false;
        } else {
            ComPtr<IDXGISwapChain2> sc2;
            if (SUCCEEDED(v.swapChain.As(&sc2)) && SUCCEEDED(sc2->SetMaximumFrameLatency(1))) v.latencyWait = sc2->GetFrameLatencyWaitableObject();
        }
        v.gpu->factory->MakeWindowAssociation(v.hwnd, DXGI_MWA_NO_ALT_ENTER);
    }
    if (!v.rtv) {
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(v.swapChain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
        if (FAILED(v.gpu->device->CreateRenderTargetView(back.Get(), nullptr, &v.rtv))) return false;
    }
    return true;
}

void Compositor::Render(View& v)
{
    if (!v.hwnd || !v.shown || v.state == ViewState::NoMonitor) return;
    if (!EnsureSwapChain(v)) return;
    // Never block: if this view's monitor has not taken its last frame yet, skip this one (so
    // one monitor never delays the others and the newest frame always wins).
    if (v.latencyWait && WaitForSingleObject(v.latencyWait, 0) != WAIT_OBJECT_0) { ++v.skipped; return; }
    Gpu& g = *v.gpu;
    DXGI_SWAP_CHAIN_DESC1 sd;
    v.swapChain->GetDesc1(&sd);
    Source* src = SourceFor(v.cfg);
    const multiseat::Rgb& sc = kSeatColors[std::clamp(v.cfg.seat, 0, kMaxSeats - 1)];
    const float c[3] = { sc.r, sc.g, sc.b };
    LONG64 published = 0;
    bool drew = false;
    if (src && src->gpu.get() == &g && src->EnsureRing() && src->header->Latest >= 0) {
        const LONG i = src->header->Latest;
        published = src->header->PublishQpc;
        Source::Slot& s = src->ring[i % MSSF_RING];
        if (s.mutex && s.mutex->AcquireSync(0, 50) == S_OK) {
            const float fw = (float)src->header->Width, fh = (float)src->header->Height, bw = (float)sd.Width, bh = (float)sd.Height;
            D3D11_VIEWPORT vp = { 0, 0, bw, bh, 0, 1 };
            if (v.cfg.fit != ViewFit::Stretch) {
                const float scale = v.cfg.fit == ViewFit::Letterbox ? std::min(bw / fw, bh / fh) : std::max(bw / fw, bh / fh);
                vp = { (bw - fw * scale) / 2, (bh - fh * scale) / 2, fw * scale, fh * scale, 0, 1 };
            }
            const float black[4] = { 0, 0, 0, 1 };
            g.context->ClearRenderTargetView(v.rtv.Get(), black);
            g.context->OMSetRenderTargets(1, v.rtv.GetAddressOf(), nullptr);
            g.context->RSSetViewports(1, &vp);
            g.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            g.context->IASetInputLayout(nullptr);
            g.context->VSSetShader(g.vs.Get(), nullptr, 0);
            g.context->PSSetShader(g.ps.Get(), nullptr, 0);
            g.context->PSSetShaderResources(0, 1, s.srv.GetAddressOf());
            g.context->PSSetSamplers(0, 1, g.sampler.GetAddressOf());
            g.context->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr;
            g.context->PSSetShaderResources(0, 1, &none);
            s.mutex->ReleaseSync(0);
            drew = true;
        }
    }
    if (!drew) {
        // No picture: dark tile with a seat-coloured border (striped if the monitor's seat has
        // no session at all), so an empty view is still visible and identifiable.
        const float bg[4] = { c[0] * 0.08f, c[1] * 0.08f, c[2] * 0.08f, 1 };
        const float edge[4] = { c[0] * 0.8f, c[1] * 0.8f, c[2] * 0.8f, 1 };
        g.context->ClearRenderTargetView(v.rtv.Get(), edge);
        const LONG b = (LONG)std::max(4u, std::min(sd.Width, sd.Height) / 60);
        const D3D11_RECT inner = { b, b, (LONG)sd.Width - b, (LONG)sd.Height - b };
        g.context->ClearView(v.rtv.Get(), bg, &inner, 1);
        if (v.state == ViewState::NoSession) {
            const LONG bandH = std::max(8L, (LONG)sd.Height / 40);
            for (LONG y = (LONG)sd.Height / 2 - bandH * 3; y < (LONG)sd.Height / 2 + bandH * 3; y += bandH * 2) {
                const D3D11_RECT band = { b * 4, y, (LONG)sd.Width - b * 4, y + bandH };
                g.context->ClearView(v.rtv.Get(), edge, &band, 1);
            }
        }
    }
    // With the waitable object the queue has room (checked above), so a plain present cannot
    // stall, and the wait's count is always used. Without it: skip if the queue is full.
    const HRESULT pr = v.swapChain->Present(0, v.latencyWait ? 0 : DXGI_PRESENT_DO_NOT_WAIT);
    if (pr == DXGI_ERROR_WAS_STILL_DRAWING) { ++v.skipped; return; }
    if (drew && published) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double ms = (double)(now.QuadPart - published) * 1000.0 / (double)g_qpf.QuadPart;
        if (ms < 1000) { v.latSum += ms; v.latMax = std::max(v.latMax, ms); ++v.frames; }
    }
}

// A view's drawable size in pixels: its rectangle on the monitor, or a framed window's
// client area.
bool Compositor::ViewPixels(const DisplayView& v, int& w, int& h, int& hz) const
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

// Keep each seat's display driver in step with the layout: as many monitors as the seat's
// views use, each at its view's size. Applied once the layout has been stable for 0.6 s (not
// on every step of a drag), and again whenever the seat gets a new session.
void Compositor::UpdateSeatDisplays()
{
    const ULONGLONG now = GetTickCount64();
    for (int s = 0; s < kMaxSeats; ++s) {
        SeatDisplayState& d = seatDisplays_[s];
        auto specs = SeatMonitorSpecs(layout_, s, [this](const DisplayView& v, int& w, int& h, int& hz) { return ViewPixels(v, w, h, hz); });
        if (!(specs == d.wanted)) { d.wanted = specs; d.changedAt = now; }
        if (d.wanted.empty()) continue;
        uint32_t session = 0;
        for (int k = 0; k < kMaxSeatMonitors && !session; ++k) session = sources_[s * kMaxSeatMonitors + k]->session;
        if (!session || session >= MSSF_TEST_SESSION_BASE) continue; // no seat session / a test source
        // The seat display can be recreated within the same session (a seat put back after
        // another seat's sign-in gets a new connection, which starts at the provider's default
        // size): frames at another size than applied for 3 s mean the monitors must be sent again.
        bool sizeOff = false;
        for (size_t k = 0; k < d.applied.size() && k < (size_t)kMaxSeatMonitors; ++k) {
            const Source& src = *sources_[s * kMaxSeatMonitors + k];
            if (src.Live() && (src.header->Width != (ULONG)d.applied[k].width || src.header->Height != (ULONG)d.applied[k].height)) sizeOff = true;
        }
        if (!sizeOff) d.mismatchSince = 0;
        else if (!d.mismatchSince) d.mismatchSince = now;
        const bool resend = sizeOff && now - d.mismatchSince > 3000;
        if (d.wanted == d.applied && session == d.appliedSession && !resend) continue;
        if (now - d.changedAt < 600 || now < d.nextTry) continue;
        if (resend) {
            Log("%s: frames are not at the size sent to its display; sending its monitors again", SeatLabel(s).c_str());
            d.mismatchSince = 0;
            d.nextTry = now + 5000;
        }
        if (SendSeatMonitors(s, session, d.wanted)) {
            d.applied = d.wanted;
            d.appliedSession = session;
        } else {
            d.nextTry = now + 3000;
        }
    }
}

// The seat display only accepts session 0 (termsrv, the service), so the service sends the
// monitor list for us (MsgType::SetSeatMonitors; it finds the seat's session itself).
bool Compositor::SendSeatMonitors(int seat, uint32_t session, const std::vector<SeatMonitorSpec>& specs)
{
    if (!service_) {
        DWORD e = 0;
        service_ = PipeChannel::Connect(kServicePipeName, &e);
        if (!service_) { Log("%s: the Splitseat service is not running (error %lu)", SeatLabel(seat).c_str(), e); return false; }
        Writer hello(MsgType::Hello);
        hello.u32(kProtocolVersion);
        hello.u8((uint8_t)ClientRole::Tool);
        hello.str("compositor");
        std::string welcome;
        if (!service_->Write(hello.data()) || !service_->Read(welcome, nullptr, 3000) || Reader(welcome).type() != MsgType::Welcome) {
            Log("%s: the service did not answer", SeatLabel(seat).c_str());
            service_.reset();
            return false;
        }
    }
    Writer w(MsgType::SetSeatMonitors);
    w.u8((uint8_t)seat);
    const size_t count = std::min<size_t>(specs.size(), MSSD_MAX_MONITORS);
    w.u8((uint8_t)count);
    std::string desc;
    for (size_t k = 0; k < count; ++k) {
        w.u32((uint32_t)specs[k].width);
        w.u32((uint32_t)specs[k].height);
        w.u32((uint32_t)specs[k].hz);
        desc += (k ? " + " : "") + std::to_string(specs[k].width) + "x" + std::to_string(specs[k].height) + "@" + std::to_string(specs[k].hz);
    }
    std::string reply;
    if (!service_->Write(w.data()) || !service_->Read(reply, nullptr, 8000)) {
        Log("%s: no answer from the service", SeatLabel(seat).c_str());
        service_.reset();
        return false;
    }
    Reader r(reply);
    if (r.type() == MsgType::Error) { Log("%s (session %lu): monitors %s: %s", SeatLabel(seat).c_str(), session, desc.c_str(), r.str().c_str()); return false; }
    Log("%s (session %lu): monitors %s", SeatLabel(seat).c_str(), session, desc.c_str());
    return true;
}

void Compositor::RenderSeat(int seat)
{
    for (auto& v : views_)
        if (v->cfg.seat == seat) Render(*v);
}

void Compositor::RenderSource(const Source& src)
{
    for (auto& v : views_)
        if (SourceFor(v->cfg) == &src) Render(*v);
}

void Compositor::SendStatus()
{
    static ULONGLONG last = GetTickCount64();
    const ULONGLONG now = GetTickCount64();
    const double secs = std::max(0.001, (double)(now - last) / 1000.0);
    last = now;
    Writer w(MsgType::CompositorStatus);
    w.u32((uint32_t)views_.size());
    for (auto& v : views_) {
        const Source* src = SourceFor(v->cfg);
        if (v->frames) {
            v->fps = (float)(v->frames / secs);
            v->latAvgReported = (float)(v->latSum / v->frames);
            v->latMaxReported = (float)v->latMax;
        } else if (secs > 0.4) {
            v->fps = 0;
        }
        v->frames = 0; v->latSum = 0; v->latMax = 0;
        w.u32((uint32_t)v->index);
        w.u8((uint8_t)v->state);
        w.u32(src ? src->session : 0);
        w.u32(src && src->header ? src->header->Width : 0);
        w.u32(src && src->header ? src->header->Height : 0);
        w.u32((uint32_t)(v->fps * 10));
        w.u32((uint32_t)(v->latAvgReported * 1000));
        w.u32((uint32_t)(v->latMaxReported * 1000));
        w.u64(src && src->header ? (uint64_t)src->header->Dropped : 0);
        w.u8(v->shown ? 1 : 0);
    }
    w.u8(hidden_ ? 1 : 0); // after the list: every view hidden
    std::lock_guard<std::mutex> lock(clientMu_);
    if (client_) client_->Write(w.data(), 200);
}

void Compositor::Run()
{
    ULONGLONG nextRefresh = 0, nextStatus = 0;
    const HWINEVENTHOOK fgHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, &Compositor::OnForeground, 0, 0,
                                                 WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (foregroundChanged_ || now >= nextTaskbarCheck_) {
            foregroundChanged_ = false;
            nextTaskbarCheck_ = now + 250;
            KeepAboveTaskbar();
        }
        if (now >= nextRefresh) {
            nextRefresh = now + 1500;
            RefreshSources();
        }
        if (now >= nextStatus) {
            nextStatus = now + 500;
            SendStatus();
        }
        UpdateSeatDisplays();
        std::vector<HANDLE> waits;
        std::vector<int> seatOf; // index into sources_
        for (int i = 0; i < kMaxSeats * kMaxSeatMonitors; ++i)
            if (sources_[i]->event) { waits.push_back(sources_[i]->event); seatOf.push_back(i); }
        // One wait takes at most MAXIMUM_WAIT_OBJECTS - 1 handles besides the message queue. With more
        // live seat monitors than that (many seats with several monitors each), every frame event is
        // checked without blocking and the wait covers only the owner and messages, 1 ms at most.
        DWORD timeout = 100;
        if (waits.size() + 1 > MAXIMUM_WAIT_OBJECTS - 1) {
            for (size_t k = 0; k < waits.size(); ++k)
                if (WaitForSingleObject(waits[k], 0) == WAIT_OBJECT_0) {
                    Source& src = *sources_[seatOf[k]];
                    const bool wasLive = src.Live();
                    src.EnsureRing();
                    if (src.Live() != wasLive) RefreshSources();
                    RenderSource(src);
                }
            waits.clear();
            seatOf.clear();
            timeout = 1;
        }
        if (owner_) waits.push_back(owner_); // last: the process that started us
        const DWORD r = MsgWaitForMultipleObjectsEx((DWORD)waits.size(), waits.empty() ? nullptr : waits.data(), timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (owner_ && r == WAIT_OBJECT_0 + waits.size() - 1) {
            Log("the program that started the compositor has exited; closing every view");
            PostQuitMessage(0);
        } else if (r < WAIT_OBJECT_0 + seatOf.size()) {
            Source& src = *sources_[seatOf[r - WAIT_OBJECT_0]];
            const bool wasLive = src.Live();
            src.EnsureRing();
            if (src.Live() != wasLive) RefreshSources();
            RenderSource(src);
        }
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) { if (fgHook) UnhookWinEvent(fgHook); SetEvent(stop_); { std::lock_guard<std::mutex> lock(clientMu_); if (client_) client_->Close(); } pipeThread_.join(); return; }
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}

LRESULT CALLBACK Compositor::MsgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_APP_PIPE: {
        std::unique_ptr<std::string> m((std::string*)lp);
        g_comp->OnPipeMessage(*m);
        return 0;
    }
    case WM_APP_CLIENT: Log("frontend connected"); g_comp->SendStatus(); return 0;
    case WM_DISPLAYCHANGE:
        g_comp->ApplyLayout(g_comp->layout_);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK Compositor::ViewProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
    View* v = (View*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_SIZE:
        if (v) { v->resize = true; g_comp->Render(*v); }
        return 0;
    case WM_SIZING:
        // A framed window with a fixed resolution and "keep aspect": its client area keeps the
        // resolution's aspect ratio while its frame is dragged (the opposite edge stays put).
        if (v && v->cfg.IsWindow() && v->cfg.KeepsAspect()) {
            RECT* r = (RECT*)lp;
            RECT frame = { 0, 0, 0, 0 };
            AdjustWindowRectEx(&frame, (DWORD)GetWindowLongPtrW(hwnd, GWL_STYLE), FALSE, (DWORD)GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
            const long fw = frame.right - frame.left, fh = frame.bottom - frame.top;
            const double a = (double)v->cfg.resW / v->cfg.resH;
            long cw = std::max(1L, (r->right - r->left) - fw), ch = std::max(1L, (r->bottom - r->top) - fh);
            if (wp == WMSZ_LEFT || wp == WMSZ_RIGHT) ch = lround(cw / a);
            else if (wp == WMSZ_TOP || wp == WMSZ_BOTTOM) cw = lround(ch * a);
            else if (cw / a > ch) ch = lround(cw / a); // corner: the side that moved further wins
            else cw = lround(ch * a);
            if (wp == WMSZ_LEFT || wp == WMSZ_TOPLEFT || wp == WMSZ_BOTTOMLEFT) r->left = r->right - (cw + fw);
            else r->right = r->left + cw + fw;
            if (wp == WMSZ_TOP || wp == WMSZ_TOPLEFT || wp == WMSZ_TOPRIGHT) r->top = r->bottom - (ch + fh);
            else r->bottom = r->top + ch + fh;
            return TRUE;
        }
        break;
    case WM_ENTERSIZEMOVE: if (v) v->moving = true; return 0;
    case WM_EXITSIZEMOVE:
        if (v) {
            v->moving = false;
            RECT r;
            GetWindowRect(hwnd, &r);
            if (v->index < (int)g_comp->layout_.views.size()) {
                DisplayView& d = g_comp->layout_.views[v->index];
                d.winX = r.left; d.winY = r.top; d.winW = r.right - r.left; d.winH = r.bottom - r.top;
                v->cfg = d;
            }
            Writer w(MsgType::CompositorWindowMoved);
            w.u32((uint32_t)v->index);
            w.u32((uint32_t)r.left); w.u32((uint32_t)r.top); w.u32((uint32_t)(r.right - r.left)); w.u32((uint32_t)(r.bottom - r.top));
            std::lock_guard<std::mutex> lock(g_comp->clientMu_);
            if (g_comp->client_) g_comp->client_->Write(w.data(), 200);
        }
        return 0;
    case WM_MOUSEACTIVATE:
        if (v && !v->cfg.IsWindow()) return MA_NOACTIVATE;
        break;
    case WM_CLOSE: return 0; // views close from the layout, not by the user
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int wmain(int argc, wchar_t** argv)
{
    QueryPerformanceFrequency(&g_qpf);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_inst = GetModuleHandleW(nullptr);
    std::string configPath;
    DWORD owner = 0;
    for (int a = 1; a < argc; ++a) {
        if (!wcscmp(argv[a], L"--config") && a + 1 < argc) configPath = Utf8(argv[++a]);
        else if (!wcscmp(argv[a], L"--owner") && a + 1 < argc) owner = (DWORD)_wtoi(argv[++a]);
        else { printf("usage: MultiseatCompositor [--config <file.mscfg>] [--owner <pid>]\n"); return 2; }
    }
    Compositor comp;
    g_comp = &comp;
    if (owner) {
        comp.owner_ = OpenProcess(SYNCHRONIZE, FALSE, owner);
        if (!comp.owner_) { printf("process %lu is not running\n", owner); return 1; }
    }
    if (!comp.Init(configPath)) return 1;
    comp.Run();
    return 0;
}
