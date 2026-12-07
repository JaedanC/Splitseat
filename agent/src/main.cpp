// MultiseatAgent: runs inside one seat's session and reports what that seat
// can actually see to the service, which relays it to the frontend.
//
//   MultiseatAgent.exe          connect to the service and report on change (every 2 s check, 15 s heartbeat)
//   MultiseatAgent.exe --once   print one measurement and exit (debugging)
#include "ground_truth.h"

#include <multiseat/config.h>
#include <multiseat/log.h>
#include <multiseat/pipe.h>
#include <multiseat/wire.h>

#include <objbase.h>
#include <cstdio>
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
