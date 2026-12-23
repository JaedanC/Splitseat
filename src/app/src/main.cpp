// Multiseat frontend: Win32 + D3D11 host for the Dear ImGui (docking,
// multi-viewport) debug and configuration UI.
#include "app.h"
#include "rawinput.h"

#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>
#include <d3d11.h>
#include <algorithm>

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static IDXGISwapChain* g_swapChain = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static bool g_occluded = false;
static UINT g_resizeW = 0, g_resizeH = 0;
static App g_app;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

static void CreateRenderTarget()
{
    ID3D11Texture2D* back = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
    back->Release();
}

static void CleanupRenderTarget()
{
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

static bool CreateDeviceD3D(HWND hwnd)
{
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                               &sd, &g_swapChain, &g_device, &got, &g_context);
    if (hr == DXGI_ERROR_UNSUPPORTED)
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                           &sd, &g_swapChain, &g_device, &got, &g_context);
    if (FAILED(hr)) return false;
    CreateRenderTarget();
    return true;
}

static void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    if (g_swapChain) { g_swapChain->Release(); g_swapChain = nullptr; }
    if (g_context) { g_context->Release(); g_context = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
}

static LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return true;
    switch (msg) {
    case WM_INPUT:
        g_rawInput.OnInput((HRAWINPUT)lp, ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0);
        break; // DefWindowProc must still run for WM_INPUT cleanup
    case WM_INPUT_DEVICE_CHANGE:
        g_rawInput.OnDeviceChange(wp, (HANDLE)lp);
        g_app.OnDevicesChanged();
        return 0;
    case WM_DEVICECHANGE:
        if (wp == 0x0007 /* DBT_DEVNODES_CHANGED */) g_app.OnDevicesChanged();
        return TRUE;
    case WM_CLOSE:
        if (!g_app.ConfirmClose()) return 0; // unsaved config: user cancelled
        if (!g_app.ConfirmExit()) return 0;  // Multiseat is on: closing turns it off
        break;
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) return 0;
        g_resizeW = LOWORD(lp);
        g_resizeH = HIWORD(lp);
        return 0;
    case WM_HOTKEY:
        g_app.OnHotkey((int)wp);
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    ImGui_ImplWin32_EnableDpiAwareness();
    const float scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));

    WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, WndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"MultiseatFrontend", nullptr };
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);
    // Open large: 90% of the primary monitor's work area, centred (at least 1600x950 scaled).
    (void)scale;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int ww = work.right - work.left, wh = work.bottom - work.top;
    const int w = std::min(ww, std::max((int)(ww * 0.9f), (int)(1600 * scale)));
    const int h = std::min(wh, std::max((int)(wh * 0.9f), (int)(950 * scale)));
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"Splitseat", WS_OVERLAPPEDWINDOW, work.left + (ww - w) / 2, work.top + (wh - h) / 2, w, h,
                              nullptr, nullptr, inst, nullptr);
    if (!CreateDeviceD3D(hwnd)) {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, inst);
        return 1;
    }
    ShowWindow(hwnd, SW_SHOWMAXIMIZED); // the Room view is laid out for a whole 1920x1080 screen
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_DockingEnable | ImGuiConfigFlags_ViewportsEnable;
    io.IniFilename = "multiseat_frontend.ini";

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.FrameRounding = 3.0f;
    style.GrabRounding = 3.0f;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    io.ConfigDpiScaleFonts = true;
    io.ConfigDpiScaleViewports = true;
    // Segoe UI reads far better than the built-in bitmap font; fall back if absent.
    if (GetFileAttributesW(LR"(C:\Windows\Fonts\segoeui.ttf)") != INVALID_FILE_ATTRIBUTES)
        io.Fonts->AddFontFromFileTTF(R"(C:\Windows\Fonts\segoeui.ttf)", 17.0f);
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
        style.WindowRounding = 0.0f;
        style.Colors[ImGuiCol_WindowBg].w = 1.0f;
    }

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);
    g_app.Init(hwnd, g_device, g_context);

    bool done = false;
    auto pump = [&] {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
    };
    // At most Options > Frame rate frames a second (60 by default; vsync alone would draw 240 on
    // a 240 Hz monitor): saves GPU and battery. "Match the monitor" (0) leaves the pacing to
    // vsync. Messages (raw input, hotkeys) are still handled while waiting for the next frame.
    HANDLE frameTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!frameTimer) frameTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    LARGE_INTEGER qpf, nextFrame;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&nextFrame);
    while (!done) {
        pump();
        if (done) break;

        // When occluded (e.g. a fullscreen game on top) keep running frames at a
        // low rate instead of pausing: pairing and the probes must stay live
        // while the user is pressing keys in another seat's window.
        if (g_occluded && g_swapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
            Sleep(50);
        else
            g_occluded = false;
        if (g_resizeW && g_resizeH) {
            CleanupRenderTarget();
            g_swapChain->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeW = g_resizeH = 0;
            CreateRenderTarget();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        g_app.Frame();
        ImGui::Render();

        const float clear[4] = { 0.08f, 0.08f, 0.10f, 1.0f };
        g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_context->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable) {
            ImGui::UpdatePlatformWindows();
            ImGui::RenderPlatformWindowsDefault();
        }
        g_occluded = g_swapChain->Present(1, 0) == DXGI_STATUS_OCCLUDED;

        const int limit = g_app.FrameLimit();
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (limit <= 0) { nextFrame = now; continue; } // vsync paces
        nextFrame.QuadPart += qpf.QuadPart / limit;
        if (now.QuadPart >= nextFrame.QuadPart) {
            nextFrame = now; // behind (a slow frame): start counting again from here
        } else if (frameTimer) {
            LARGE_INTEGER due;
            due.QuadPart = -((nextFrame.QuadPart - now.QuadPart) * 10000000 / qpf.QuadPart); // relative, 100 ns units
            SetWaitableTimer(frameTimer, &due, 0, nullptr, nullptr, FALSE);
            while (!done && MsgWaitForMultipleObjectsEx(1, &frameTimer, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1)
                pump();
        }
    }
    if (frameTimer) CloseHandle(frameTimer);

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, inst);
    return 0;
}
