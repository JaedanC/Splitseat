// MultiseatAgent: runs inside one seat's session and reports what that seat
// can actually see to the service, which relays it to the frontend.
//
//   MultiseatAgent.exe          connect to the service and report on change (every 2 s check, 15 s heartbeat)
//   MultiseatAgent.exe --once   print one measurement and exit (debugging)
//   MultiseatAgent.exe --listen [seconds]   count Raw Input events per source device in this session
#include "ground_truth.h"

#include <probes.h>

#include <multiseat/config.h>
#include <multiseat/log.h>
#include <multiseat/pipe.h>
#include <multiseat/wire.h>

#include <objbase.h>
#include <cstdio>
#include <map>
#include <string>

using namespace multiseat;

namespace {

constexpr DWORD kCheckMs = 2000;
constexpr ULONGLONG kHeartbeatMs = 15000;

void PrintSnapshot(const Snapshot& s)
{
    printf("Session %u, user %s, agent %s\n", s.sessionId, s.user.c_str(), s.agentBuild.c_str());
    for (auto& d : s.devices) {
        printf("  %-12s %s%s%s", SeenKindName(d.kind), d.instanceId.c_str(), d.name.empty() ? "" : "  ", d.name.c_str());
        if (d.kind == SeenKind::HidInterface) printf(d.openable ? "  [openable]" : "  [DENIED, error %u]", d.openError);
        printf("\n");
    }
    printf("  XInput slots: ");
    for (int i = 0; i < 4; ++i) printf("%c", (s.xinputMask >> i) & 1 ? '0' + i : '-');
    printf("\n");
    for (auto& d : s.displays) printf("  Display      %s\n", d.c_str());
    for (auto& k : s.sockets) printf("  Listening    %s %s:%u  %s\n", k.tcp ? "TCP" : "UDP", k.localIp.c_str(), k.port, k.process.c_str());
}

// --listen: which devices actually deliver input to this session. Registers for
// Raw Input (keyboard, mouse) with a hidden window, receives it even without
// focus, and counts events per source device for 'seconds'.
std::map<std::string, std::pair<std::string, unsigned>> g_listenCounts; // instance -> (kind, events)

LRESULT CALLBACK ListenWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_INPUT) {
        RAWINPUTHEADER header{};
        UINT size = sizeof(header);
        if (GetRawInputData((HRAWINPUT)lp, RID_HEADER, &header, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1) {
            std::string id = "(no device: injected input)";
            if (header.hDevice) {
                UINT len = 0;
                GetRawInputDeviceInfoW(header.hDevice, RIDI_DEVICENAME, nullptr, &len);
                std::wstring name(len, L'\0');
                if (len && GetRawInputDeviceInfoW(header.hDevice, RIDI_DEVICENAME, name.data(), &len) != (UINT)-1) {
                    name.resize(wcslen(name.c_str()));
                    id = InterfacePathToInstanceId(name);
                }
            }
            auto& entry = g_listenCounts[id];
            entry.first = header.dwType == RIM_TYPEKEYBOARD ? "keyboard" : header.dwType == RIM_TYPEMOUSE ? "mouse" : "hid";
            ++entry.second;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int Listen(int seconds)
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = ListenWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"MultiseatAgentListen";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr); // never shown
    RAWINPUTDEVICE rid[2] = { { 0x01, 0x06, RIDEV_INPUTSINK, hwnd }, { 0x01, 0x02, RIDEV_INPUTSINK, hwnd } };
    if (!hwnd || !RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE))) {
        printf("Raw Input registration failed (%lu); is this a desktop session?\n", GetLastError());
        return 1;
    }
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const ULONGLONG end = GetTickCount64() + (ULONGLONG)seconds * 1000;
    MSG msg;
    while (GetTickCount64() < end) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
    }
    printf("Raw Input received in session %lu over %d s:\n", session, seconds);
    if (g_listenCounts.empty()) printf("  (none)\n");
    for (auto& [id, kc] : g_listenCounts) printf("  %-8s %5u  %s\n", kc.first.c_str(), kc.second, id.c_str());
    return 0;
}

// One connection's lifetime: hello, then report until a write fails.
void RunConnection(PipeChannel& ch)
{
    Writer hello(MsgType::Hello);
    hello.u32(kProtocolVersion);
    hello.u8((uint8_t)ClientRole::Agent);
    hello.str("agent");
    std::string msg;
    if (!ch.Write(hello.data()) || !ch.Read(msg, nullptr, 3000)) return;
    Reader welcome(msg);
    if (welcome.type() == MsgType::Error) {
        Log("Service refused the agent: %s", welcome.str().c_str());
        Sleep(10000);
        return;
    }
    welcome.u32(); // protocol version (already checked by the service)
    const std::string build = welcome.str();
    Log("Connected to the service (build %s)", build.c_str());

    std::string lastFingerprint;
    ULONGLONG lastSent = 0;
    for (;;) {
        const Snapshot s = MeasureGroundTruth();
        const std::string fp = s.Fingerprint();
        const ULONGLONG now = GetTickCount64();
        if (fp != lastFingerprint || now - lastSent >= kHeartbeatMs) {
            Writer w(MsgType::AgentReport);
            s.Write(w);
            if (!ch.Write(w.data())) return;
            if (fp != lastFingerprint)
                Log("Reported %zu devices, %zu displays, %zu sockets", s.devices.size(), s.displays.size(), s.sockets.size());
            lastFingerprint = fp;
            lastSent = now;
        }
        Sleep(kCheckMs);
    }
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const std::wstring arg = argc > 1 ? argv[1] : L"";
    if (arg == L"--once") {
        PrintSnapshot(MeasureGroundTruth());
        return 0;
    }
    if (arg == L"--listen") return Listen(argc > 2 ? _wtoi(argv[2]) : 10);

    // One agent per session: Local\ names are private to each session, so
    // every seat gets its own agent.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\MultiseatAgent");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        printf("An agent is already running in this session.\n");
        return 0;
    }
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    LogOpen(ProgramDataDir() + R"(\logs\agent-session)" + std::to_string(session) + ".log", true);
    Log("MultiseatAgent %s in session %lu", kBuildVersion, session);

    bool reportedWaiting = false;
    for (;;) {
        DWORD e = 0;
        auto ch = PipeChannel::Connect(kServicePipeName, &e);
        if (!ch) {
            if (!reportedWaiting) Log("Waiting for the service (error %lu)...", e);
            reportedWaiting = true;
            Sleep(2000);
            continue;
        }
        reportedWaiting = false;
        RunConnection(*ch);
        Log("Disconnected from the service");
        Sleep(1000);
    }
    (void)single; // not reached: the agent runs until its session ends; the mutex is released at exit
}
