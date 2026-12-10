// MultiseatTestSource: a synthetic seat screen for trying the compositor and the frontend's
// Displays editor without any drivers or seat sessions.
//
//   MultiseatTestSource <N> [WIDTHxHEIGHT] [FPS]      e.g.  MultiseatTestSource 1 1920x1080 60
//
// Publishes an animated test pattern exactly like the seat display driver publishes a seat's
// frames (shared/include/multiseat/seatframes.h), as test source N. A seat whose account is
// "test:N" shows it. The pattern makes timing visible: a bar sweeping across (smoothness,
// tearing), a row of blocks counting frames in binary (dropped frames show as jumps) and a
// border in the source's colour. Objects are session-local: runs unelevated, in the same
// session as the compositor. Ctrl+C stops it.
#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <multiseat/seatframes.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

using Microsoft::WRL::ComPtr;

static std::atomic<bool> g_stop{ false };

static BOOL WINAPI OnCtrl(DWORD) { g_stop = true; return TRUE; }

int wmain(int argc, wchar_t** argv)
{
    // Trailing "--owner <pid>": stop when that process exits (the frontend that started us).
    HANDLE owner = nullptr;
    if (argc >= 3 && !wcscmp(argv[argc - 2], L"--owner")) {
        owner = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)_wtoi(argv[argc - 1]));
        if (!owner) { printf("the owner process is not running\n"); return 1; }
        argc -= 2;
    }
    if (argc < 2 || !_wtoi(argv[1])) {
        printf("usage: MultiseatTestSource <N> [WIDTHxHEIGHT] [FPS] [--owner <pid>]   (shown for seat N while \"Simulate seats\" is on)\n");
        return 2;
    }
    const ULONG n = (ULONG)_wtoi(argv[1]);
    UINT width = 1920, height = 1080, fps = 60;
    if (argc > 2) swscanf_s(argv[2], L"%ux%u", &width, &height);
    if (argc > 3) fps = (UINT)_wtoi(argv[3]);
    if (width < 64 || height < 64 || fps < 1 || fps > 1000) { printf("bad size or rate\n"); return 2; }
    const ULONG session = MSSF_TEST_SESSION_BASE + n;
    setvbuf(stdout, nullptr, _IONBF, 0); // progress shows up even when redirected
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
            printf("test source %lu on '%ls', %ux%u at %u fps\n", n, d.Description, width, height, fps);
        }
    }

    // ---- shared header, event, ring (as the driver does)
    wchar_t name[96];
    MssfFormat(name, MssfName::Section, session);
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(MSSF_HEADER), name);
    if (!section) { printf("cannot create %ls: error %lu\n", name, GetLastError()); return 1; }
    if (GetLastError() == ERROR_ALREADY_EXISTS) printf("note: test source %lu was already published; taking it over\n", n);
    auto* header = static_cast<MSSF_HEADER*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MSSF_HEADER)));
    MssfFormat(name, MssfName::Event, session);
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, name);
    if (!header || !event) { printf("cannot create the header/event: error %lu\n", GetLastError()); return 1; }
    header->Session = session;
    header->Version = MSSF_VERSION;
    header->RingSize = MSSF_RING;
    InterlockedExchange(&header->Latest, -1);
    header->Magic = MSSF_MAGIC;

    const ULONG gen = ((GetTickCount() << 8) | (GetCurrentProcessId() & 0xFF)) & 0x7FFFFFFF;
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
    ComPtr<ID3D11Texture2D> ring[MSSF_RING];
    ComPtr<IDXGIKeyedMutex> mutex[MSSF_RING];
    HANDLE handles[MSSF_RING] = {};
    for (ULONG i = 0; i < MSSF_RING; ++i) {
        ComPtr<IDXGIResource1> res;
        hr = device->CreateTexture2D(&t, nullptr, &ring[i]);
        if (SUCCEEDED(hr)) hr = ring[i].As(&res);
        if (SUCCEEDED(hr)) hr = ring[i].As(&mutex[i]);
        MssfFormat(name, MssfName::Texture, session, gen, i);
        if (SUCCEEDED(hr)) hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name, &handles[i]);
        if (FAILED(hr)) { printf("cannot create shared texture %lu: 0x%08lx\n", i, hr); return 1; }
    }
    header->Width = width;
    header->Height = height;
    header->Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    header->Adapter = adapterLuid;
    MemoryBarrier();
    InterlockedExchange(&header->Generation, (LONG)gen);

    // ---- the canvas we draw on
    D3D11_TEXTURE2D_DESC c = t;
    c.BindFlags = D3D11_BIND_RENDER_TARGET;
    c.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> canvas;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateTexture2D(&c, nullptr, &canvas)) || FAILED(device->CreateRenderTargetView(canvas.Get(), nullptr, &rtv))) return 1;

    static const float kColors[8][3] = { { 0.35f, 0.60f, 1.00f }, { 1.00f, 0.62f, 0.25f }, { 0.40f, 0.85f, 0.45f }, { 0.90f, 0.45f, 0.85f },
                                         { 0.95f, 0.85f, 0.30f }, { 0.30f, 0.85f, 0.85f }, { 0.95f, 0.40f, 0.40f }, { 0.75f, 0.75f, 0.75f } };
    const float* col = kColors[(n - 1) % 8];
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER qpf, start, now;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&start);
    ULONG next = 0;
    ULONGLONG frame = 0, dropped = 0, lastReport = GetTickCount64();
    printf("publishing as test source %lu: shown for seat %lu while \"Simulate seats\" is on in the frontend (Ctrl+C stops)\n", n, n);
    while (!g_stop) {
        if (owner && WaitForSingleObject(owner, 0) == WAIT_OBJECT_0) { printf("the program that started us has exited\n"); break; }
        // ---- draw: background, border, sweeping bar, binary frame counter, 1/3 guides
        const float bg[4] = { col[0] * 0.15f, col[1] * 0.15f, col[2] * 0.15f, 1 };
        const float fg[4] = { col[0], col[1], col[2], 1 };
        const float white[4] = { 1, 1, 1, 1 }, grey[4] = { 0.25f, 0.25f, 0.25f, 1 };
        ctx->ClearView(rtv.Get(), fg, nullptr, 0);
        const LONG b = (LONG)height / 54;
        D3D11_RECT r = { b, b, (LONG)width - b, (LONG)height - b };
        ctx->ClearView(rtv.Get(), bg, &r, 1);
        for (int k = 1; k < 3; ++k) {
            D3D11_RECT gx = { (LONG)width * k / 3, b, (LONG)width * k / 3 + 2, (LONG)height - b }, gy = { b, (LONG)height * k / 3, (LONG)width - b, (LONG)height * k / 3 + 2 };
            ctx->ClearView(rtv.Get(), grey, &gx, 1);
            ctx->ClearView(rtv.Get(), grey, &gy, 1);
        }
        QueryPerformanceCounter(&now);
        const double secs = (double)(now.QuadPart - start.QuadPart) / (double)qpf.QuadPart;
        const LONG barW = (LONG)width / 40;
        const LONG x = b + (LONG)(fmod(secs / 2.0, 1.0) * (double)((LONG)width - 2 * b - barW));
        D3D11_RECT bar = { x, b, x + barW, (LONG)height - b };
        ctx->ClearView(rtv.Get(), white, &bar, 1);
        const LONG cell = (LONG)height / 18;
        for (int bit = 0; bit < 16; ++bit) {
            D3D11_RECT cr = { (LONG)width - b - (bit + 1) * (cell + cell / 4), (LONG)height - b - cell * 2, (LONG)width - b - (bit + 1) * (cell + cell / 4) + cell, (LONG)height - b - cell };
            ctx->ClearView(rtv.Get(), (frame >> bit) & 1 ? fg : grey, &cr, 1);
        }
        // ---- publish (never waits for the consumer, like the driver)
        if (mutex[next]->AcquireSync(0, 0) == S_OK) {
            ctx->CopyResource(ring[next].Get(), canvas.Get());
            mutex[next]->ReleaseSync(0);
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            InterlockedExchange64(&header->PublishQpc, q.QuadPart);
            InterlockedExchange(&header->Latest, (LONG)next);
            InterlockedIncrement64(&header->FrameCount);
            SetEvent(event);
            next = (next + 1) % MSSF_RING;
        } else {
            ++dropped;
            InterlockedIncrement64(&header->Dropped);
        }
        ++frame;
        if (GetTickCount64() - lastReport >= 5000) {
            lastReport = GetTickCount64();
            printf("%llu frames, %llu dropped\n", frame, dropped);
        }
        // ---- pace to the requested rate (absolute schedule, so it does not drift)
        const double due = (double)(frame) / fps;
        QueryPerformanceCounter(&now);
        const double wait = due - (double)(now.QuadPart - start.QuadPart) / (double)qpf.QuadPart;
        if (wait > 0 && timer) {
            LARGE_INTEGER rel;
            rel.QuadPart = -(LONGLONG)(wait * 1e7);
            SetWaitableTimer(timer, &rel, 0, nullptr, nullptr, FALSE);
            WaitForSingleObject(timer, 1000);
        }
    }
    InterlockedExchange(&header->Latest, -1);
    InterlockedExchange(&header->Generation, 0);
    for (HANDLE h : handles) if (h) CloseHandle(h);
    printf("stopped after %llu frames\n", frame);
    return 0;
}
