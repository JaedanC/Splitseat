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
#include <multiseat/vinput_client.h>

#include <cstdio>
#include <string>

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
           "  demo                          create, type, draw a square, remove\n");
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

    VInputClient vi;
    if (vi.Open() != VInputState::Ready) {
        printf("%s%s\n", vi.LastError().c_str(), vi.LastError().find("Administrators") != std::string::npos ? " Run elevated." : "");
        return 1;
    }
    const ULONG id = argc > 2 ? (ULONG)_wtoi(argv[2]) : 0;
    bool ok = true;

    if (cmd == L"create" && argc > 2) {
        const std::wstring kind = argv[2];
        const ULONG k = kind == L"keyboard" ? MSVI_KIND_KEYBOARD : kind == L"mouse" ? MSVI_KIND_MOUSE : 0;
        if (!k) { Usage(); return 1; }
        const ULONG newId = vi.Create(k, argc > 3 ? (ULONG)_wtoi(argv[3]) : 1);
        if (newId) printf("%lu\n", newId);
        ok = newId != 0;
    } else if (cmd == L"list") {
        std::vector<MSVI_DEVICE_INFO> devices;
        ok = vi.List(devices);
        if (ok && devices.empty()) printf("No virtual devices.\n");
        for (auto& d : devices)
            printf("id %lu  %s  index %lu\n", d.Id, d.Kind == MSVI_KIND_KEYBOARD ? "keyboard" : "mouse", d.Index);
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
    } else if (cmd == L"demo") {
        return Demo(vi);
    } else {
        Usage();
        return 1;
    }
    if (!ok) printf("%s\n", vi.LastError().c_str());
    return ok ? 0 : 1;
}
