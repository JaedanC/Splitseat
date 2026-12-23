// MultiseatVInputCtl: command-line front end for the Multiseat virtual input
// driver (the same client code drives the frontend's Virtual Input window).
//
// Install (elevated, on the test VM; no WDK needed there):
//   MultiseatVInputCtl install <path>\MultiseatVInput.inf
//   MultiseatVInputCtl uninstall
// Use (elevated: the control interface is admin-only):
//   MultiseatVInputCtl create keyboard|mouse [index]   -> prints the device id
//   MultiseatVInputCtl list
//   MultiseatVInputCtl destroy <id>|all
//   MultiseatVInputCtl type <id> "text"                (US layout)
//   MultiseatVInputCtl key <id> ctrl+shift+esc         (modifiers + one key)
//   MultiseatVInputCtl move <id> <dx> <dy>
//   MultiseatVInputCtl click <id> [left|right|middle]
//   MultiseatVInputCtl scroll <id> <notches>
//   MultiseatVInputCtl demo                            (creates, types, draws a square, removes)
//   MultiseatVInputCtl create xpad|gpad [index]        XInput pad / GameInput pad
//   MultiseatVInputCtl pad <id> a+b lx=32767 lt=255    hold buttons/axes for a moment
//   MultiseatVInputCtl paddemo <id>                    circles both sticks, presses A B X Y
//   MultiseatVInputCtl probe [seconds]                 what XInput and GameInput see (needs no
//                                                      elevation: run it in a seat to test that seat)
#include <multiseat/vinput_client.h>

#include <GameInput.h>
#include <setupapi.h>

#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using multiseat::VInputClient;
using multiseat::VInputState;

namespace {

void Usage()
{
    printf("MultiseatVInputCtl - virtual keyboards and mice for testing (run elevated)\n"
           "  install <inf>                 install the driver (test signing must be on)\n"
           "  uninstall                     remove the driver's device\n"
           "  create keyboard|mouse [index] create a virtual device, prints its id\n"
           "  list                          list virtual devices\n"
           "  destroy <id>|all              remove virtual devices\n"
           "  type <id> \"text\"              type text (US layout)\n"
           "  key <id> <combo>              e.g. enter, f5, ctrl+shift+esc, win+r\n"
           "  move <id> <dx> <dy>           relative mouse move\n"
           "  click <id> [left|right|middle]\n"
           "  scroll <id> <notches>\n"
           "  demo                          create, type, draw a square, remove\n"
           "  create xpad|gpad [index]      virtual XInput pad / GameInput pad\n"
           "  pad <id> <a+b lx=32767 ...>   hold buttons/axes 0.5 s (a b x y lb rb back start\n"
           "                                ls rs guide up down left right; lx ly rx ry lt rt=value)\n"
           "  paddemo <id>                  circle both sticks, press A B X Y\n"
           "  probe [seconds] [raw]         print what XInput, GameInput and raw input see (default\n"
           "                                10 s); raw: without GameInput, which takes the raw input\n");
}

using multiseat::PadState;

bool ParsePad(const std::string& spec, PadState& s)
{
    static const struct { const char* name; uint16_t mask; } kButtons[] = {
        { "a", PadState::A }, { "b", PadState::B }, { "x", PadState::X }, { "y", PadState::Y },
        { "lb", PadState::LeftShoulder }, { "rb", PadState::RightShoulder }, { "back", PadState::Back },
        { "start", PadState::Start }, { "ls", PadState::LeftThumb }, { "rs", PadState::RightThumb },
        { "guide", PadState::Guide }, { "up", PadState::Up }, { "down", PadState::Down },
        { "left", PadState::Left }, { "right", PadState::Right },
    };
    size_t start = 0;
    while (start <= spec.size()) {
        size_t end = spec.find_first_of("+ ", start);
        if (end == std::string::npos) end = spec.size();
        const std::string t = spec.substr(start, end - start);
        start = end + 1;
        if (t.empty()) continue;
        const size_t eq = t.find('=');
        if (eq != std::string::npos) {
            const std::string k = t.substr(0, eq);
            const int v = atoi(t.c_str() + eq + 1);
            if (k == "lx") s.lx = (int16_t)v;
            else if (k == "ly") s.ly = (int16_t)v;
            else if (k == "rx") s.rx = (int16_t)v;
            else if (k == "ry") s.ry = (int16_t)v;
            else if (k == "lt") s.leftTrigger = (uint8_t)v;
            else if (k == "rt") s.rightTrigger = (uint8_t)v;
            else return false;
            continue;
        }
        bool found = false;
        for (auto& b : kButtons)
            if (t == b.name) { s.buttons |= b.mask; found = true; }
        if (!found) return false;
    }
    return true;
}

ULONG KindOf(VInputClient& vi, ULONG id)
{
    std::vector<MSVI_DEVICE_INFO> devices;
    if (vi.List(devices))
        for (auto& d : devices)
            if (d.Id == id) return d.Kind;
    return 0;
}

int PadDemo(VInputClient& vi, ULONG id, ULONG kind)
{
    printf("Circling both sticks for 3 s, then pressing A, B, X, Y...\n");
    for (int i = 0; i <= 180; ++i) {
        PadState s;
        const double a = i * 3.14159265 * 2 / 60;
        s.lx = (int16_t)(std::cos(a) * 30000);
        s.ly = (int16_t)(std::sin(a) * 30000);
        s.rx = (int16_t)(-std::cos(a) * 30000);
        s.ry = (int16_t)(std::sin(a) * 30000);
        s.leftTrigger = (uint8_t)(i * 255 / 180);
        if (!vi.PadReport(id, kind, s)) { printf("%s\n", vi.LastError().c_str()); return 1; }
        Sleep(16);
    }
    for (uint16_t b : { (uint16_t)PadState::A, (uint16_t)PadState::B, (uint16_t)PadState::X, (uint16_t)PadState::Y }) {
        PadState s;
        s.buttons = b;
        vi.PadReport(id, kind, s);
        Sleep(300);
        vi.PadReport(id, kind, PadState{});
        Sleep(200);
    }
    MSVI_OUTPUT_OUT out{};
    if (vi.PadOutput(id, out))
        printf("Windows sent it %lu output report(s), %lu feature get(s), %lu feature set(s).\n", out.Writes, out.FeatureGets, out.FeatureSets);
    return 0;
}

// ------------------------------------------------------------------ probe
// Prints what the two APIs see, from this process's session. Both are loaded at
// run time: XInput 1.4 and GameInput.dll may be missing (older Windows).
struct XInputGamepadRaw { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; };
struct XInputStateRaw { DWORD packet; XInputGamepadRaw pad; };

void CALLBACK CollectDevice(GameInputCallbackToken, void* ctx, IGameInputDevice* d, uint64_t, GameInputDeviceStatus now, GameInputDeviceStatus)
{
    if (now & GameInputDeviceConnected) {
        d->AddRef();
        static_cast<std::vector<IGameInputDevice*>*>(ctx)->push_back(d);
    }
}

// Raw input from game controllers (usage page 1, game pad / joystick), as games that read raw
// input get it: reports per device since the last tick. A message-only window with
// RIDEV_INPUTSINK, so it counts whatever window has the focus.
std::map<std::string, int> g_rawReports;
int g_rawMessages = 0;

LRESULT CALLBACK RawWndProc(HWND h, UINT msg, WPARAM w, LPARAM l)
{
    if (msg == WM_INPUT) {
        ++g_rawMessages;
        RAWINPUTHEADER head{};
        UINT size = sizeof(head);
        if (GetRawInputData((HRAWINPUT)l, RID_HEADER, &head, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 && head.dwType == RIM_TYPEHID) {
            wchar_t name[256] = {};
            UINT n = 255;
            GetRawInputDeviceInfoW(head.hDevice, RIDI_DEVICENAME, name, &n);
            std::string key;
            for (const wchar_t* c = name; *c && key.size() < 40; ++c) key.push_back(*c < 128 ? (char)*c : '?');
            ++g_rawReports[key];
        }
    }
    return DefWindowProcW(h, msg, w, l);
}

int Probe(int seconds, bool useGameInput)
{
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    printf("Session %lu. XInput (users 0-3) and GameInput pads/controllers, every 0.5 s for %d s:\n", session, seconds);
    using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XInputStateRaw*);
    HMODULE xi = LoadLibraryW(L"xinput1_4.dll");
    auto getState = xi ? (XInputGetStateFn)GetProcAddress(xi, "XInputGetState") : nullptr;
    if (!getState) printf("  XInput 1.4 not available\n");

    using GameInputCreateFn = HRESULT(WINAPI*)(IGameInput**);
    HMODULE gi = LoadLibraryW(L"GameInput.dll");
    auto create = gi ? (GameInputCreateFn)GetProcAddress(gi, "GameInputCreate") : nullptr;
    IGameInput* input = nullptr;
    // GameInput registers raw input for controllers in this process too (one window per usage),
    // so "probe <s> raw" leaves it out to watch raw input alone.
    const HRESULT hr = !useGameInput ? S_FALSE : create ? create(&input) : E_NOINTERFACE;
    if (FAILED(hr)) printf("  GameInput not available (0x%08lX)\n", (unsigned long)hr);

    WNDCLASSW wc{};
    wc.lpfnWndProc = RawWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MultiseatPadProbe";
    RegisterClassW(&wc);
    HWND rawWnd = CreateWindowW(wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    const RAWINPUTDEVICE rid[2] = { { 0x01, 0x05, RIDEV_INPUTSINK, rawWnd }, { 0x01, 0x04, RIDEV_INPUTSINK, rawWnd } };
    if (!rawWnd || !RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE))) printf("  raw input not available (%lu)\n", GetLastError());

    for (int tick = 0; tick < seconds * 2; ++tick) {
        std::string line;
        char buf[256];
        for (DWORD u = 0; getState && u < 4; ++u) {
            XInputStateRaw st{};
            if (getState(u, &st) == ERROR_SUCCESS) {
                snprintf(buf, sizeof(buf), "  XInput %lu: buttons %04X lt %3u rt %3u L %6d,%6d R %6d,%6d\n", u, st.pad.buttons, st.pad.lt,
                         st.pad.rt, st.pad.lx, st.pad.ly, st.pad.rx, st.pad.ry);
                line += buf;
            }
        }
        if (input) {
            std::vector<IGameInputDevice*> devices;
            GameInputCallbackToken token{};
            if (SUCCEEDED(input->RegisterDeviceCallback(nullptr, GameInputKindController | GameInputKindGamepad, GameInputDeviceConnected,
                                                        GameInputBlockingEnumeration, &devices, CollectDevice, &token)))
                input->UnregisterCallback(token, 1000000);
            for (IGameInputDevice* d : devices) {
                const GameInputDeviceInfo* info = d->GetDeviceInfo();
                IGameInputReading* reading = nullptr;
                GameInputGamepadState g{};
                bool gamepad = false;
                if (SUCCEEDED(input->GetCurrentReading(GameInputKindGamepad, d, &reading)) && reading) {
                    gamepad = reading->GetGamepadState(&g);
                    reading->Release();
                }
                if (gamepad)
                    snprintf(buf, sizeof(buf), "  GameInput %04X:%04X gamepad: buttons %05X lt %.2f rt %.2f L %+.2f,%+.2f R %+.2f,%+.2f\n",
                             info->vendorId, info->productId, (unsigned)g.buttons, g.leftTrigger, g.rightTrigger, g.leftThumbstickX,
                             g.leftThumbstickY, g.rightThumbstickX, g.rightThumbstickY);
                else {
                    // Not mapped to a gamepad: show the raw controller reading (buttons pressed, first axes).
                    std::string raw;
                    if (SUCCEEDED(input->GetCurrentReading(GameInputKindController, d, &reading)) && reading) {
                        bool pressed[64] = {};
                        float axes[16] = {};
                        const uint32_t nb = reading->GetControllerButtonState(64, pressed);
                        const uint32_t na = reading->GetControllerAxisState(16, axes);
                        char r[128];
                        snprintf(r, sizeof(r), " buttons");
                        raw += r;
                        for (uint32_t i = 0; i < nb; ++i)
                            if (pressed[i]) { snprintf(r, sizeof(r), " %u", i + 1); raw += r; }
                        raw += " axes";
                        for (uint32_t i = 0; i < na && i < 6; ++i) { snprintf(r, sizeof(r), " %.2f", axes[i]); raw += r; }
                        reading->Release();
                    }
                    snprintf(buf, sizeof(buf), "  GameInput %04X:%04X controller (input kinds %X):%s\n", info->vendorId, info->productId,
                             (unsigned)info->supportedInput, raw.empty() ? " no reading" : raw.c_str());
                }
                line += buf;
                d->Release();
            }
        }
        for (auto& [dev, n] : g_rawReports) {
            snprintf(buf, sizeof(buf), "  Raw input %s...: %d report(s)\n", dev.c_str(), n);
            line += buf;
        }
        g_rawReports.clear();
        printf("[%4.1f s]%s\n%s", tick * 0.5, line.empty() ? " nothing" : "", line.c_str());
        fflush(stdout);
        // Wait half a second, handing raw input to the window meanwhile.
        const ULONGLONG until = GetTickCount64() + 500;
        for (ULONGLONG now = GetTickCount64(); now < until; now = GetTickCount64()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, (DWORD)(until - now), QS_ALLINPUT);
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        }
    }
    if (input) input->Release();
    printf("Raw input messages: %d\n", g_rawMessages);
    return 0;
}

std::string Narrow(const wchar_t* w)
{
    std::string s;
    for (; *w; ++w) s.push_back(*w < 128 ? (char)*w : '?');
    return s;
}

int Demo(VInputClient& vi)
{
    // Index 99 so the demo never collides with devices a test already created.
    const ULONG kbd = vi.Create(MSVI_KIND_KEYBOARD, 99);
    const ULONG mou = kbd ? vi.Create(MSVI_KIND_MOUSE, 99) : 0;
    if (!kbd || !mou) {
        printf("%s\n", vi.LastError().c_str());
        if (kbd) vi.Destroy(kbd);
        return 1;
    }
    printf("Created virtual keyboard %lu and mouse %lu. Focus a text box (Notepad) within 5 seconds...\n", kbd, mou);
    Sleep(5000); // also gives PnP time to start the new HID devices
    vi.TypeText(kbd, "Hello from the Multiseat virtual keyboard!"); // no Enter: harmless if a terminal has focus
    printf("Drawing a square with the virtual mouse...\n");
    for (int side = 0; side < 4; ++side) {
        const int dx = side == 0 ? 10 : side == 2 ? -10 : 0;
        const int dy = side == 1 ? 10 : side == 3 ? -10 : 0;
        for (int i = 0; i < 30; ++i) { vi.Move(mou, dx, dy); Sleep(10); }
    }
    vi.Destroy(kbd);
    vi.Destroy(mou);
    printf("Done; demo devices removed.\n");
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { Usage(); return 1; }
    const std::wstring cmd = argv[1];
    std::string err;
    if (cmd == L"install") {
        if (argc < 3) { Usage(); return 1; }
        bool reboot = false;
        if (!VInputClient::InstallDriver(argv[2], reboot, err)) { printf("%s\n", err.c_str()); return 1; }
        printf("Installed.%s\n", reboot ? " A reboot is required." : "");
        return 0;
    }
    if (cmd == L"uninstall") {
        const int n = VInputClient::UninstallDriver(err);
        if (n < 0) { printf("%s\n", err.c_str()); return 1; }
        printf("Removed %d device(s). The driver package stays in the store (pnputil /delete-driver to remove).\n", n);
        return 0;
    }
    if (cmd == L"help" || cmd == L"--help") { Usage(); return 0; }
    if (cmd == L"xusbdump") {
        // Raw XUSB GET_STATE replies of every XInput device (to learn the reply layout).
        static const GUID kXusb = { 0xec87f1e3, 0xc13b, 0x4100, { 0xb5, 0xf7, 0x8b, 0x84, 0xd5, 0x42, 0x60, 0xcb } };
        HDEVINFO set = SetupDiGetClassDevsW(&kXusb, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        SP_DEVICE_INTERFACE_DATA iface{ sizeof(iface) };
        for (DWORD i = 0; set != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &kXusb, i, &iface); ++i) {
            DWORD need = 0;
            SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
            std::vector<BYTE> buf(need);
            auto* d = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
            d->cbSize = sizeof(*d);
            if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, d, need, nullptr, nullptr)) continue;
            printf("%s\n", Narrow(d->DevicePath).c_str());
            HANDLE h = CreateFileW(d->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) { printf("  open failed %lu\n", GetLastError()); continue; }
            for (BYTE ver : { (BYTE)0x00, (BYTE)0x01, (BYTE)0x02 }) {
                BYTE in[3] = { ver, 0x01, 0 }, out[64] = {};
                DWORD got = 0;
                const BOOL ok = DeviceIoControl(h, 0x8000E00C, in, sizeof(in), out, sizeof(out), &got, nullptr);
                printf("  version 01%02X: %s %lu bytes:", ver, ok ? "ok" : "failed", ok ? got : GetLastError());
                for (DWORD k = 0; ok && k < got; ++k) printf(" %02X", out[k]);
                printf("\n");
            }
            CloseHandle(h);
        }
        if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set);
        return 0;
    }
    if (cmd == L"probe") return Probe(argc > 2 ? _wtoi(argv[2]) : 10, !(argc > 3 && std::wstring(argv[3]) == L"raw"));

    VInputClient vi;
    if (vi.Open() != VInputState::Ready) {
        printf("%s%s\n", vi.LastError().c_str(), vi.LastError().find("Administrators") != std::string::npos ? " Run elevated." : "");
        return 1;
    }
    const ULONG id = argc > 2 ? (ULONG)_wtoi(argv[2]) : 0;
    bool ok = true;

    if (cmd == L"create" && argc > 2) {
        const std::wstring kind = argv[2];
        const ULONG k = kind == L"keyboard" ? MSVI_KIND_KEYBOARD : kind == L"mouse" ? MSVI_KIND_MOUSE
                      : kind == L"xpad" ? MSVI_KIND_XINPUT_PAD : kind == L"gpad" ? MSVI_KIND_GAMEINPUT_PAD : 0;
        if (!k) { Usage(); return 1; }
        const ULONG index = argc > 3 ? (ULONG)_wtoi(argv[3]) : 1;
        const ULONG newId = multiseat::IsPadKind(k) ? vi.CreatePad(k, index) : vi.Create(k, index);
        if (newId) printf("%lu\n", newId);
        ok = newId != 0;
    } else if (cmd == L"list") {
        std::vector<MSVI_DEVICE_INFO> devices;
        ok = vi.List(devices);
        if (ok && devices.empty()) printf("No virtual devices.\n");
        for (auto& d : devices)
            printf("id %lu  %s  index %lu\n", d.Id, multiseat::PadKindName(d.Kind), d.Index);
    } else if (cmd == L"destroy" && argc > 2) {
        ok = vi.Destroy(std::wstring(argv[2]) == L"all" ? 0 : id);
    } else if (cmd == L"type" && argc > 3) {
        ok = vi.TypeText(id, Narrow(argv[3]));
    } else if (cmd == L"key" && argc > 3) {
        ok = vi.PressCombo(id, Narrow(argv[3]));
    } else if (cmd == L"move" && argc > 4) {
        ok = vi.Move(id, _wtoi(argv[3]), _wtoi(argv[4]));
    } else if (cmd == L"click" && argc > 2) {
        const std::wstring b = argc > 3 ? argv[3] : L"left";
        ok = vi.Click(id, b == L"right" ? 0x02 : b == L"middle" ? 0x04 : 0x01);
    } else if (cmd == L"scroll" && argc > 3) {
        ok = vi.Scroll(id, _wtoi(argv[3]));
    } else if ((cmd == L"pad" || cmd == L"paddemo") && argc > 2) {
        const ULONG kind = KindOf(vi, id);
        if (!multiseat::IsPadKind(kind)) { printf("No virtual pad with id %lu.\n", id); return 1; }
        if (cmd == L"paddemo") return PadDemo(vi, id, kind);
        PadState s;
        std::string spec;
        DWORD hold = 500; // hold=<ms> holds it longer
        for (int i = 3; i < argc; ++i) {
            const std::string t = Narrow(argv[i]);
            if (t.rfind("hold=", 0) == 0) hold = (DWORD)atoi(t.c_str() + 5);
            else spec += t + " ";
        }
        if (!ParsePad(spec, s)) { Usage(); return 1; }
        ok = vi.PadReport(id, kind, s);
        Sleep(hold);
        ok = vi.PadReport(id, kind, PadState{}) && ok;
    } else if (cmd == L"demo") {
        return Demo(vi);
    } else {
        Usage();
        return 1;
    }
    if (!ok) printf("%s\n", vi.LastError().c_str());
    return ok ? 0 : 1;
}
