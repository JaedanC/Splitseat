// MultiseatSeatDisplay: the display adapter of a seat's session.
//
// termsrv creates SWD\RemoteDisplayEnum\MultiseatSeatDisplay&SessionId_N when the Multiseat
// protocol provider names this hardware ID (IWRdsWddmIddProps::GetHardwareId) for a seat
// session. This UMDF indirect display driver (IddCx 1.4, remote session driver) gives the
// session one virtual monitor and receives every frame of its desktop through a swap chain.
//
// Each frame is copied (GPU to GPU) into a ring of shared textures for the compositor, which
// shows it on a physical monitor (shared/include/multiseat/seatframes.h; compositor/).
// Knob SaveFrames=1 also saves the latest frame as a bitmap every two seconds:
// %ProgramData%\Multiseat\logs\seat_session<N>.bmp.
#include <windows.h>
#include <initguid.h> // DEVPKEY_Device_InstanceId
#include <devpkey.h>
#include <wdf.h>
#include <iddcx.h>
#include <avrt.h>
#include <d3d11_2.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <sddl.h>

#include <multiseat/seatdisplay_ioctl.h>
#include <multiseat/seatframes.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// ------------------------------------------------------------------ logging
static void Log(const char* fmt, ...)
{
    static std::mutex mu;
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1200];
    const int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [%5lu/%5lu] %s\r\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                           GetCurrentProcessId(), GetCurrentThreadId(), msg);
    OutputDebugStringA(line);
    std::lock_guard<std::mutex> lock(mu);
    // The UMDF host runs with a restricted token: also try the host account's own temp folder.
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring paths[3] = { LR"(C:\ProgramData\Multiseat\logs\seatdisplay.log)", std::wstring(temp) + L"MultiseatSeatDisplay.log",
                                    LR"(C:\Users\Public\MultiseatSeatDisplay.log)" };
    for (const auto& p : paths) {
        HANDLE f = CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;
        DWORD w;
        WriteFile(f, line, (DWORD)n, &w, nullptr);
        CloseHandle(f);
    }
}

// ------------------------------------------------------------------ research knobs
// HKLM\SOFTWARE\Multiseat\SeatDisplay (DWORDs).
static DWORD Knob(const wchar_t* name, DWORD def)
{
    DWORD v = def, size = sizeof(v);
    RegGetValueW(HKEY_LOCAL_MACHINE, LR"(SOFTWARE\Multiseat\SeatDisplay)", name, RRF_RT_DWORD, nullptr, &v, &size);
    return v;
}

// ------------------------------------------------------------------ modes
struct Mode { DWORD w, h, hz; };
// The standard sizes every seat monitor offers besides its requested one (the frontend's
// resolution presets among them, so switching between them needs no re-plug, see Covers).
static const Mode kAllModes[] = { { 1920, 1080, 60 }, { 1600, 900, 60 }, { 1280, 720, 60 }, { 1024, 768, 60 },
                                  { 2560, 1440, 60 }, { 3440, 1440, 60 }, { 3840, 2160, 60 }, { 1920, 1200, 60 },
                                  { 2560, 1080, 60 }, { 1680, 1050, 60 } };
// ModeCount knob: offer only the first N modes.
static UINT ModeCount()
{
    const DWORD n = Knob(L"ModeCount", ARRAYSIZE(kAllModes));
    return n < 1 ? 1u : n > ARRAYSIZE(kAllModes) ? (UINT)ARRAYSIZE(kAllModes) : (UINT)n;
}
static const Mode* const kModes = kAllModes;
static const Mode kPreferred = kAllModes[0];

// IddCx: vSyncFreqDivider must be 0 in monitor modes and 1 in target modes.
static DISPLAYCONFIG_VIDEO_SIGNAL_INFO SignalInfo(const Mode& m, UINT32 vSyncDivider)
{
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO s = {};
    s.totalSize.cx = s.activeSize.cx = m.w;
    s.totalSize.cy = s.activeSize.cy = m.h;
    s.AdditionalSignalInfo.vSyncFreqDivider = vSyncDivider;
    s.AdditionalSignalInfo.videoStandard = 255;
    s.vSyncFreq.Numerator = m.hz;
    s.vSyncFreq.Denominator = 1;
    s.hSyncFreq.Numerator = m.hz * m.h;
    s.hSyncFreq.Denominator = 1;
    s.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    s.pixelRate = (UINT64)m.hz * m.w * m.h;
    return s;
}

static IDDCX_MONITOR_MODE MonitorMode(const Mode& m)
{
    IDDCX_MONITOR_MODE mm = {};
    mm.Size = sizeof(mm);
    mm.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    mm.MonitorVideoSignalInfo = SignalInfo(m, 0);
    return mm;
}

static IDDCX_TARGET_MODE TargetMode(const Mode& m)
{
    IDDCX_TARGET_MODE t = {};
    t.Size = sizeof(t);
    t.TargetVideoSignalInfo.targetVideoSignalInfo = SignalInfo(m, 1);
    t.RequiredBandwidth = (UINT64)m.w * m.h * m.hz;
    return t;
}

// ------------------------------------------------------------------ frame publishing
// Hands each frame to the compositor (shared/include/multiseat/seatframes.h): a GPU copy into
// one of MSSF_RING shared textures, then Latest/FrameCount in the shared header and the event.
class FramePublisher {
public:
    FramePublisher(ULONG session, ULONG monitor) : session_(session), monitor_(monitor)
    {
        // SYSTEM, administrators and the UMDF host's account get everything; interactive users
        // (the compositor runs in the console session) may map the header, wait on the event
        // and open the textures. TODO: narrow to the compositor's account once the service
        // launches it.
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)(A;;GA;;;OW)(A;;GA;;;IU)",
                                                                 SDDL_REVISION_1, &sd, nullptr))
            sd_ = sd;
        SECURITY_ATTRIBUTES sa = { sizeof(sa), sd_, FALSE };
        wchar_t name[96];
        swprintf_s(name, MSSF_SECTION_FMT, session_, monitor_);
        section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, sizeof(MSSF_HEADER), name);
        if (!section_) { Log("session %lu: cannot create %ls: error %lu", session_, name, GetLastError()); return; }
        header_ = static_cast<MSSF_HEADER*>(MapViewOfFile(section_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(MSSF_HEADER)));
        swprintf_s(name, MSSF_EVENT_FMT, session_, monitor_);
        event_ = CreateEventW(&sa, FALSE, FALSE, name);
        if (!header_ || !event_) { Log("session %lu: cannot create the frame header/event: error %lu", session_, GetLastError()); return; }
        header_->Session = session_;
        header_->Monitor = monitor_;
        header_->Version = MSSF_VERSION;
        header_->RingSize = MSSF_RING;
        InterlockedExchange(&header_->Latest, -1);
        header_->Magic = MSSF_MAGIC;
        Log("session %lu: publishing frames as %ls", session_, name);
    }
    ~FramePublisher()
    {
        if (header_) { InterlockedExchange(&header_->Latest, -1); UnmapViewOfFile(header_); }
        for (auto& t : ring_) { if (t.handle) CloseHandle(t.handle); }
        if (event_) CloseHandle(event_);
        if (section_) CloseHandle(section_);
        if (sd_) LocalFree(sd_);
    }

    // Copy one frame into the ring and announce it. Never waits for the compositor.
    void Publish(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* frame, LUID adapter)
    {
        if (!header_) return;
        D3D11_TEXTURE2D_DESC d;
        frame->GetDesc(&d);
        if (!ring_[0].tex || d.Width != width_ || d.Height != height_ || d.Format != format_) {
            if (!CreateRing(device, d, adapter)) return;
        }
        const ULONG i = next_;
        Slot& s = ring_[i];
        if (s.mutex->AcquireSync(0, 0) != S_OK) { InterlockedIncrement64(&header_->Dropped); return; }
        context->CopyResource(s.tex.Get(), frame);
        s.mutex->ReleaseSync(0);
        next_ = (i + 1) % MSSF_RING;
        LARGE_INTEGER qpc;
        QueryPerformanceCounter(&qpc);
        InterlockedExchange64(&header_->PublishQpc, qpc.QuadPart);
        InterlockedExchange(&header_->Latest, (LONG)i);
        InterlockedIncrement64(&header_->FrameCount);
        SetEvent(event_);
    }

private:
    struct Slot {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<IDXGIKeyedMutex> mutex;
        HANDLE handle = nullptr;
    };

    bool CreateRing(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& frame, LUID adapter)
    {
        InterlockedExchange(&header_->Latest, -1);
        for (auto& t : ring_) { if (t.handle) CloseHandle(t.handle); t = Slot(); }
        // Unique across driver host restarts, so the compositor never reopens stale names.
        static volatile LONG counter = 0;
        const ULONG gen = ((GetTickCount() << 8) | (InterlockedIncrement(&counter) & 0xFF)) & 0x7FFFFFFF;
        D3D11_TEXTURE2D_DESC t = {};
        t.Width = frame.Width;
        t.Height = frame.Height;
        t.MipLevels = 1;
        t.ArraySize = 1;
        t.Format = frame.Format;
        t.SampleDesc = { 1, 0 };
        t.Usage = D3D11_USAGE_DEFAULT;
        t.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        t.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        SECURITY_ATTRIBUTES sa = { sizeof(sa), sd_, FALSE };
        for (ULONG i = 0; i < MSSF_RING; ++i) {
            Slot& s = ring_[i];
            HRESULT hr = device->CreateTexture2D(&t, nullptr, &s.tex);
            ComPtr<IDXGIResource1> res;
            if (SUCCEEDED(hr)) hr = s.tex.As(&res);
            if (SUCCEEDED(hr)) hr = s.tex.As(&s.mutex);
            wchar_t name[96];
            swprintf_s(name, MSSF_TEXTURE_FMT, session_, monitor_, gen, i);
            if (SUCCEEDED(hr)) hr = res->CreateSharedHandle(&sa, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name, &s.handle);
            if (FAILED(hr)) {
                Log("session %lu: cannot create shared frame texture %lu: 0x%08lx", session_, i, hr);
                for (auto& x : ring_) { if (x.handle) CloseHandle(x.handle); x = Slot(); }
                width_ = 0;
                return false;
            }
        }
        width_ = frame.Width; height_ = frame.Height; format_ = frame.Format;
        next_ = 0;
        header_->Width = width_;
        header_->Height = height_;
        header_->Format = (ULONG)format_;
        header_->Adapter = adapter;
        MemoryBarrier();
        InterlockedExchange(&header_->Generation, (LONG)gen);
        Log("session %lu: shared frame ring %ux%u format %d, generation %lu", session_, width_, height_, (int)format_, gen);
        return true;
    }

    ULONG session_, monitor_;
    PSECURITY_DESCRIPTOR sd_ = nullptr;
    HANDLE section_ = nullptr, event_ = nullptr;
    MSSF_HEADER* header_ = nullptr;
    Slot ring_[MSSF_RING];
    UINT width_ = 0, height_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    ULONG next_ = 0;
};

// ------------------------------------------------------------------ frames
// One per assigned swap chain: a thread that takes every frame, publishes it to the
// compositor and (knob SaveFrames=1) saves one as a bitmap every two seconds.
class FrameProcessor {
public:
    FrameProcessor(IDDCX_SWAPCHAIN swapChain, HANDLE nextSurface, LUID renderAdapter, ULONG session, ULONG monitor)
        : swapChain_(swapChain), nextSurface_(nextSurface), adapterLuid_(renderAdapter), session_(session), monitor_(monitor),
          stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
    {
        thread_ = CreateThread(nullptr, 0, [](void* p) -> DWORD { static_cast<FrameProcessor*>(p)->Run(); return 0; }, this, 0, nullptr);
    }
    ~FrameProcessor()
    {
        SetEvent(stop_);
        if (thread_) { WaitForSingleObject(thread_, INFINITE); CloseHandle(thread_); }
        CloseHandle(stop_);
        // The swap chain object belongs to the OS; deleting our reference ends it.
        WdfObjectDelete((WDFOBJECT)swapChain_);
    }

private:
    bool InitDevice()
    {
        ComPtr<IDXGIFactory5> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapterByLuid(adapterLuid_, IID_PPV_ARGS(&adapter)))) return false;
        const HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                             D3D11_SDK_VERSION, &device_, nullptr, &context_);
        if (FAILED(hr)) { Log("session %lu: D3D11CreateDevice failed 0x%08lx", session_, hr); return false; }
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        char name[128];
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
        Log("session %lu: rendering on '%s'", session_, name);
        return true;
    }

    void Run()
    {
        DWORD taskIndex = 0;
        HANDLE avTask = AvSetMmThreadCharacteristicsW(L"Distribution", &taskIndex);
        if (!InitDevice()) { Log("session %lu: no D3D device; frames will not be read", session_); return; }
        ComPtr<IDXGIDevice> dxgi;
        device_.As(&dxgi);
        IDARG_IN_SWAPCHAINSETDEVICE set = {};
        set.pDevice = dxgi.Get();
        HRESULT hr = IddCxSwapChainSetDevice(swapChain_, &set);
        if (FAILED(hr)) { Log("session %lu: IddCxSwapChainSetDevice failed 0x%08lx", session_, hr); return; }
        Log("session %lu: receiving frames", session_);
        FramePublisher publisher(session_, monitor_);
        const bool save = Knob(L"SaveFrames", 0) != 0;
        ULONGLONG nextSave = 0, frames = 0;
        for (;;) {
            IDARG_OUT_RELEASEANDACQUIREBUFFER buffer = {};
            hr = IddCxSwapChainReleaseAndAcquireBuffer(swapChain_, &buffer);
            if (hr == E_PENDING) {
                HANDLE waits[2] = { nextSurface_, stop_ };
                const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 16);
                if (w == WAIT_OBJECT_0 + 1) break;
                continue;
            }
            if (FAILED(hr)) { Log("session %lu: swap chain ended (0x%08lx) after %llu frames", session_, hr, frames); break; }
            ComPtr<IDXGIResource> surface;
            surface.Attach(buffer.MetaData.pSurface);
            ++frames;
            ComPtr<ID3D11Texture2D> tex;
            if (SUCCEEDED(surface.As(&tex))) publisher.Publish(device_.Get(), context_.Get(), tex.Get(), adapterLuid_);
            if (frames == 1 || frames % 3600 == 0) Log("session %lu: %llu frames", session_, frames);
            if (save && GetTickCount64() >= nextSave) {
                nextSave = GetTickCount64() + 2000;
                SaveFrame(surface.Get(), frames);
            }
            surface.Reset();
            hr = IddCxSwapChainFinishedProcessingFrame(swapChain_);
            if (FAILED(hr)) { Log("session %lu: FinishedProcessingFrame failed 0x%08lx", session_, hr); break; }
            if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) break;
        }
        if (avTask) AvRevertMmThreadCharacteristics(avTask);
    }

    void SaveFrame(IDXGIResource* surface, ULONGLONG frames)
    {
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(surface->QueryInterface(IID_PPV_ARGS(&tex)))) return;
        D3D11_TEXTURE2D_DESC d;
        tex->GetDesc(&d);
        if (!staging_ || stagingW_ != d.Width || stagingH_ != d.Height || stagingFormat_ != d.Format) {
            D3D11_TEXTURE2D_DESC s = d;
            s.Usage = D3D11_USAGE_STAGING;
            s.BindFlags = 0;
            s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            s.MiscFlags = 0;
            s.MipLevels = 1;
            s.ArraySize = 1;
            s.SampleDesc = { 1, 0 };
            staging_.Reset();
            if (FAILED(device_->CreateTexture2D(&s, nullptr, &staging_))) return;
            stagingW_ = d.Width; stagingH_ = d.Height; stagingFormat_ = d.Format;
            Log("session %lu: frames are %ux%u, format %d", session_, d.Width, d.Height, (int)d.Format);
        }
        context_->CopyResource(staging_.Get(), tex.Get());
        D3D11_MAPPED_SUBRESOURCE map;
        if (FAILED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &map))) return;
        // 32-bit BGRA bottom-up bitmap (the desktop format is B8G8R8A8).
        BITMAPFILEHEADER fh = {};
        BITMAPINFOHEADER ih = {};
        ih.biSize = sizeof(ih);
        ih.biWidth = (LONG)d.Width;
        ih.biHeight = (LONG)d.Height;
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        ih.biCompression = BI_RGB;
        const DWORD row = d.Width * 4, bytes = row * d.Height;
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + bytes;
        wchar_t path[MAX_PATH];
        swprintf_s(path, LR"(C:\ProgramData\Multiseat\logs\seat_session%lu_%lu.bmp)", session_, monitor_);
        HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w;
            WriteFile(f, &fh, sizeof(fh), &w, nullptr);
            WriteFile(f, &ih, sizeof(ih), &w, nullptr);
            for (UINT y = d.Height; y-- > 0;) WriteFile(f, (const BYTE*)map.pData + (SIZE_T)y * map.RowPitch, row, &w, nullptr);
            CloseHandle(f);
            if (frames < 300 || frames % 600 == 0) Log("session %lu: saved frame %llu", session_, frames);
        } else {
            Log("session %lu: cannot write the frame: error %lu", session_, GetLastError());
        }
        context_->Unmap(staging_.Get(), 0);
    }

    IDDCX_SWAPCHAIN swapChain_;
    HANDLE nextSurface_;
    LUID adapterLuid_;
    ULONG session_, monitor_;
    HANDLE stop_, thread_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11Texture2D> staging_;
    UINT stagingW_ = 0, stagingH_ = 0;
    DXGI_FORMAT stagingFormat_ = DXGI_FORMAT_UNKNOWN;
};

// ------------------------------------------------------------------ device / adapter / monitors
// A seat can have up to MSSD_MAX_MONITORS monitors (IOCTL_MSSD_SET_MONITORS from the
// compositor's layout); the provider's connect creates the first one. Each is offered exactly
// its requested size as a mode and the monitors are arranged left to right as one desktop.
struct SeatMonitor {
    IDDCX_MONITOR object = nullptr;
    MSSD_MONITOR want = { 1920, 1080, 60, 0, 0 };
    // What 'want' was when the monitor arrived: its monitor (description) modes, which the OS
    // keeps until the monitor departs, were made from it. A target mode outside them is
    // refused (STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED), so a size or refresh rate they
    // do not cover needs the monitor re-plugged.
    MSSD_MONITOR arrived = { 1920, 1080, 60, 0, 0 };
};

struct SeatState {
    std::mutex mu; // IOCTLs and mode queries come on different threads
    SeatMonitor monitors[MSSD_MAX_MONITORS];
    ULONG count = 0;
};

struct DeviceContext {
    IDDCX_ADAPTER adapter;
    ULONG session;
    bool adapterStarted;
    SeatState* state; // owned; freed in EvtDeviceCleanup
};
WDF_DECLARE_CONTEXT_TYPE(DeviceContext);

struct MonitorContext {
    ULONG session;
    ULONG index;      // the seat monitor (0 = primary)
    WDFDEVICE device;
    FrameProcessor* frames;
};
WDF_DECLARE_CONTEXT_TYPE(MonitorContext);

struct AdapterContext {
    WDFDEVICE device;
};
WDF_DECLARE_CONTEXT_TYPE(AdapterContext);

// Every seat display device in this host process (EvtParseMonitorDescription has no monitor).
static std::mutex g_devicesMu;
static std::vector<WDFDEVICE> g_devices;

extern "C" DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD EvtDeviceAdd;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP EvtDeviceCleanup;
static EVT_WDF_DEVICE_D0_ENTRY EvtD0Entry;
static EVT_IDD_CX_ADAPTER_INIT_FINISHED EvtAdapterInitFinished;
static EVT_IDD_CX_DEVICE_IO_CONTROL EvtDeviceIoControl;
static EVT_IDD_CX_ADAPTER_COMMIT_MODES EvtAdapterCommitModes;
static EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION EvtParseMonitorDescription;
static EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES EvtMonitorGetDefaultModes;
static EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES EvtMonitorQueryTargetModes;
static EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN EvtMonitorAssignSwapChain;
static EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN EvtMonitorUnassignSwapChain;
static EVT_IDD_CX_MONITOR_GET_PHYSICAL_SIZE EvtMonitorGetPhysicalSize;

// "...&SESSIONID_0005" at the end of the device instance ID.
static ULONG SessionFromInstanceId(WDFDEVICE device)
{
    WDFMEMORY mem = nullptr;
    WDF_DEVICE_PROPERTY_DATA prop;
    WDF_DEVICE_PROPERTY_DATA_INIT(&prop, &DEVPKEY_Device_InstanceId);
    DEVPROPTYPE type;
    ULONG session = 0;
    if (NT_SUCCESS(WdfDeviceAllocAndQueryPropertyEx(device, &prop, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &mem, &type))) {
        size_t bytes = 0;
        const wchar_t* id = (const wchar_t*)WdfMemoryGetBuffer(mem, &bytes);
        std::wstring s(id, wcsnlen(id, bytes / sizeof(wchar_t)));
        for (auto& c : s) c = towupper(c);
        const size_t at = s.rfind(L"SESSIONID_");
        if (at != std::wstring::npos) session = wcstoul(s.c_str() + at + 10, nullptr, 10);
        char narrow[256];
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, narrow, sizeof(narrow), nullptr, nullptr);
        Log("device %s -> session %lu", narrow, session);
        WdfObjectDelete(mem);
    }
    return session;
}

// Logged when the host loads the DLL, before any framework call.
static struct LoadMarker {
    LoadMarker()
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        char narrow[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, exe, -1, narrow, sizeof(narrow), nullptr, nullptr);
        Log("DLL loaded into %s", narrow);
    }
} g_loadMarker;

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath)
{
    Log("DriverEntry");
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd);
    const NTSTATUS status = WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    Log("MultiseatSeatDisplay loaded: 0x%08lx", status);
    return status;
}

static NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = EvtD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    IDD_CX_CLIENT_CONFIG config;
    IDD_CX_CLIENT_CONFIG_INIT(&config);
    config.EvtIddCxDeviceIoControl = EvtDeviceIoControl;
    config.EvtIddCxAdapterInitFinished = EvtAdapterInitFinished;
    config.EvtIddCxAdapterCommitModes = EvtAdapterCommitModes;
    config.EvtIddCxParseMonitorDescription = EvtParseMonitorDescription;
    config.EvtIddCxMonitorGetDefaultDescriptionModes = EvtMonitorGetDefaultModes;
    config.EvtIddCxMonitorQueryTargetModes = EvtMonitorQueryTargetModes;
    config.EvtIddCxMonitorAssignSwapChain = EvtMonitorAssignSwapChain;
    config.EvtIddCxMonitorUnassignSwapChain = EvtMonitorUnassignSwapChain;
    config.EvtIddCxMonitorGetPhysicalSize = EvtMonitorGetPhysicalSize;
    NTSTATUS status = IddCxDeviceInitConfig(init, &config);
    if (!NT_SUCCESS(status)) { Log("IddCxDeviceInitConfig failed 0x%08lx", status); return status; }

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DeviceContext);
    attr.EvtCleanupCallback = EvtDeviceCleanup;
    WDFDEVICE device = nullptr;
    status = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(status)) { Log("WdfDeviceCreate failed 0x%08lx", status); return status; }
    status = IddCxDeviceInitialize(device);
    if (!NT_SUCCESS(status)) { Log("IddCxDeviceInitialize failed 0x%08lx", status); return status; }
    DeviceContext* ctx = WdfObjectGet_DeviceContext(device);
    ctx->adapter = nullptr;
    ctx->adapterStarted = false;
    ctx->state = new SeatState();
    ctx->session = SessionFromInstanceId(device);
    {
        std::lock_guard<std::mutex> lock(g_devicesMu);
        g_devices.push_back(device);
    }
    return STATUS_SUCCESS;
}

static void EvtDeviceCleanup(WDFOBJECT object)
{
    DeviceContext* ctx = WdfObjectGet_DeviceContext((WDFDEVICE)object);
    {
        std::lock_guard<std::mutex> lock(g_devicesMu);
        g_devices.erase(std::remove(g_devices.begin(), g_devices.end(), (WDFDEVICE)object), g_devices.end());
    }
    delete ctx->state;
    ctx->state = nullptr;
}

static NTSTATUS EvtD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE)
{
    DeviceContext* ctx = WdfObjectGet_DeviceContext(device);
    if (ctx->adapterStarted) return STATUS_SUCCESS;
    ctx->adapterStarted = true;

    // Research knobs (HKLM\SOFTWARE\Multiseat\SeatDisplay): Flags, TransmissionType, MaxMonitors.
    auto knob = [](const wchar_t* name, DWORD def) {
        DWORD v = def, size = sizeof(v);
        RegGetValueW(HKEY_LOCAL_MACHINE, LR"(SOFTWARE\Multiseat\SeatDisplay)", name, RRF_RT_DWORD, nullptr, &v, &size);
        return v;
    };
    IDDCX_ENDPOINT_VERSION version = { sizeof(version), 0, 1, 0, 0 };
    IDDCX_ADAPTER_CAPS caps = {};
    caps.Size = sizeof(caps);
    // IddCx requires remote session drivers to set USE_SMALLEST_MODE too.
    caps.Flags = (IDDCX_ADAPTER_FLAGS)knob(L"Flags", IDDCX_ADAPTER_FLAGS_REMOTE_SESSION_DRIVER | IDDCX_ADAPTER_FLAGS_USE_SMALLEST_MODE);
    caps.MaxMonitorsSupported = knob(L"MaxMonitors", MSSD_MAX_MONITORS);
    // The adapter's display bandwidth budget. Left at 0, IndirectKmd's EnumVidPnCofuncModality
    // finds every mode too expensive once the session's display broker asks for an unpinned
    // source mode and fails with STATUS_UNSUCCESSFUL (line 0x151), which kills the adapter
    // (termsrv reason 17). RdpIdd sets "unlimited" too. Knob NoPipelineRate=1 restores 0.
    caps.MaxDisplayPipelineRate = knob(L"NoPipelineRate", 0) ? 0 : ~0ull;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.TransmissionType = (IDDCX_TRANSMISSION_TYPE)knob(L"TransmissionType", IDDCX_TRANSMISSION_TYPE_WIRED_OTHER);
    Log("session %lu: adapter caps flags 0x%x, transmission %d, monitors %u", ctx->session, (unsigned)caps.Flags,
        (int)caps.EndPointDiagnostics.TransmissionType, caps.MaxMonitorsSupported);
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"Multiseat seat display";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"Multiseat";
    caps.EndPointDiagnostics.pEndPointModelName = L"Seat display";
    caps.EndPointDiagnostics.pFirmwareVersion = &version;
    caps.EndPointDiagnostics.pHardwareVersion = &version;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, AdapterContext);
    IDARG_IN_ADAPTER_INIT in = {};
    in.WdfDevice = device;
    in.pCaps = &caps;
    in.ObjectAttributes = &attr;
    IDARG_OUT_ADAPTER_INIT out = {};
    const NTSTATUS status = IddCxAdapterInitAsync(&in, &out);
    Log("session %lu: IddCxAdapterInitAsync -> 0x%08lx", ctx->session, status);
    if (NT_SUCCESS(status)) {
        ctx->adapter = out.AdapterObject;
        WdfObjectGet_AdapterContext(out.AdapterObject)->device = device;
    }
    return status;
}

static NTSTATUS EvtAdapterInitFinished(IDDCX_ADAPTER adapter, const IDARG_IN_ADAPTER_INIT_FINISHED* args)
{
    WDFDEVICE device = WdfObjectGet_AdapterContext(adapter)->device;
    DeviceContext* ctx = WdfObjectGet_DeviceContext(device);
    // Nothing more here: the monitor and layout come with IOCTL_MSSD_CONNECT, which the provider
    // sends from termsrv's OnDriverLoad (earlier, dxgkrnl live-dumps and termsrv drops the session).
    Log("session %lu: adapter init finished 0x%08lx; waiting for the provider's connect", ctx->session, args->AdapterInitStatus);
    return STATUS_SUCCESS;
}

// The EDID of seat monitor 'index': EDID 1.4, manufacturer "MSE", digital, preferred timing
// 1920x1080@60. The serial number is index + 1, so each monitor is distinct to Windows (its
// display settings are remembered per monitor) and EvtParseMonitorDescription knows which
// monitor it is describing.
static void SeatEdid(ULONG index, BYTE (&edid)[128])
{
    static const BYTE base[128] = {
        0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,             // header
        0x36, 0x65, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,             // "MSE", product 1, serial (patched)
        0x01, 0x24, 0x01, 0x04,                                     // week 1 of 2026, EDID 1.4
        0xA5, 0x35, 0x1E, 0x78, 0x06,                               // digital 8 bpc, 53x30 cm, gamma 2.2, sRGB + preferred timing
        0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54, // chromaticity (sRGB)
        0x00, 0x00, 0x00,                                           // established timings
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,             // standard timings (unused)
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        // detailed timing: 1920x1080@60, 148.5 MHz, 527x296 mm
        0x02, 0x3A, 0x80, 0x18, 0x71, 0x38, 0x2D, 0x40, 0x58, 0x2C, 0x45, 0x00, 0x0F, 0x28, 0x21, 0x00, 0x00, 0x1E,
        // monitor name "Multiseat"
        0x00, 0x00, 0x00, 0xFC, 0x00, 'M', 'u', 'l', 't', 'i', 's', 'e', 'a', 't', 0x0A, 0x20, 0x20, 0x20,
        // range limits: 24-240 Hz vertical, 15-255 kHz horizontal, 2550 MHz (any size we offer)
        0x00, 0x00, 0x00, 0xFD, 0x00, 0x18, 0xF0, 0x0F, 0xFF, 0xFF, 0x00, 0x0A, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20,
        // dummy descriptor
        0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, // no extensions
        0x00, // checksum, computed below
    };
    memcpy(edid, base, sizeof(edid));
    const ULONG serial = index + 1;
    edid[12] = (BYTE)serial; edid[13] = (BYTE)(serial >> 8); edid[14] = (BYTE)(serial >> 16); edid[15] = (BYTE)(serial >> 24);
    BYTE sum = 0;
    for (int i = 0; i < 127; ++i) sum = (BYTE)(sum + edid[i]);
    edid[127] = (BYTE)(0x100 - sum);
}

// ---- modes: the monitor's requested size first (preferred), then the standard sizes at the
// requested and the common refresh rates. The OS keeps a monitor's modes from its arrival, so a
// wide list means the compositor's first real request (moments after a seat signs in, while its
// desktop is starting) needs no re-plug: a re-plug then leaves the taskbar without its clock and
// notification area. Only a size outside the list (a native view) still re-plugs.
// At most kMaxModes: IddCxMonitorArrival fails with STATUS_NOT_SUPPORTED for a longer list (VM-
// tested: 99 modes arrive, 110 do not; a refresh rate outside kRates, such as 64 or 170 Hz, adds
// a rate and went over). The most likely requests come first, so the cap drops the rarest ones.
static constexpr size_t kMaxModes = 90;

static std::vector<Mode> ModesFor(const MSSD_MONITOR& want)
{
    static const DWORD kRates[] = { 60, 75, 100, 120, 144, 165, 180, 200, 240 };
    std::vector<Mode> list;
    const DWORD hz = want.RefreshHz ? want.RefreshHz : 60;
    auto add = [&](DWORD w, DWORD h, DWORD r) {
        if (list.size() >= kMaxModes) return;
        for (const Mode& m : list)
            if (m.w == w && m.h == h && m.hz == r) return;
        list.push_back({ w, h, r });
    };
    add(want.Width, want.Height, hz);
    for (UINT i = 0; i < ModeCount(); ++i) add(kModes[i].w, kModes[i].h, hz);
    for (DWORD r : kRates) {
        add(want.Width, want.Height, r);
        for (UINT i = 0; i < ModeCount(); ++i) add(kModes[i].w, kModes[i].h, r);
    }
    return list;
}

// Whether the monitor modes made from 'arrived' include 'want' (see SeatMonitor::arrived).
static bool Covers(const MSSD_MONITOR& arrived, const MSSD_MONITOR& want)
{
    for (const Mode& m : ModesFor(arrived))
        if (m.w == want.Width && m.h == want.Height && m.hz == want.RefreshHz) return true;
    return false;
}

// The monitor arriving right now (set around IddCxMonitorArrival, which parses its EDID):
// EvtParseMonitorDescription has no monitor object, and with several seats in one host
// process the EDID's index alone does not say whose monitor it is.
static std::mutex g_arrivingMu;
static bool g_arrivingSet = false;
static MSSD_MONITOR g_arriving = {};

static MSSD_MONITOR WantOf(WDFDEVICE device, ULONG index)
{
    DeviceContext* ctx = WdfObjectGet_DeviceContext(device);
    if (!ctx->state || index >= MSSD_MAX_MONITORS) return { 1920, 1080, 60, 0, 0 };
    std::lock_guard<std::mutex> lock(ctx->state->mu);
    return ctx->state->monitors[index].want;
}

static MSSD_MONITOR Normalize(const MSSD_MONITOR& in)
{
    MSSD_MONITOR m = in;
    m.Width = std::clamp<ULONG>(m.Width, 640, 7680) & ~7u;
    m.Height = std::clamp<ULONG>(m.Height, 360, 4320) & ~1u;
    if (!m.RefreshHz) m.RefreshHz = 60;
    m.RefreshHz = std::clamp<ULONG>(m.RefreshHz, 24, 240); // the EDID's range
    // Physical size at 96 dpi when unknown, so Windows picks 100% scaling.
    if (!m.WidthMm || !m.HeightMm) { m.WidthMm = m.Width * 254 / 960; m.HeightMm = m.Height * 254 / 960; }
    return m;
}

// Create, resize and remove monitors to match 'list', then set the session's desktop: the
// monitors side by side, each at its requested size. Called from IOCTLs (one at a time).
static NTSTATUS ApplyMonitors(WDFDEVICE device, const MSSD_MONITOR* list, ULONG count)
{
    DeviceContext* ctx = WdfObjectGet_DeviceContext(device);
    if (!ctx->adapter || !ctx->state) return STATUS_DEVICE_NOT_READY;
    if (count < 1 || count > MSSD_MAX_MONITORS) return STATUS_INVALID_PARAMETER;
    SeatState& st = *ctx->state;
    static std::mutex applyMu; // serializes whole applies (the state lock is held only briefly)
    std::lock_guard<std::mutex> applying(applyMu);
    NTSTATUS result = STATUS_SUCCESS;

    for (ULONG k = 0; k < MSSD_MAX_MONITORS; ++k) {
        IDDCX_MONITOR obj;
        MSSD_MONITOR before;
        {
            std::lock_guard<std::mutex> lock(st.mu);
            obj = st.monitors[k].object;
            before = st.monitors[k].want;
        }
        if (k >= count) {
            if (obj) {
                const NTSTATUS s = IddCxMonitorDeparture(obj);
                Log("session %lu: monitor %lu removed -> 0x%08lx", ctx->session, k, s);
                std::lock_guard<std::mutex> lock(st.mu);
                st.monitors[k].object = nullptr;
            }
            continue;
        }
        const MSSD_MONITOR want = Normalize(list[k]);
        MSSD_MONITOR arrived;
        {
            std::lock_guard<std::mutex> lock(st.mu);
            st.monitors[k].want = want; // mode queries for this monitor answer with it from now on
            arrived = st.monitors[k].arrived;
        }
        if (obj && !Covers(arrived, want)) {
            // Outside the modes the OS has for this monitor: re-plug it with new ones.
            const NTSTATUS s = IddCxMonitorDeparture(obj);
            Log("session %lu: monitor %lu: %lux%lu@%lu is not among its modes (%lux%lu@%lu); re-plugging it -> 0x%08lx", ctx->session, k,
                want.Width, want.Height, want.RefreshHz, arrived.Width, arrived.Height, arrived.RefreshHz, s);
            std::lock_guard<std::mutex> lock(st.mu);
            st.monitors[k].object = obj = nullptr;
        }
        if (!obj) {
            BYTE edid[128];
            SeatEdid(k, edid);
            IDDCX_MONITOR_INFO info = {};
            info.Size = sizeof(info);
            info.MonitorType = (DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY)Knob(L"MonitorType", DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED);
            info.ConnectorIndex = k;
            info.MonitorDescription.Size = sizeof(info.MonitorDescription);
            info.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
            if (!Knob(L"NoEdid", 0)) {
                info.MonitorDescription.DataSize = sizeof(edid);
                info.MonitorDescription.pData = edid;
            }
            CoCreateGuid(&info.MonitorContainerId);
            WDF_OBJECT_ATTRIBUTES attr;
            WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MonitorContext);
            IDARG_IN_MONITORCREATE create = {};
            create.ObjectAttributes = &attr;
            create.pMonitorInfo = &info;
            IDARG_OUT_MONITORCREATE created = {};
            NTSTATUS status = IddCxMonitorCreate(ctx->adapter, &create, &created);
            if (!NT_SUCCESS(status)) { Log("session %lu: monitor %lu: IddCxMonitorCreate -> 0x%08lx", ctx->session, k, status); return status; }
            MonitorContext* mctx = WdfObjectGet_MonitorContext(created.MonitorObject);
            mctx->session = ctx->session;
            mctx->index = k;
            mctx->device = device;
            mctx->frames = nullptr;
            IDARG_OUT_MONITORARRIVAL arrival = {};
            {
                std::lock_guard<std::mutex> lock(g_arrivingMu);
                g_arriving = want;
                g_arrivingSet = true;
            }
            status = IddCxMonitorArrival(created.MonitorObject, &arrival);
            {
                std::lock_guard<std::mutex> lock(g_arrivingMu);
                g_arrivingSet = false;
            }
            Log("session %lu: monitor %lu added (%lux%lu@%lu) -> 0x%08lx, target %lu", ctx->session, k, want.Width, want.Height, want.RefreshHz,
                status, arrival.OsTargetId);
            if (!NT_SUCCESS(status)) return status;
            std::lock_guard<std::mutex> lock(st.mu);
            st.monitors[k].object = created.MonitorObject;
            st.monitors[k].arrived = want;
        } else if (before.Width != want.Width || before.Height != want.Height || before.RefreshHz != want.RefreshHz) {
            // New size: give the OS the new target modes; the layout below then picks it.
            const std::vector<Mode> modes = ModesFor(want);
            std::vector<IDDCX_TARGET_MODE> targets;
            for (const Mode& m : modes) targets.push_back(TargetMode(m));
            IDARG_IN_UPDATEMODES up = {};
            up.Reason = IDDCX_UPDATE_REASON_OTHER;
            up.TargetModeCount = (UINT)targets.size();
            up.pTargetModes = targets.data();
            const NTSTATUS s = IddCxMonitorUpdateModes(obj, &up);
            Log("session %lu: monitor %lu resized %lux%lu -> %lux%lu: UpdateModes 0x%08lx", ctx->session, k, before.Width, before.Height, want.Width,
                want.Height, s);
        }
    }
    {
        std::lock_guard<std::mutex> lock(st.mu);
        st.count = count;
    }

    // The desktop: monitor 0 at the origin (primary), the others to its right.
    IDDCX_DISPLAYCONFIGPATH paths[MSSD_MAX_MONITORS] = {};
    LONG x = 0;
    for (ULONG k = 0; k < count; ++k) {
        IDDCX_MONITOR obj;
        MSSD_MONITOR want;
        {
            std::lock_guard<std::mutex> lock(st.mu);
            obj = st.monitors[k].object;
            want = st.monitors[k].want;
        }
        IDDCX_DISPLAYCONFIGPATH& p = paths[k];
        p.Size = sizeof(p);
        p.MonitorObject = obj;
        p.Position = { x, 0 };
        p.Resolution = { want.Width, want.Height };
        p.Rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
        p.RefreshRate = { want.RefreshHz, 1 };
        p.VSyncFreqDivider = 1;
        p.MonitorScaleFactor = 100;
        p.PhysicalWidthOverride = want.WidthMm;
        p.PhysicalHeightOverride = want.HeightMm;
        x += (LONG)want.Width;
    }
    IDARG_IN_ADAPTERDISPLAYCONFIGUPDATE update = {};
    update.PathCount = count;
    update.pPaths = paths;
    result = IddCxAdapterDisplayConfigUpdate(ctx->adapter, &update);
    char desc[160] = {};
    size_t at = 0;
    for (ULONG k = 0; k < count; ++k) {
        MSSD_MONITOR w = WantOf(device, k);
        at += (size_t)snprintf(desc + at, sizeof(desc) - at, "%s%lux%lu@%lu", k ? " + " : "", w.Width, w.Height, w.RefreshHz);
    }
    Log("session %lu: desktop %s -> 0x%08lx", ctx->session, desc, result);
    return result;
}

static void EvtDeviceIoControl(WDFDEVICE device, WDFREQUEST request, size_t, size_t inLen, ULONG code)
{
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    if (code == IOCTL_MSSD_CONNECT) {
        MSSD_CONNECT* req = nullptr;
        status = inLen >= sizeof(MSSD_CONNECT) ? WdfRequestRetrieveInputBuffer(request, sizeof(MSSD_CONNECT), (PVOID*)&req, nullptr)
                                               : STATUS_BUFFER_TOO_SMALL;
        if (NT_SUCCESS(status)) {
            // The provider's first layout (one monitor). If the compositor already asked for
            // more, keep its monitors and only make sure they exist.
            DeviceContext* ctx = WdfObjectGet_DeviceContext(device);
            MSSD_MONITOR list[MSSD_MAX_MONITORS];
            ULONG count = 1;
            {
                std::lock_guard<std::mutex> lock(ctx->state->mu);
                if (ctx->state->count > 1) {
                    count = ctx->state->count;
                    for (ULONG k = 0; k < count; ++k) list[k] = ctx->state->monitors[k].want;
                }
            }
            if (count == 1) list[0] = { req->Width, req->Height, req->RefreshHz, req->WidthMm, req->HeightMm };
            status = ApplyMonitors(device, list, count);
        }
    } else if (code == IOCTL_MSSD_SET_MONITORS) {
        MSSD_SET_MONITORS* req = nullptr;
        status = inLen >= sizeof(MSSD_SET_MONITORS) ? WdfRequestRetrieveInputBuffer(request, sizeof(MSSD_SET_MONITORS), (PVOID*)&req, nullptr)
                                                    : STATUS_BUFFER_TOO_SMALL;
        if (NT_SUCCESS(status)) status = ApplyMonitors(device, req->Monitors, req->Count);
    } else {
        Log("unknown IOCTL 0x%08lx", code);
    }
    WdfRequestComplete(request, status);
}

static NTSTATUS EvtAdapterCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES* args)
{
    Log("commit modes: %u path(s)", args->PathCount);
    return STATUS_SUCCESS;
}

static NTSTATUS FillMonitorModes(const MSSD_MONITOR& want, UINT inputCount, IDDCX_MONITOR_MODE* modes, UINT* outputCount, UINT* preferred)
{
    const std::vector<Mode> list = ModesFor(want);
    *outputCount = (UINT)list.size();
    *preferred = 0;
    if (inputCount == 0) return STATUS_SUCCESS; // size query
    if (inputCount < list.size()) return STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < list.size(); ++i) modes[i] = MonitorMode(list[i]);
    return STATUS_SUCCESS;
}

// Which seat monitor an EDID describes: its serial number is index + 1 (SeatEdid). The
// callback has no monitor object, so the sizes come from the device that owns the monitor;
// with several seats in one host process, any device with that index will do (the target
// modes, which do have the monitor, are what decides).

static NTSTATUS EvtParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* in, IDARG_OUT_PARSEMONITORDESCRIPTION* out)
{
    ULONG index = 0;
    const BYTE* edid = (const BYTE*)in->MonitorDescription.pData;
    if (edid && in->MonitorDescription.DataSize >= 16) index = (edid[12] | (edid[13] << 8) | (edid[14] << 16) | ((ULONG)edid[15] << 24)) - 1;
    MSSD_MONITOR want = { 1920, 1080, 60, 0, 0 };
    bool arriving = false;
    {
        std::lock_guard<std::mutex> lock(g_arrivingMu);
        if (g_arrivingSet) { want = g_arriving; arriving = true; }
    }
    if (!arriving) {
        std::lock_guard<std::mutex> lock(g_devicesMu);
        if (!g_devices.empty() && index < MSSD_MAX_MONITORS) want = WantOf(g_devices.back(), index);
    }
    return FillMonitorModes(want, in->MonitorModeBufferInputCount, in->pMonitorModes, &out->MonitorModeBufferOutputCount, &out->PreferredMonitorModeIdx);
}

static NTSTATUS EvtMonitorGetDefaultModes(IDDCX_MONITOR monitor, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* in, IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* out)
{
    MonitorContext* m = WdfObjectGet_MonitorContext(monitor);
    return FillMonitorModes(WantOf(m->device, m->index), in->DefaultMonitorModeBufferInputCount, in->pDefaultMonitorModes,
                            &out->DefaultMonitorModeBufferOutputCount, &out->PreferredMonitorModeIdx);
}

static NTSTATUS EvtMonitorQueryTargetModes(IDDCX_MONITOR monitor, const IDARG_IN_QUERYTARGETMODES* in, IDARG_OUT_QUERYTARGETMODES* out)
{
    MonitorContext* m = WdfObjectGet_MonitorContext(monitor);
    const std::vector<Mode> list = ModesFor(WantOf(m->device, m->index));
    out->TargetModeBufferOutputCount = (UINT)list.size();
    if (in->TargetModeBufferInputCount == 0) return STATUS_SUCCESS;
    if (in->TargetModeBufferInputCount < list.size()) return STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < list.size(); ++i) in->pTargetModes[i] = TargetMode(list[i]);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtMonitorGetPhysicalSize(IDDCX_MONITOR monitor, IDARG_OUT_MONITORGETPHYSICALSIZE* out)
{
    MonitorContext* m = WdfObjectGet_MonitorContext(monitor);
    const MSSD_MONITOR want = Normalize(WantOf(m->device, m->index));
    out->PhysicalWidth = want.WidthMm;
    out->PhysicalHeight = want.HeightMm;
    return STATUS_SUCCESS;
}

static NTSTATUS EvtMonitorAssignSwapChain(IDDCX_MONITOR monitor, const IDARG_IN_SETSWAPCHAIN* args)
{
    MonitorContext* m = WdfObjectGet_MonitorContext(monitor);
    Log("session %lu: monitor %lu: swap chain assigned", m->session, m->index);
    delete m->frames;
    m->frames = new FrameProcessor(args->hSwapChain, args->hNextSurfaceAvailable, args->RenderAdapterLuid, m->session, m->index);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtMonitorUnassignSwapChain(IDDCX_MONITOR monitor)
{
    MonitorContext* m = WdfObjectGet_MonitorContext(monitor);
    Log("session %lu: monitor %lu: swap chain unassigned", m->session, m->index);
    delete m->frames;
    m->frames = nullptr;
    return STATUS_SUCCESS;
}
