// MultiseatTestSource: a synthetic seat screen for trying the compositor and the frontend's
// Displays editor without any drivers or seat sessions.
//
//   MultiseatTestSource <N> [WxH[,WxH...]] [FPS] [--owner <pid>]
//   e.g.  MultiseatTestSource 1 1920x1080            seat 1, one monitor
//         MultiseatTestSource 2 1920x1080,1280x720   seat 2, two monitors
//
// Publishes an animated test pattern for each monitor exactly like the seat display driver
// publishes a seat's frames (shared/include/multiseat/seatframes.h), as test source N: the
// frontend shows it for seat N while "Simulate seats" is on (or for a seat whose account is
// "test:N"). The pattern makes timing visible: a bar sweeping across (smoothness, tearing), a
// row of blocks counting frames in binary (dropped frames show as jumps), the monitor's number
// as big blocks top left, and a border in the seat's colour. Objects are session-local: runs
// unelevated, in the same session as the compositor. Ctrl+C stops it; --owner stops it when
// that process exits.
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <multiseat/seatframes.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

static std::atomic<bool> g_stop{ false };

static BOOL WINAPI OnCtrl(DWORD) { g_stop = true; return TRUE; }

// One seat monitor's frames: header, event, ring of shared textures, and the canvas we draw on.
struct Output {
    ULONG monitor = 0;
    UINT width = 1920, height = 1080;
    HANDLE section = nullptr, event = nullptr;
    MSSF_HEADER* header = nullptr;
    ComPtr<ID3D11Texture2D> ring[MSSF_RING];
    ComPtr<IDXGIKeyedMutex> mutex[MSSF_RING];
    HANDLE handles[MSSF_RING] = {};
    ComPtr<ID3D11Texture2D> canvas;
    ComPtr<ID3D11RenderTargetView> rtv;
    ULONG next = 0;
    unsigned long long dropped = 0;

    bool Create(ID3D11Device* device, ULONG session, LUID adapter)
    {
        wchar_t name[96];
        MssfFormat(name, MssfName::Section, session, monitor);
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(MSSF_HEADER), name);
        if (!section) { printf("cannot create %ls: error %lu\n", name, GetLastError()); return false; }
        header = static_cast<MSSF_HEADER*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MSSF_HEADER)));
        MssfFormat(name, MssfName::Event, session, monitor);
        event = CreateEventW(nullptr, FALSE, FALSE, name);
        if (!header || !event) { printf("cannot create the header/event: error %lu\n", GetLastError()); return false; }
        header->Session = session;
        header->Monitor = monitor;
        header->Version = MSSF_VERSION;
        header->RingSize = MSSF_RING;
        InterlockedExchange(&header->Latest, -1);
        header->Magic = MSSF_MAGIC;

        const ULONG gen = ((GetTickCount() << 8) | ((GetCurrentProcessId() + monitor) & 0xFF)) & 0x7FFFFFFF;
        D3D11_TEXTURE2D_DESC t = {};
        t.Width = width;
        t.Height = height;
        t.MipLevels = 1;
        t.ArraySize = 1;
        t.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        t.SampleDesc = { 1, 0 };
        t.Usage = D3D11_USAGE_DEFAULT;
        t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        t.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        for (ULONG i = 0; i < MSSF_RING; ++i) {
            ComPtr<IDXGIResource1> res;
            HRESULT hr = device->CreateTexture2D(&t, nullptr, &ring[i]);
            if (SUCCEEDED(hr)) hr = ring[i].As(&res);
            if (SUCCEEDED(hr)) hr = ring[i].As(&mutex[i]);
            MssfFormat(name, MssfName::Texture, session, monitor, gen, i);
            if (SUCCEEDED(hr)) hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name, &handles[i]);
            if (FAILED(hr)) { printf("cannot create shared texture %lu: 0x%08lx\n", i, hr); return false; }
        }
        header->Width = width;
        header->Height = height;
        header->Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        header->Adapter = adapter;
        MemoryBarrier();
        InterlockedExchange(&header->Generation, (LONG)gen);

        D3D11_TEXTURE2D_DESC c = t;
        c.BindFlags = D3D11_BIND_RENDER_TARGET;
        c.MiscFlags = 0;
        return SUCCEEDED(device->CreateTexture2D(&c, nullptr, &canvas)) && SUCCEEDED(device->CreateRenderTargetView(canvas.Get(), nullptr, &rtv));
    }

    void Draw(ID3D11DeviceContext1* ctx, const float* col, double secs, unsigned long long frame)
    {
        const float bg[4] = { col[0] * 0.15f, col[1] * 0.15f, col[2] * 0.15f, 1 };
        const float fg[4] = { col[0], col[1], col[2], 1 };
        const float white[4] = { 1, 1, 1, 1 }, grey[4] = { 0.25f, 0.25f, 0.25f, 1 };
        const LONG W = (LONG)width, H = (LONG)height;
        ctx->ClearView(rtv.Get(), fg, nullptr, 0);
        const LONG b = H / 54;
        D3D11_RECT r = { b, b, W - b, H - b };
        ctx->ClearView(rtv.Get(), bg, &r, 1);
        for (int k = 1; k < 3; ++k) {
            D3D11_RECT gx = { W * k / 3, b, W * k / 3 + 2, H - b }, gy = { b, H * k / 3, W - b, H * k / 3 + 2 };
            ctx->ClearView(rtv.Get(), grey, &gx, 1);
            ctx->ClearView(rtv.Get(), grey, &gy, 1);
        }
        // The monitor's number: monitor+1 big blocks, top left.
        const LONG cell = H / 18;
        for (ULONG k = 0; k <= monitor; ++k) {
            D3D11_RECT nr = { b * 3 + (LONG)k * (cell + cell / 3), b * 3, b * 3 + (LONG)k * (cell + cell / 3) + cell, b * 3 + cell * 2 };
            ctx->ClearView(rtv.Get(), white, &nr, 1);
        }
        const LONG barW = W / 40;
        const LONG x = b + (LONG)(fmod(secs / 2.0, 1.0) * (double)(W - 2 * b - barW));
        D3D11_RECT bar = { x, b, x + barW, H - b };
        ctx->ClearView(rtv.Get(), white, &bar, 1);
        for (int bit = 0; bit < 16; ++bit) {
            D3D11_RECT cr = { W - b - (bit + 1) * (cell + cell / 4), H - b - cell * 2, W - b - (bit + 1) * (cell + cell / 4) + cell, H - b - cell };
            ctx->ClearView(rtv.Get(), (frame >> bit) & 1 ? fg : grey, &cr, 1);
        }
    }

    // Never waits for the consumer, like the driver.
    void Publish(ID3D11DeviceContext1* ctx)
    {
        if (mutex[next]->AcquireSync(0, 0) != S_OK) { ++dropped; InterlockedIncrement64(&header->Dropped); return; }
        ctx->CopyResource(ring[next].Get(), canvas.Get());
        mutex[next]->ReleaseSync(0);
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        InterlockedExchange64(&header->PublishQpc, q.QuadPart);
        InterlockedExchange(&header->Latest, (LONG)next);
        InterlockedIncrement64(&header->FrameCount);
        SetEvent(event);
        next = (next + 1) % MSSF_RING;
    }

    void Close()
    {
        if (header) { InterlockedExchange(&header->Latest, -1); InterlockedExchange(&header->Generation, 0); UnmapViewOfFile(header); }
        for (HANDLE h : handles) if (h) CloseHandle(h);
        if (event) CloseHandle(event);
        if (section) CloseHandle(section);
    }
};

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0); // progress shows up even when redirected
    // Trailing "--owner <pid>": stop when that process exits (the frontend that started us).
    HANDLE owner = nullptr;
    if (argc >= 3 && !wcscmp(argv[argc - 2], L"--owner")) {
        owner = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)_wtoi(argv[argc - 1]));
        if (!owner) { printf("the owner process is not running\n"); return 1; }
        argc -= 2;
    }
    if (argc < 2 || !_wtoi(argv[1])) {
        printf("usage: MultiseatTestSource <N> [WxH[,WxH...]] [FPS] [--owner <pid>]   (seat N while \"Simulate seats\" is on)\n");
        return 2;
    }
    const ULONG n = (ULONG)_wtoi(argv[1]);
    std::vector<Output> outputs;
    if (argc > 2) {
        for (const wchar_t* p = argv[2]; *p;) {
            UINT w = 0, h = 0;
            if (swscanf_s(p, L"%ux%u", &w, &h) != 2 || w < 64 || h < 64 || w > 7680 || h > 4320) { printf("bad size list\n"); return 2; }
            Output o;
            o.monitor = (ULONG)outputs.size();
            o.width = w;
            o.height = h;
            outputs.push_back(o);
            const wchar_t* comma = wcschr(p, L',');
            if (!comma || outputs.size() >= 4) break;
            p = comma + 1;
        }
    }
    if (outputs.empty()) outputs.push_back(Output{});
    UINT fps = argc > 3 ? (UINT)_wtoi(argv[3]) : 60;
    if (fps < 1 || fps > 1000) { printf("bad rate\n"); return 2; }
    const ULONG session = MSSF_TEST_SESSION_BASE + n;
    SetConsoleCtrlHandler(OnCtrl, TRUE);

    // ---- device
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx0);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx0);
    ComPtr<ID3D11DeviceContext1> ctx;
    if (FAILED(hr) || FAILED(ctx0.As(&ctx))) { printf("no D3D11 device (0x%08lx)\n", hr); return 1; }
    LUID adapterLuid = {};
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC d;
        if (SUCCEEDED(device.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&d))) {
            adapterLuid = d.AdapterLuid;
            printf("test source %lu on '%ls' at %u fps:", n, d.Description, fps);
            for (auto& o : outputs) printf(" monitor %lu %ux%u", o.monitor + 1, o.width, o.height);
            printf("\n");
        }
    }
    for (auto& o : outputs)
        if (!o.Create(device.Get(), session, adapterLuid)) return 1;

    static const float kColors[8][3] = { { 0.35f, 0.60f, 1.00f }, { 1.00f, 0.62f, 0.25f }, { 0.40f, 0.85f, 0.45f }, { 0.90f, 0.45f, 0.85f },
                                         { 0.95f, 0.85f, 0.30f }, { 0.30f, 0.85f, 0.85f }, { 0.95f, 0.40f, 0.40f }, { 0.75f, 0.75f, 0.75f } };
    const float* col = kColors[(n - 1) % 8];
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER qpf, start, now;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&start);
    unsigned long long frame = 0;
    ULONGLONG lastReport = GetTickCount64();
    printf("publishing as test source %lu: shown for seat %lu while \"Simulate seats\" is on in the frontend (Ctrl+C stops)\n", n, n);
    while (!g_stop) {
        if (owner && WaitForSingleObject(owner, 0) == WAIT_OBJECT_0) { printf("the program that started us has exited\n"); break; }
        QueryPerformanceCounter(&now);
        const double secs = (double)(now.QuadPart - start.QuadPart) / (double)qpf.QuadPart;
        for (auto& o : outputs) {
            o.Draw(ctx.Get(), col, secs, frame);
            o.Publish(ctx.Get());
        }
        ++frame;
        if (GetTickCount64() - lastReport >= 5000) {
            lastReport = GetTickCount64();
            unsigned long long dropped = 0;
            for (auto& o : outputs) dropped += o.dropped;
            printf("%llu frames, %llu dropped\n", frame, dropped);
        }
        // Pace to the requested rate (absolute schedule, so it does not drift).
        const double due = (double)frame / fps;
        QueryPerformanceCounter(&now);
        const double wait = due - (double)(now.QuadPart - start.QuadPart) / (double)qpf.QuadPart;
        if (wait > 0 && timer) {
            LARGE_INTEGER rel;
            rel.QuadPart = -(LONGLONG)(wait * 1e7);
            SetWaitableTimer(timer, &rel, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 1000);
        }
    }
    for (auto& o : outputs) o.Close();
    printf("stopped after %llu frames\n", frame);
    return 0;
}
