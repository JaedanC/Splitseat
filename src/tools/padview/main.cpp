// MultiseatPadView.exe ("Splitseat Controller Test"): what game controllers *this session* sees.
//
// Run it inside a seat (no administrator needed) to troubleshoot that seat: every controller the
// way each Windows API shows it here, drawn live, plus every controller on the PC and whether
// this session may open it (the access filter gives each controller to one seat).
//   XInput     users 1-4 (Xbox-style controllers; what most PC games read)
//   GameInput  its devices, as a gamepad or as a raw controller (or why it is not available)
//   Raw input  HID game controllers' reports (what some games and browsers read)
//   On this PC every HID game controller collection: open here (yours) / denied (another seat's)
#include <windows.h>
#include <wtsapi32.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <d3d11.h>

#include <GameInput.h>

#include <imgui.h>
#include <imgui_internal.h> // ImBezierCubicCalc
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {

// ------------------------------------------------------------------ helpers

std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string Upper(std::string s)
{
    for (char& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

const ImVec4 kDim(0.60f, 0.62f, 0.66f, 1), kGood(0.35f, 0.85f, 0.45f, 1), kWarn(1.0f, 0.75f, 0.30f, 1), kBad(1.0f, 0.40f, 0.40f, 1);
const ImVec4 kAccent(0.35f, 0.65f, 1.0f, 1);
ImU32 Col(const ImVec4& c, float a = 1.0f) { return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * a)); }

// ------------------------------------------------------------------ the drawn controller

// A controller's state in XInput's terms, whichever API it came from.
struct Pad {
    enum : uint16_t {
        Up = 0x0001, Down = 0x0002, Left = 0x0004, Right = 0x0008, Start = 0x0010, Back = 0x0020,
        LeftThumb = 0x0040, RightThumb = 0x0080, LB = 0x0100, RB = 0x0200, Guide = 0x0400,
        A = 0x1000, B = 0x2000, X = 0x4000, Y = 0x8000,
    };
    uint16_t buttons = 0;
    float lx = 0, ly = 0, rx = 0, ry = 0; // -1..1, up positive
    float lt = 0, rt = 0;                 // 0..1
};

// Draws the controller at the cursor, 'w' wide, and moves the cursor below it.
void DrawPad(const Pad& p, float w, const char* centre)
{
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 o = ImGui::GetCursorScreenPos();
    const float H = w * 0.76f;
    ImGui::Dummy(ImVec2(w, H));
    auto P = [&](float u, float v) { return ImVec2(o.x + u * w, o.y + v * w); };
    const ImU32 dark = Col(ImVec4(0.11f, 0.11f, 0.13f, 1)), idle = Col(ImVec4(0.42f, 0.44f, 0.48f, 1)), on = Col(kAccent);
    const ImU32 edge = Col(ImVec4(0.62f, 0.66f, 0.74f, 0.9f));
    auto held = [&](uint16_t m) { return (p.buttons & m) != 0; };

    // Triggers and bumpers above the body.
    auto trigger = [&](float u, float v, const char* label) {
        const ImVec2 a(P(u, 0).x - 0.09f * w, P(0, 0.04f).y - 0.022f * w), b(P(u, 0).x + 0.09f * w, P(0, 0.04f).y + 0.022f * w);
        dl->AddRectFilled(a, b, dark, w * 0.014f);
        if (v > 0.01f) dl->AddRectFilled(a, ImVec2(a.x + (b.x - a.x) * v, b.y), on, w * 0.014f);
        dl->AddRect(a, b, edge, w * 0.014f, 0, 1.2f);
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), IM_COL32_WHITE, label);
    };
    trigger(0.22f, p.lt, "LT");
    trigger(0.78f, p.rt, "RT");
    auto bumper = [&](float u, bool h, const char* label) {
        const ImVec2 a(P(u, 0).x - 0.10f * w, P(0, 0.104f).y - 0.02f * w), b(P(u, 0).x + 0.10f * w, P(0, 0.104f).y + 0.02f * w);
        dl->AddRectFilled(a, b, h ? on : idle, w * 0.02f);
        const ImVec2 ts = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2((a.x + b.x - ts.x) / 2, (a.y + b.y - ts.y) / 2), IM_COL32_WHITE, label);
    };
    bumper(0.22f, held(Pad::LB), "LB");
    bumper(0.78f, held(Pad::RB), "RB");

    // Body: the right half as cubic segments, the left half its mirror image.
    static const float kRight[][6] = {
        { 0.56f, 0.165f, 0.60f, 0.165f, 0.645f, 0.163f }, { 0.70f, 0.160f, 0.75f, 0.128f, 0.80f, 0.128f },
        { 0.87f, 0.128f, 0.915f, 0.18f, 0.935f, 0.26f },  { 0.965f, 0.36f, 0.995f, 0.52f, 0.99f, 0.63f },
        { 0.985f, 0.735f, 0.905f, 0.75f, 0.865f, 0.715f }, { 0.815f, 0.68f, 0.775f, 0.59f, 0.725f, 0.57f },
        { 0.66f, 0.548f, 0.57f, 0.545f, 0.50f, 0.545f },
    };
    std::vector<ImVec2> half{ ImVec2(0.50f, 0.165f) };
    for (const auto& c : kRight) {
        const ImVec2 p0 = half.back();
        for (int k = 1; k <= 10; ++k)
            half.push_back(ImBezierCubicCalc(p0, ImVec2(c[0], c[1]), ImVec2(c[2], c[3]), ImVec2(c[4], c[5]), k / 10.0f));
    }
    std::vector<ImVec2> outline;
    for (const ImVec2& q : half) outline.push_back(P(q.x, q.y));
    for (size_t k = half.size() - 1; k-- > 1;) outline.push_back(P(1.0f - half[k].x, half[k].y));
    dl->AddConcavePolyFilled(outline.data(), (int)outline.size(), Col(ImVec4(0.19f, 0.20f, 0.23f, 1)));
    dl->AddPolyline(outline.data(), (int)outline.size(), edge, ImDrawFlags_Closed, 2.0f);

    // Sticks: the dot shows the position; the ring lights when the stick is clicked in.
    auto stick = [&](ImVec2 c, float x, float y, bool click) {
        const float r = 0.062f * w;
        dl->AddCircleFilled(c, r * 1.25f, dark, 32);
        dl->AddCircle(c, r * 1.25f, click ? on : Col(ImVec4(0.62f, 0.66f, 0.74f, 0.6f)), 32, click ? 3.0f : 1.5f);
        const bool moved = std::fabs(x) > 0.12f || std::fabs(y) > 0.12f;
        dl->AddCircleFilled(ImVec2(c.x + x * r * 0.7f, c.y - y * r * 0.7f), r * 0.6f, moved ? on : idle, 28);
    };
    stick(P(0.255f, 0.33f), p.lx, p.ly, held(Pad::LeftThumb));
    stick(P(0.625f, 0.47f), p.rx, p.ry, held(Pad::RightThumb));
    // D-pad.
    {
        const ImVec2 c = P(0.375f, 0.47f);
        const float a = 0.059f * w, t = 0.021f * w;
        dl->AddRectFilled(ImVec2(c.x - a, c.y - t), ImVec2(c.x + a, c.y + t), dark, w * 0.006f);
        dl->AddRectFilled(ImVec2(c.x - t, c.y - a), ImVec2(c.x + t, c.y + a), dark, w * 0.006f);
        auto arm = [&](float dx, float dy, uint16_t m) {
            if (!held(m)) return;
            const ImVec2 q(c.x + dx * 0.038f * w, c.y + dy * 0.038f * w);
            dl->AddRectFilled(ImVec2(q.x - t, q.y - t), ImVec2(q.x + t, q.y + t), on, w * 0.006f);
        };
        arm(0, -1, Pad::Up);
        arm(0, 1, Pad::Down);
        arm(-1, 0, Pad::Left);
        arm(1, 0, Pad::Right);
    }
    // Face buttons, View, Menu and the Xbox button (with this card's number in it).
    struct Face { uint16_t m; const char* label; float u, v; ImVec4 c; };
    const Face face[] = {
        { Pad::A, "A", 0.745f, 0.388f, ImVec4(0.30f, 0.80f, 0.35f, 1) }, { Pad::B, "B", 0.80f, 0.33f, ImVec4(0.90f, 0.30f, 0.30f, 1) },
        { Pad::X, "X", 0.69f, 0.33f, ImVec4(0.30f, 0.55f, 0.95f, 1) },   { Pad::Y, "Y", 0.745f, 0.272f, ImVec4(0.95f, 0.80f, 0.25f, 1) },
    };
    for (const Face& f : face) {
        dl->AddCircleFilled(P(f.u, f.v), 0.027f * w, Col(f.c, held(f.m) ? 1.0f : 0.28f), 24);
        const ImVec2 ts = ImGui::CalcTextSize(f.label);
        dl->AddText(ImVec2(P(f.u, f.v).x - ts.x / 2, P(f.u, f.v).y - ts.y / 2), IM_COL32_WHITE, f.label);
    }
    dl->AddCircleFilled(P(0.43f, 0.33f), 0.018f * w, held(Pad::Back) ? on : idle, 20);
    dl->AddCircleFilled(P(0.57f, 0.33f), 0.018f * w, held(Pad::Start) ? on : idle, 20);
    dl->AddCircleFilled(P(0.50f, 0.235f), 0.042f * w, held(Pad::Guide) ? on : dark, 32);
    dl->AddCircle(P(0.50f, 0.235f), 0.042f * w, Col(ImVec4(0.75f, 0.85f, 1.0f, 0.8f)), 32, 2.0f);
    if (centre && *centre) {
        ImFont* font = ImGui::GetFont();
        const float size = ImGui::GetFontSize() * 1.3f;
        const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, centre);
        dl->AddText(font, size, ImVec2(P(0.5f, 0).x - ts.x / 2, P(0, 0.235f).y - ts.y / 2), IM_COL32_WHITE, centre);
    }
}

// ------------------------------------------------------------------ XInput

struct XGamepad { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
struct XState { DWORD packet; XGamepad pad; };
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XState*);
XInputGetStateFn g_xinputGetState = nullptr;

struct XSlot { bool connected = false; DWORD packet = 0; Pad pad; double nextTry = 0; };
XSlot g_x[4];

float Axis(SHORT v) { return std::max(-1.0f, v / 32767.0f); }

void PollXInput(double now)
{
    for (DWORD u = 0; u < 4 && g_xinputGetState; ++u) {
        XSlot& s = g_x[u];
        if (!s.connected && now < s.nextTry) continue; // XInput is slow on empty slots: once a second
        XState st{};
        s.connected = g_xinputGetState(u, &st) == ERROR_SUCCESS;
        if (!s.connected) { s.nextTry = now + 1.0; continue; }
        s.packet = st.packet;
        s.pad.buttons = st.pad.buttons;
        s.pad.lx = Axis(st.pad.lx);
        s.pad.ly = Axis(st.pad.ly);
        s.pad.rx = Axis(st.pad.rx);
        s.pad.ry = Axis(st.pad.ry);
        s.pad.lt = st.pad.lt / 255.0f;
        s.pad.rt = st.pad.rt / 255.0f;
    }
}

// ------------------------------------------------------------------ GameInput

IGameInput* g_gameInput = nullptr;
HRESULT g_gameInputError = S_OK;
// Kept up to date by GameInput's device callback (on its own thread): connected devices.
std::mutex g_giMutex;
std::vector<IGameInputDevice*> g_giDevices;
GameInputCallbackToken g_giToken = 0;

void CALLBACK OnGameInputDevice(GameInputCallbackToken, void*, IGameInputDevice* d, uint64_t, GameInputDeviceStatus now, GameInputDeviceStatus)
{
    std::lock_guard<std::mutex> lock(g_giMutex);
    auto it = std::find(g_giDevices.begin(), g_giDevices.end(), d);
    if ((now & GameInputDeviceConnected) && it == g_giDevices.end()) {
        d->AddRef();
        g_giDevices.push_back(d);
    } else if (!(now & GameInputDeviceConnected) && it != g_giDevices.end()) {
        (*it)->Release();
        g_giDevices.erase(it);
    }
}

void WatchGameInput()
{
    if (g_gameInput)
        g_gameInput->RegisterDeviceCallback(nullptr, GameInputKindController | GameInputKindGamepad, GameInputDeviceConnected,
                                            GameInputAsyncEnumeration, nullptr, OnGameInputDevice, &g_giToken);
}

// ------------------------------------------------------------------ raw input

struct RawPad {
    std::string path, product;
    std::vector<uint8_t> preparsed;
    std::vector<USAGE> buttons;
    std::map<USAGE, float> axes; // generic desktop usage -> -1..1
    int hat = -1;                // 0-7, -1 centred
    double last = -100;
    uint64_t reports = 0;
};
std::map<HANDLE, RawPad> g_raw;

std::string ProductOf(const std::wstring& path)
{
    HANDLE h = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    wchar_t name[128] = {};
    std::string out;
    if (HidD_GetProductString(h, name, sizeof(name))) out = Narrow(name);
    CloseHandle(h);
    return out;
}

void OnRawInput(HRAWINPUT h, double now)
{
    UINT size = 0;
    GetRawInputData(h, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
    if (!size || size > 8192) return;
    alignas(8) BYTE buf[8192];
    if (GetRawInputData(h, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) != size) return;
    const RAWINPUT* ri = (const RAWINPUT*)buf;
    if (ri->header.dwType != RIM_TYPEHID || !ri->data.hid.dwCount) return;
    RawPad& p = g_raw[ri->header.hDevice];
    if (p.preparsed.empty()) {
        wchar_t name[512] = {};
        UINT n = 511;
        GetRawInputDeviceInfoW(ri->header.hDevice, RIDI_DEVICENAME, name, &n);
        p.path = Narrow(name);
        p.product = ProductOf(name);
        UINT ps = 0;
        GetRawInputDeviceInfoW(ri->header.hDevice, RIDI_PREPARSEDDATA, nullptr, &ps);
        if (!ps || ps > 65536) return;
        p.preparsed.resize(ps);
        if (GetRawInputDeviceInfoW(ri->header.hDevice, RIDI_PREPARSEDDATA, p.preparsed.data(), &ps) == (UINT)-1) { p.preparsed.clear(); return; }
    }
    ++p.reports;
    p.last = now;
    const PHIDP_PREPARSED_DATA pp = (PHIDP_PREPARSED_DATA)p.preparsed.data();
    PCHAR report = (PCHAR)ri->data.hid.bRawData + (size_t)(ri->data.hid.dwCount - 1) * ri->data.hid.dwSizeHid;
    const ULONG len = ri->data.hid.dwSizeHid;
    USAGE usages[64];
    ULONG nu = 64;
    p.buttons.clear();
    if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, usages, &nu, pp, report, len) == HIDP_STATUS_SUCCESS)
        p.buttons.assign(usages, usages + nu);
    HIDP_CAPS caps{};
    if (HidP_GetCaps(pp, &caps) != HIDP_STATUS_SUCCESS) return;
    USHORT count = std::min<USHORT>(caps.NumberInputValueCaps, 64);
    HIDP_VALUE_CAPS vc[64];
    if (!count || HidP_GetValueCaps(HidP_Input, vc, &count, pp) != HIDP_STATUS_SUCCESS) return;
    p.hat = -1;
    for (USHORT i = 0; i < count; ++i) {
        const USAGE page = vc[i].UsagePage;
        const USAGE u = vc[i].IsRange ? vc[i].Range.UsageMin : vc[i].NotRange.Usage;
        ULONG raw = 0;
        if (HidP_GetUsageValue(HidP_Input, page, vc[i].LinkCollection, u, &raw, pp, report, len) != HIDP_STATUS_SUCCESS) continue;
        const LONG lo = vc[i].LogicalMin, hi = vc[i].LogicalMax;
        LONG v = (LONG)raw;
        if (lo < 0 && vc[i].BitSize > 0 && vc[i].BitSize < 32 && (raw & (1ul << (vc[i].BitSize - 1)))) v = (LONG)(raw | ~((1ul << vc[i].BitSize) - 1));
        if (page == HID_USAGE_PAGE_GENERIC && u == HID_USAGE_GENERIC_HATSWITCH) {
            p.hat = v >= lo && v <= hi && hi > lo ? (int)((v - lo) * 8 / (hi - lo + 1)) : -1;
            continue;
        }
        const double span = hi > lo ? (double)hi - lo : 65535.0;
        const float f = (float)std::clamp((v - lo) / span * 2.0 - 1.0, -1.0, 1.0);
        // Simulation page Brake/Accelerator (Xbox Bluetooth triggers) as Rx/Ry-like 0x1C4/0x1C5.
        p.axes[page == HID_USAGE_PAGE_GENERIC ? u : (USAGE)(0x100 + u)] = f;
    }
}

// A generic HID pad as a Pad: buttons 1-10 = A B X Y LB RB View Menu LS RS (the usual order of
// Xbox-style pads), X/Y left stick; Z/Rz right with Rx/Ry the triggers (most generic pads), or
// Rx/Ry right with Z both triggers (Xbox's DirectInput layout).
Pad PadFromRaw(const RawPad& r)
{
    Pad p;
    static const uint16_t kOrder[10] = { Pad::A, Pad::B, Pad::X, Pad::Y, Pad::LB, Pad::RB, Pad::Back, Pad::Start, Pad::LeftThumb, Pad::RightThumb };
    for (USAGE b : r.buttons)
        if (b >= 1 && b <= 10) p.buttons |= kOrder[b - 1];
    static const uint16_t kHat[8] = { Pad::Up, Pad::Up | Pad::Right, Pad::Right, Pad::Down | Pad::Right, Pad::Down, Pad::Down | Pad::Left, Pad::Left, Pad::Up | Pad::Left };
    if (r.hat >= 0 && r.hat < 8) p.buttons |= kHat[r.hat];
    auto get = [&](USAGE u) { auto it = r.axes.find(u); return it == r.axes.end() ? 0.0f : it->second; };
    auto has = [&](USAGE u) { return r.axes.count(u) > 0; };
    p.lx = get(HID_USAGE_GENERIC_X);
    p.ly = -get(HID_USAGE_GENERIC_Y);
    if (has(HID_USAGE_GENERIC_RZ)) {
        p.rx = get(HID_USAGE_GENERIC_Z);
        p.ry = -get(HID_USAGE_GENERIC_RZ);
        p.lt = has(HID_USAGE_GENERIC_RX) ? (get(HID_USAGE_GENERIC_RX) + 1) / 2 : 0;
        p.rt = has(HID_USAGE_GENERIC_RY) ? (get(HID_USAGE_GENERIC_RY) + 1) / 2 : 0;
    } else {
        p.rx = get(HID_USAGE_GENERIC_RX);
        p.ry = -get(HID_USAGE_GENERIC_RY);
        p.lt = std::max(0.0f, get(HID_USAGE_GENERIC_Z));
        p.rt = std::max(0.0f, -get(HID_USAGE_GENERIC_Z));
    }
    if (has(0x100 + 0xC5)) p.lt = (get(0x100 + 0xC5) + 1) / 2; // Brake
    if (has(0x100 + 0xC4)) p.rt = (get(0x100 + 0xC4) + 1) / 2; // Accelerator
    return p;
}

// ------------------------------------------------------------------ controllers on this PC

struct HidEntry {
    std::string instance, product, vidPid;
    bool opened = false;
    DWORD error = 0;
};
// Listed on a thread of its own every 2 s (or at once after a device change): opening every HID
// device takes too long for the window's frame.
std::mutex g_hidMutex;
std::vector<HidEntry> g_hid;
HANDLE g_hidWake = nullptr;

std::vector<HidEntry> ListHidControllers()
{
    std::vector<HidEntry> found;
    GUID hidGuid;
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO set = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return found;
    SP_DEVICE_INTERFACE_DATA iface{ sizeof(iface) };
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &hidGuid, i, &iface); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        std::vector<BYTE> buf(need);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(*detail);
        SP_DEVINFO_DATA dev{ sizeof(dev) };
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, &dev)) continue;
        wchar_t hw[2048] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, nullptr, (BYTE*)hw, sizeof(hw) - 4, nullptr)) continue;
        bool game = false;
        for (const wchar_t* p = hw; *p; p += wcslen(p) + 1)
            game |= _wcsicmp(p, L"HID_DEVICE_SYSTEM_GAME") == 0;
        if (!game) continue;
        HidEntry e;
        wchar_t inst[512] = {};
        if (SetupDiGetDeviceInstanceIdW(set, &dev, inst, 511, nullptr)) e.instance = Upper(Narrow(inst));
        // The same open a game makes: read/write. The access filter refuses another seat's.
        HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            e.error = GetLastError();
            h = CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        } else {
            e.opened = true;
        }
        if (h != INVALID_HANDLE_VALUE) {
            wchar_t name[128] = {};
            if (HidD_GetProductString(h, name, sizeof(name))) e.product = Narrow(name);
            HIDD_ATTRIBUTES at{ sizeof(at) };
            if (HidD_GetAttributes(h, &at)) {
                char vp[16];
                snprintf(vp, sizeof(vp), "%04X:%04X", at.VendorID, at.ProductID);
                e.vidPid = vp;
            }
            CloseHandle(h);
        }
        if (e.product.empty()) {
            wchar_t desc[256] = {};
            if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_DEVICEDESC, nullptr, (BYTE*)desc, sizeof(desc) - 2, nullptr)) e.product = Narrow(desc);
        }
        found.push_back(std::move(e));
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

void HidListThread()
{
    for (;;) {
        std::vector<HidEntry> list = ListHidControllers();
        {
            std::lock_guard<std::mutex> lock(g_hidMutex);
            g_hid.swap(list);
        }
        WaitForSingleObject(g_hidWake, 2000);
    }
}

// ------------------------------------------------------------------ the window

std::string g_sessionText;

void Card(const char* title, const ImVec4& titleColour, float w, const std::function<void()>& body)
{
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.13f, 0.135f, 0.155f, 1));
    ImGui::BeginChild(title, ImVec2(w, 0), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders);
    const char* hidden = strstr(title, "##"); // "visible##unique id"
    ImGui::TextColored(titleColour, "%.*s", hidden ? (int)(hidden - title) : (int)strlen(title), title);
    body();
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::EndGroup();
}

// Lays cards out in rows of as many as fit.
struct Flow {
    float cardW, avail;
    int index = 0;
    void Next()
    {
        const int perRow = std::max(1, (int)((avail + ImGui::GetStyle().ItemSpacing.x) / (cardW + ImGui::GetStyle().ItemSpacing.x)));
        if (index++ % perRow) ImGui::SameLine();
    }
};

void Frame()
{
    const double now = ImGui::GetTime();
    PollXInput(now);

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("##main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    const float fs = ImGui::GetFontSize();
    ImGui::TextUnformatted("Splitseat Controller Test");
    ImGui::SameLine();
    ImGui::TextColored(kDim, "%s   %.0f fps", g_sessionText.c_str(), ImGui::GetIO().Framerate);
    ImGui::TextColored(kDim, "What game controllers this session sees, the way games see them. Run it in a seat to check that seat.");
    const float cardW = fs * 17;
    const float padW = cardW - ImGui::GetStyle().WindowPadding.x * 2 - fs * 0.3f;

    // ---- XInput
    ImGui::SeparatorText("XInput  (Xbox-style controllers: what most PC games read)");
    if (!g_xinputGetState) ImGui::TextColored(kBad, "XInput 1.4 is not available.");
    {
        Flow flow{ cardW, ImGui::GetContentRegionAvail().x };
        int shown = 0;
        for (int u = 0; u < 4; ++u) {
            if (!g_x[u].connected) continue;
            flow.Next();
            char title[32];
            snprintf(title, sizeof(title), "Player %d", u + 1);
            char centre[4];
            snprintf(centre, sizeof(centre), "%d", u + 1);
            Card(title, kGood, cardW, [&] { DrawPad(g_x[u].pad, padW, centre); ImGui::TextColored(kDim, "packet %lu", g_x[u].packet); });
            ++shown;
        }
        if (!shown) ImGui::TextColored(kDim, "No XInput controller in this session.");
    }

    // ---- GameInput
    ImGui::SeparatorText("GameInput  (newer games, Store / Game Pass games)");
    if (!g_gameInput) {
        ImGui::TextColored(kWarn, "GameInput is not available in this session (0x%08lX).", (unsigned long)g_gameInputError);
        if (g_gameInputError == (HRESULT)0xD0000034)
            ImGui::TextColored(kDim, "Windows' GameInput service only serves the console session (the Desktop); seats get none.");
    } else {
        Flow flow{ cardW, ImGui::GetContentRegionAvail().x };
        int shown = 0;
        std::vector<IGameInputDevice*> devices;
        {
            std::lock_guard<std::mutex> lock(g_giMutex);
            devices = g_giDevices;
            for (auto* d : devices) d->AddRef();
        }
        for (IGameInputDevice* d : devices) {
            const GameInputDeviceInfo* info = d->GetDeviceInfo();
            IGameInputReading* reading = nullptr;
            GameInputGamepadState g{};
            bool gamepad = false;
            if (SUCCEEDED(g_gameInput->GetCurrentReading(GameInputKindGamepad, d, &reading)) && reading) {
                gamepad = reading->GetGamepadState(&g);
                reading->Release();
            }
            char title[96];
            snprintf(title, sizeof(title), "%s %04X:%04X##gi%p", gamepad ? "Gamepad" : "Controller", info->vendorId, info->productId, (void*)d);
            flow.Next();
            Card(title, kGood, cardW, [&] {
                if (gamepad) {
                    Pad p;
                    const struct { uint32_t gi; uint16_t x; } kMap[] = {
                        { GameInputGamepadMenu, Pad::Start }, { GameInputGamepadView, Pad::Back }, { GameInputGamepadA, Pad::A },
                        { GameInputGamepadB, Pad::B }, { GameInputGamepadX, Pad::X }, { GameInputGamepadY, Pad::Y },
                        { GameInputGamepadDPadUp, Pad::Up }, { GameInputGamepadDPadDown, Pad::Down }, { GameInputGamepadDPadLeft, Pad::Left },
                        { GameInputGamepadDPadRight, Pad::Right }, { GameInputGamepadLeftShoulder, Pad::LB }, { GameInputGamepadRightShoulder, Pad::RB },
                        { GameInputGamepadLeftThumbstick, Pad::LeftThumb }, { GameInputGamepadRightThumbstick, Pad::RightThumb },
                    };
                    for (auto& m : kMap)
                        if (g.buttons & m.gi) p.buttons |= m.x;
                    p.lx = g.leftThumbstickX; p.ly = g.leftThumbstickY;
                    p.rx = g.rightThumbstickX; p.ry = g.rightThumbstickY;
                    p.lt = g.leftTrigger; p.rt = g.rightTrigger;
                    DrawPad(p, padW, "");
                } else {
                    // Not mapped to a gamepad: its buttons and axes as they are.
                    if (SUCCEEDED(g_gameInput->GetCurrentReading(GameInputKindController, d, &reading)) && reading) {
                        bool pressed[64] = {};
                        float axes[16] = {};
                        const uint32_t nb = reading->GetControllerButtonState(64, pressed);
                        const uint32_t na = reading->GetControllerAxisState(16, axes);
                        std::string held;
                        for (uint32_t i = 0; i < nb; ++i)
                            if (pressed[i]) held += (held.empty() ? "" : " ") + std::to_string(i + 1);
                        ImGui::Text("Buttons held: %s", held.empty() ? "none" : held.c_str());
                        for (uint32_t i = 0; i < na && i < 8; ++i) {
                            char label[16];
                            snprintf(label, sizeof(label), "axis %u", i + 1);
                            ImGui::ProgressBar(axes[i], ImVec2(-1, fs * 0.9f), label);
                        }
                        reading->Release();
                    } else {
                        ImGui::TextColored(kDim, "No reading yet.");
                    }
                }
            });
            ++shown;
        }
        for (auto* d : devices) d->Release();
        if (!shown) ImGui::TextColored(kDim, "GameInput sees no controller in this session.");
    }

    // ---- Raw input
    ImGui::SeparatorText("Raw input  (HID game controllers: some games, browsers)");
    {
        Flow flow{ cardW, ImGui::GetContentRegionAvail().x };
        int shown = 0;
        for (auto& [h, r] : g_raw) {
            if (r.preparsed.empty()) continue;
            flow.Next();
            const bool live = now - r.last < 0.6;
            char title[160];
            snprintf(title, sizeof(title), "%s##raw%p", r.product.empty() ? "HID controller" : r.product.c_str(), (void*)h);
            Card(title, live ? kGood : kDim, cardW, [&] {
                DrawPad(PadFromRaw(r), padW, "");
                std::string held;
                for (USAGE b : r.buttons) held += (held.empty() ? "" : " ") + std::to_string(b);
                ImGui::TextColored(kDim, "%llu reports; buttons %s", (unsigned long long)r.reports, held.empty() ? "none" : held.c_str());
            });
            ++shown;
        }
        if (!shown)
            ImGui::TextColored(kDim, "No raw input from a game controller yet (press something). XInput controllers send none: Windows' Xbox driver hides them from raw input.");
    }

    // ---- Every controller on the PC, and whether this session may use it
    ImGui::SeparatorText("Controllers on this PC  (HID game controllers)");
    std::vector<HidEntry> hid;
    {
        std::lock_guard<std::mutex> lock(g_hidMutex);
        hid = g_hid;
    }
    if (hid.empty()) ImGui::TextColored(kDim, "None.");
    else if (ImGui::BeginTable("hid", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("This session", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Device", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableHeadersRow();
        for (const HidEntry& e : hid) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%s%s%s", e.product.c_str(), e.vidPid.empty() ? "" : "  ", e.vidPid.c_str());
            ImGui::TableNextColumn();
            if (e.opened) ImGui::TextColored(kGood, "yours (opens here)");
            else if (e.error == ERROR_ACCESS_DENIED) ImGui::TextColored(kWarn, "another seat's (denied)");
            else ImGui::TextColored(kBad, "cannot open (error %lu)", e.error);
            ImGui::TableNextColumn();
            ImGui::TextColored(kDim, "%s", e.instance.c_str());
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

// ------------------------------------------------------------------ Win32 + D3D11

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
UINT g_resizeW = 0, g_resizeH = 0;

void CreateRenderTarget()
{
    ID3D11Texture2D* back = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
    back->Release();
}

void CleanupRenderTarget()
{
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

bool CreateDeviceD3D(HWND hwnd)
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
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swapChain,
                                               &g_device, &got, &g_context);
    if (FAILED(hr)) // no GPU in this session (or the VM's): software
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd, &g_swapChain,
                                           &g_device, &got, &g_context);
    if (FAILED(hr)) return false;
    CreateRenderTarget();
    return true;
}

void RegisterRawInput(HWND hwnd)
{
    // Game pads and joysticks, also while another window has the focus.
    const RAWINPUTDEVICE rid[2] = { { 0x01, 0x05, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd }, { 0x01, 0x04, RIDEV_INPUTSINK | RIDEV_DEVNOTIFY, hwnd } };
    RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE));
}

LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return true;
    switch (msg) {
    case WM_INPUT:
        OnRawInput((HRAWINPUT)lp, ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0);
        break;
    case WM_INPUT_DEVICE_CHANGE:
        if (wp == GIDC_REMOVAL) g_raw.erase((HANDLE)lp);
        return 0;
    case WM_DEVICECHANGE:
        if (g_hidWake) SetEvent(g_hidWake); // list the controllers again now
        return TRUE;
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) return 0;
        g_resizeW = LOWORD(lp);
        g_resizeH = HIWORD(lp);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    ImGui_ImplWin32_EnableDpiAwareness();
    const float scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));

    // Which session this is, for the title: "Session 4, multiseat#1, seat2".
    {
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        LPWSTR station = nullptr, user = nullptr;
        DWORD n = 0;
        WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSWinStationName, &station, &n);
        WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSUserName, &user, &n);
        char buf[256];
        snprintf(buf, sizeof(buf), "Session %lu   %s   user %s", session, station ? Narrow(station).c_str() : "", user ? Narrow(user).c_str() : "");
        g_sessionText = buf;
        if (station) WTSFreeMemory(station);
        if (user) WTSFreeMemory(user);
    }

    WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, WndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"SplitseatPadView", nullptr };
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    RegisterClassExW(&wc);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int ww = work.right - work.left, wh = work.bottom - work.top;
    const int w = std::min(ww, (int)(1280 * scale)), h = std::min(wh, (int)(900 * scale));
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"Splitseat Controller Test", WS_OVERLAPPEDWINDOW, work.left + (ww - w) / 2, work.top + (wh - h) / 2,
                              w, h, nullptr, nullptr, inst, nullptr);
    if (!CreateDeviceD3D(hwnd)) return 1;
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    // XInput and GameInput, loaded at run time (either may be missing on older Windows).
    if (HMODULE xi = LoadLibraryW(L"xinput1_4.dll")) g_xinputGetState = (XInputGetStateFn)GetProcAddress(xi, "XInputGetState");
    using GameInputCreateFn = HRESULT(WINAPI*)(IGameInput**);
    HMODULE gi = LoadLibraryW(L"GameInput.dll");
    auto create = gi ? (GameInputCreateFn)GetProcAddress(gi, "GameInputCreate") : nullptr;
    g_gameInputError = create ? create(&g_gameInput) : E_NOINTERFACE;
    if (FAILED(g_gameInputError)) g_gameInput = nullptr;
    // After GameInput: it registers raw input for controllers in this process too, and a process
    // has one raw input window per device type.
    RegisterRawInput(hwnd);
    WatchGameInput();
    g_hidWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread(HidListThread).detach();

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.FrameRounding = 3.0f;
    style.ChildRounding = 6.0f;
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
    if (GetFileAttributesW(LR"(C:\Windows\Fonts\segoeui.ttf)") != INVALID_FILE_ATTRIBUTES)
        io.Fonts->AddFontFromFileTTF(R"(C:\Windows\Fonts\segoeui.ttf)", 17.0f);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    bool done = false;
    double nextRegister = 0;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        if (g_resizeW && g_resizeH) {
            CleanupRenderTarget();
            g_swapChain->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeW = g_resizeH = 0;
            CreateRenderTarget();
        }
        // GameInput may take the raw input registration back: claim it again now and then.
        if (ImGui::GetTime() > nextRegister) {
            nextRegister = ImGui::GetTime() + 2.0;
            RegisterRawInput(hwnd);
        }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        Frame();
        ImGui::Render();
        const float clear[4] = { 0.08f, 0.08f, 0.10f, 1.0f };
        g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_context->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swapChain->Present(1, 0); // vsync paces it
    }
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    if (g_gameInput && g_giToken) g_gameInput->UnregisterCallback(g_giToken, 1000000);
    {
        std::lock_guard<std::mutex> lock(g_giMutex);
        for (auto* d : g_giDevices) d->Release();
        g_giDevices.clear();
    }
    if (g_gameInput) g_gameInput->Release();
    CleanupRenderTarget();
    if (g_swapChain) g_swapChain->Release();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
    return 0;
}
