// MultiseatSeatView: the compositor (first cut). Shows seat sessions' frames, published by
// MultiseatSeatDisplay (shared/include/multiseat/seatframes.h), on physical monitors.
//
//   MultiseatSeatView                 every seat session found, each in a window (test mode)
//   MultiseatSeatView 5 7             sessions 5 and 7 in windows
//   MultiseatSeatView 5@2             session 5 full screen on monitor 2 (borderless; with the
//                                     flip model Windows can scan it out directly)
//   MultiseatSeatView --monitors      list monitors
//
// Runs in the console session (it needs the console's desktop and monitors). Each frame is
// drawn as soon as the driver announces it: wait on the seat's event, take the newest shared
// texture, scale it into the back buffer, present. The window title shows frames per second,
// the time from the driver publishing a frame to our Present returning, and dropped frames.
#include <windows.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <multiseat/seatframes.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

static LARGE_INTEGER g_qpf;

// ------------------------------------------------------------------ monitors
static std::vector<RECT> Monitors()
{
    std::vector<RECT> list;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(m, &mi);
        reinterpret_cast<std::vector<RECT>*>(p)->push_back(mi.rcMonitor);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&list));
    return list;
}

// ------------------------------------------------------------------ shaders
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

// ------------------------------------------------------------------ one seat
struct Seat {
    ULONG session = 0;
    int monitor = 0; // 1-based; 0 = window
    HWND hwnd = nullptr;
    HANDLE section = nullptr, event = nullptr;
    const MSSF_HEADER* header = nullptr;

    ComPtr<ID3D11Device1> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    LUID adapter = {};
    bool resize = false;

    struct Slot { ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<IDXGIKeyedMutex> mutex; };
    Slot ring[MSSF_RING];
    LONG generation = 0;

    // stats for the title
    ULONGLONG statFrames = 0, statStart = 0;
    double latencySum = 0, latencyMax = 0;
    LONG64 lastFrameCount = 0;

    ~Seat()
    {
        if (header) UnmapViewOfFile(header);
        if (section) CloseHandle(section);
        if (event) CloseHandle(event);
        if (hwnd) DestroyWindow(hwnd);
    }

    // Map the driver's header and event; false while the seat has no display yet.
    bool Open()
    {
        wchar_t name[96];
        swprintf_s(name, MSSF_SECTION_FMT, session);
        section = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (!section) return false;
        header = static_cast<const MSSF_HEADER*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, sizeof(MSSF_HEADER)));
        swprintf_s(name, MSSF_EVENT_FMT, session);
        event = OpenEventW(SYNCHRONIZE, FALSE, name);
        if (!header || !event || header->Magic != MSSF_MAGIC || header->Version != MSSF_VERSION) {
            printf("session %lu: frame header not usable (error %lu)\n", session, GetLastError());
            return false;
        }
        return true;
    }

    bool CreateWindowFor(HINSTANCE inst)
    {
        wchar_t title[64];
        swprintf_s(title, L"Seat session %lu", session);
        DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE, ex = 0;
        RECT r = { 0, 0, 960, 540 };
        int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w, h;
        if (monitor > 0) {
            const auto mons = Monitors();
            if (monitor > (int)mons.size()) { printf("session %lu: there is no monitor %d\n", session, monitor); return false; }
            r = mons[monitor - 1];
            style = WS_POPUP | WS_VISIBLE;
            ex = WS_EX_TOPMOST;
            x = r.left; y = r.top; w = r.right - r.left; h = r.bottom - r.top;
        } else {
            AdjustWindowRectEx(&r, style, FALSE, ex);
            w = r.right - r.left; h = r.bottom - r.top;
        }
        hwnd = CreateWindowExW(ex, L"MultiseatSeatView", title, style, x, y, w, h, nullptr, nullptr, inst, this);
        return hwnd != nullptr;
    }

    bool CreateDevice()
    {
        ComPtr<IDXGIFactory6> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
        ComPtr<IDXGIAdapter1> dxgiAdapter;
        HRESULT hr = factory->EnumAdapterByLuid(header->Adapter, IID_PPV_ARGS(&dxgiAdapter));
        if (FAILED(hr)) { printf("session %lu: the frames' adapter is not available here: 0x%08lx\n", session, hr); return false; }
        DXGI_ADAPTER_DESC1 ad;
        dxgiAdapter->GetDesc1(&ad);
        ComPtr<ID3D11Device> dev;
        hr = D3D11CreateDevice(dxgiAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                               &dev, nullptr, &context);
        if (FAILED(hr) || FAILED(dev.As(&device))) { printf("session %lu: D3D11CreateDevice failed 0x%08lx\n", session, hr); return false; }
        adapter = header->Adapter;
        printf("session %lu: rendering on '%ls'\n", session, ad.Description);

        RECT rc;
        GetClientRect(hwnd, &rc);
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = (UINT)std::max(1L, rc.right);
        sd.Height = (UINT)std::max(1L, rc.bottom);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc = { 1, 0 };
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        hr = factory->CreateSwapChainForHwnd(device.Get(), hwnd, &sd, nullptr, nullptr, &swapChain);
        if (FAILED(hr)) { printf("session %lu: CreateSwapChainForHwnd failed 0x%08lx\n", session, hr); return false; }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        if (!CreateTarget()) return false;

        ComPtr<ID3DBlob> vsb, psb, err;
        if (FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vsb, &err)) ||
            FAILED(D3DCompile(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &psb, &err))) {
            printf("shader: %s\n", err ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
        device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
        D3D11_SAMPLER_DESC smp = {};
        smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        smp.MaxLOD = D3D11_FLOAT32_MAX;
        device->CreateSamplerState(&smp, &sampler);
        return vs && ps && sampler;
    }

    bool CreateTarget()
    {
        rtv.Reset();
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
        return SUCCEEDED(device->CreateRenderTargetView(back.Get(), nullptr, &rtv));
    }

    bool OpenRing(LONG gen)
    {
        for (auto& s : ring) s = Slot();
        generation = 0;
        for (ULONG i = 0; i < MSSF_RING; ++i) {
            wchar_t name[96];
            swprintf_s(name, MSSF_TEXTURE_FMT, session, (ULONG)gen, i);
            HRESULT hr = device->OpenSharedResourceByName(name, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&ring[i].tex));
            if (SUCCEEDED(hr)) hr = ring[i].tex.As(&ring[i].mutex);
            if (SUCCEEDED(hr)) hr = device->CreateShaderResourceView(ring[i].tex.Get(), nullptr, &ring[i].srv);
            if (FAILED(hr)) { printf("session %lu: cannot open %ls: 0x%08lx\n", session, name, hr); return false; }
        }
        generation = gen;
        printf("session %lu: frames %lux%lu (generation %ld)\n", session, header->Width, header->Height, gen);
        return true;
    }

    // Draw the newest frame and present it.
    void Render()
    {
        if (resize) {
            resize = false;
            RECT rc;
            GetClientRect(hwnd, &rc);
            rtv.Reset();
            context->OMSetRenderTargets(0, nullptr, nullptr);
            swapChain->ResizeBuffers(0, (UINT)std::max(1L, rc.right), (UINT)std::max(1L, rc.bottom), DXGI_FORMAT_UNKNOWN, 0);
            CreateTarget();
        }
        const LONG gen = header->Generation;
        if (!gen) return;
        if (gen != generation && !OpenRing(gen)) return;
        const LONG i = header->Latest;
        if (i < 0 || i >= (LONG)MSSF_RING) return;
        const LONG64 published = header->PublishQpc;
        Slot& s = ring[i];
        if (s.mutex->AcquireSync(0, 100) != S_OK) return;

        DXGI_SWAP_CHAIN_DESC1 sd;
        swapChain->GetDesc1(&sd);
        // Letterbox: keep the seat's aspect ratio.
        const float fw = (float)header->Width, fh = (float)header->Height, bw = (float)sd.Width, bh = (float)sd.Height;
        const float scale = std::min(bw / fw, bh / fh);
        D3D11_VIEWPORT vp = { (bw - fw * scale) / 2, (bh - fh * scale) / 2, fw * scale, fh * scale, 0, 1 };
        const float black[4] = { 0, 0, 0, 1 };
        context->ClearRenderTargetView(rtv.Get(), black);
        context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        context->RSSetViewports(1, &vp);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->PSSetShader(ps.Get(), nullptr, 0);
        context->PSSetShaderResources(0, 1, s.srv.GetAddressOf());
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        context->Draw(3, 0);
        ID3D11ShaderResourceView* none = nullptr;
        context->PSSetShaderResources(0, 1, &none);
        s.mutex->ReleaseSync(0);
        swapChain->Present(0, 0);

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double ms = (double)(now.QuadPart - published) * 1000.0 / (double)g_qpf.QuadPart;
        latencySum += ms;
        if (ms > latencyMax) latencyMax = ms;
        ++statFrames;
        UpdateTitle();
    }

    void UpdateTitle()
    {
        const ULONGLONG t = GetTickCount64();
        if (!statStart) statStart = t;
        if (t - statStart < 1000) return;
        const double secs = (double)(t - statStart) / 1000.0;
        wchar_t title[160];
        swprintf_s(title, L"Seat session %lu - %lux%lu  %.0f fps  latency %.1f ms avg / %.1f max  dropped %lld", session, header->Width,
                   header->Height, statFrames / secs, statFrames ? latencySum / statFrames : 0.0, latencyMax, header->Dropped);
        SetWindowTextW(hwnd, title);
        statStart = t; statFrames = 0; latencySum = 0; latencyMax = 0;
    }
};

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
    Seat* seat = (Seat*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_SIZE: if (seat) seat->resize = true; return 0;
    case WM_KEYDOWN: if (wp == VK_ESCAPE) { DestroyWindow(hwnd); } return 0;
    case WM_DESTROY: if (seat) seat->hwnd = nullptr; return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------ main
int wmain(int argc, wchar_t** argv)
{
    QueryPerformanceFrequency(&g_qpf);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"MultiseatSeatView";
    RegisterClassExW(&wc);

    struct Want { ULONG session; int monitor; };
    std::vector<Want> wants;
    bool discover = argc < 2;
    for (int a = 1; a < argc; ++a) {
        if (!wcscmp(argv[a], L"--monitors")) {
            const auto mons = Monitors();
            for (size_t i = 0; i < mons.size(); ++i)
                printf("monitor %zu: %ld,%ld %ldx%ld\n", i + 1, mons[i].left, mons[i].top, mons[i].right - mons[i].left, mons[i].bottom - mons[i].top);
            return 0;
        }
        Want w = { wcstoul(argv[a], nullptr, 10), 0 };
        if (const wchar_t* at = wcschr(argv[a], L'@')) w.monitor = _wtoi(at + 1);
        if (!w.session) { printf("usage: MultiseatSeatView [session[@monitor]]... | --monitors\n"); return 2; }
        wants.push_back(w);
    }
    if (discover)
        for (ULONG s = 1; s < 64; ++s) wants.push_back({ s, 0 });

    std::vector<std::unique_ptr<Seat>> seats;
    ULONGLONG nextScan = 0;
    for (;;) {
        // Pick up seats whose display appeared (and drop ones whose window was closed).
        if (GetTickCount64() >= nextScan) {
            nextScan = GetTickCount64() + 2000;
            for (const Want& w : wants) {
                bool have = false;
                for (auto& s : seats) have |= s->session == w.session;
                if (have) continue;
                auto seat = std::make_unique<Seat>();
                seat->session = w.session;
                seat->monitor = w.monitor;
                if (!seat->Open()) continue;
                if (!seat->CreateWindowFor(inst) || !seat->CreateDevice()) continue;
                printf("session %lu: showing %s\n", w.session, w.monitor ? "full screen" : "in a window");
                seats.push_back(std::move(seat));
            }
        }
        for (size_t i = 0; i < seats.size();) {
            if (!seats[i]->hwnd) { printf("session %lu: closed\n", seats[i]->session); seats.erase(seats.begin() + i); }
            else ++i;
        }
        if (seats.empty() && !discover && nextScan && wants.empty()) return 0;

        std::vector<HANDLE> waits;
        for (auto& s : seats) waits.push_back(s->event);
        const DWORD r = MsgWaitForMultipleObjectsEx((DWORD)waits.size(), waits.data(), 500, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r < WAIT_OBJECT_0 + waits.size()) {
            seats[r - WAIT_OBJECT_0]->Render();
        } else if (r == WAIT_OBJECT_0 + waits.size()) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) return 0;
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }
        // A seat whose driver restarted gets a new adapter LUID: rebuild it on the next scan.
        for (auto& s : seats)
            if (s->header->Generation && memcmp(&s->adapter, (const void*)&s->header->Adapter, sizeof(LUID)) != 0) DestroyWindow(s->hwnd);
    }
}
