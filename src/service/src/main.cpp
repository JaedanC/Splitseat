// MultiseatService: the session-0 service that owns routing policy.
//
//   MultiseatService.exe --console    run in this console (development; no install needed)
//   MultiseatService.exe --status     ask a running service/console instance for its status
//   MultiseatService.exe --get        print the active config
//   MultiseatService.exe --drivers    driver state pushed by the policy engine (routes, policies, counters)
//   MultiseatService.exe --apply F    make config file F the active config
//   MultiseatService.exe --install    register + start as a Windows service (admin)
//   MultiseatService.exe --uninstall  stop + remove the Windows service (admin)
//   (no arguments)                    entry point used by the Service Control Manager
#include "server.h"
#include "seat_credentials.h"

#include <multiseat/config.h>
#include <multiseat/driver_report.h>
#include <multiseat/input_ioctl.h>
#include <multiseat/log.h>
#include <multiseat/strings.h>
#include <multiseat/wire.h>

#include <cstdio>
#include <string>

using namespace multiseat;

namespace {

HANDLE g_stopEvent = nullptr;
SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};

std::string LogPath(const char* file) { return ProgramDataDir() + R"(\logs\)" + file; }

void ReportStatus(DWORD state, DWORD exitCode = NO_ERROR)
{
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exitCode;
    g_status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    g_status.dwWaitHint = state == SERVICE_RUNNING || state == SERVICE_STOPPED ? 0 : 5000;
    SetServiceStatus(g_statusHandle, &g_status);
}

DWORD WINAPI ServiceCtrl(DWORD control, DWORD, LPVOID, LPVOID)
{
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        ReportStatus(SERVICE_STOP_PENDING);
        SetEvent(g_stopEvent);
        return NO_ERROR;
    }
    return control == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

void WINAPI ServiceMain(DWORD, LPWSTR*)
{
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrl, nullptr);
    if (!g_statusHandle) return;
    ReportStatus(SERVICE_START_PENDING);
    LogOpen(LogPath("service.log"), false);
    Log("MultiseatService %s starting", kBuildVersion);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    Server server(false);
    std::string err;
    if (!server.Start(err)) {
        Log("Start failed: %s", err.c_str());
        ReportStatus(SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR);
        return;
    }
    ReportStatus(SERVICE_RUNNING);
    WaitForSingleObject(g_stopEvent, INFINITE);
    server.Stop();
    Log("MultiseatService stopped");
    ReportStatus(SERVICE_STOPPED);
}

BOOL WINAPI ConsoleCtrl(DWORD)
{
    SetEvent(g_stopEvent);
    return TRUE;
}

int RunConsole()
{
    LogOpen(LogPath("service-console.log"), true);
    Log("MultiseatService %s in console mode (Ctrl+C to stop)", kBuildVersion);
    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(ConsoleCtrl, TRUE);
    Server server(true);
    std::string err;
    if (!server.Start(err)) {
        Log("Start failed: %s", err.c_str());
        return 1;
    }
    WaitForSingleObject(g_stopEvent, INFINITE);
    Log("Stopping...");
    server.Stop();
    return 0;
}

// Command-line client: connect as a Tool and read the Welcome.
struct ToolConnection {
    std::unique_ptr<PipeChannel> ch;
    uint32_t version = 0, session = 0;
    std::string build, cfgPath;
    bool console = false;
};

bool ConnectTool(ToolConnection& t, const char* name)
{
    DWORD e = 0;
    t.ch = PipeChannel::Connect(kServicePipeName, &e);
    if (!t.ch) {
        printf(e == ERROR_FILE_NOT_FOUND ? "Splitseat service is not running.\n" : "Could not connect (error %lu).\n", e);
        return false;
    }
    Writer hello(MsgType::Hello);
    hello.u32(kProtocolVersion);
    hello.u8((uint8_t)ClientRole::Tool);
    hello.str(name);
    std::string msg;
    if (!t.ch->Write(hello.data()) || !t.ch->Read(msg, nullptr, 3000)) { printf("No reply from the service.\n"); return false; }
    Reader welcome(msg);
    if (welcome.type() == MsgType::Error) { printf("Service error: %s\n", welcome.str().c_str()); return false; }
    t.version = welcome.u32();
    t.build = welcome.str();
    t.console = welcome.u8() != 0;
    t.session = welcome.u32();
    t.cfgPath = welcome.str();
    return welcome.good();
}

// Sends a request and waits for a reply of the expected type (Error replies are printed).
bool Request(ToolConnection& t, const std::string& request, MsgType expect, std::string& reply)
{
    if (!t.ch->Write(request)) { printf("Write failed.\n"); return false; }
    for (;;) {
        if (!t.ch->Read(reply, nullptr, 5000)) { printf("No reply from the service.\n"); return false; }
        Reader r(reply);
        if (r.type() == expect) return true;
        if (r.type() == MsgType::Error) { printf("Service error: %s\n", r.str().c_str()); return false; }
    }
}

// Reads a line from the console without echo.
std::wstring ReadSecret(const wchar_t* prompt)
{
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    const bool console = GetConsoleMode(in, &mode) != 0;
    if (!console) { // piped: one UTF-8 line from stdin
        std::string line;
        char ch;
        DWORD n = 0;
        while (ReadFile(in, &ch, 1, &n, nullptr) && n == 1 && ch != '\n') line += ch;
        while (!line.empty() && line.back() == '\r') line.pop_back();
        std::wstring s = Wide(line);
        SecureZeroMemory(line.data(), line.size());
        return s;
    }
    wprintf(L"%s", prompt);
    fflush(stdout);
    if (console) SetConsoleMode(in, (mode & ~ENABLE_ECHO_INPUT) | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT);
    wchar_t buf[512] = {};
    DWORD got = 0;
    ReadConsoleW(in, buf, 511, &got, nullptr);
    if (console) SetConsoleMode(in, mode);
    wprintf(L"\n");
    std::wstring s(buf, got);
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n')) s.pop_back();
    SecureZeroMemory(buf, sizeof(buf));
    return s;
}

// --set-password <seat> and --start-seat <seat> (elevated administrators).
int RunSeatCommand(bool setPassword, const std::wstring& seatArg)
{
    const int seat = _wtoi(seatArg.c_str()); // Seat 1..3 (the Desktop has no account)
    if (seat < 1 || seat >= kMaxSeats) { printf("Seat must be 1..%d (the Desktop needs no account).\n", kMaxSeats - 1); return 1; }
    Writer w(setPassword ? MsgType::SetSeatPassword : MsgType::StartSeat);
    w.u8((uint8_t)seat);
    if (setPassword) {
        w.str(""); // the account in the service's config
        std::wstring pw = ReadSecret(L"Password for the seat's account (empty = forget it): ");
        std::string utf8 = Utf8(pw);
        SecureZeroMemory(pw.data(), pw.size() * sizeof(wchar_t));
        w.str(utf8);
        SecureZeroMemory(utf8.data(), utf8.size());
    }
    ToolConnection t;
    std::string reply;
    if (!ConnectTool(t, setPassword ? "set-password" : "start-seat") || !Request(t, w.data(), MsgType::Ack, reply)) return 1;
    Reader r(reply);
    printf("%s\n", r.str().c_str());
    return 0;
}

// --forget-passwords: delete every stored seat password (LSA secrets; elevated, no service needed).
int ForgetPasswords()
{
    int rc = 0;
    for (int seat = 0; seat < kMaxSeats; ++seat) { // (L$ secrets cannot be read by administrators: just delete)
        std::string err;
        if (!seatcred::Store(seat, L"", L"", &err)) { printf("%s: %s\n", SeatLabel(seat).c_str(), err.c_str()); rc = 1; }
    }
    if (!rc) printf("Seat passwords forgotten.\n");
    return rc;
}

// --activate / --deactivate: Multiseat on or off (administrators or the console user).
int RunSetActive(bool on)
{
    Writer w(MsgType::SetActive);
    w.u8(on ? 1 : 0);
    ToolConnection t;
    std::string reply;
    if (!ConnectTool(t, on ? "activate" : "deactivate") || !Request(t, w.data(), MsgType::Ack, reply)) return 1;
    Reader r(reply);
    printf("%s\n", r.str().c_str());
    return 0;
}

int RunGetConfig()
{
    ToolConnection t;
    std::string reply;
    if (!ConnectTool(t, "get") || !Request(t, Writer(MsgType::GetConfig).data(), MsgType::Config, reply)) return 1;
    Reader r(reply);
    const uint64_t rev = r.u64();
    printf("# active config revision %llu (%s)\n%s", (unsigned long long)rev, t.cfgPath.c_str(), r.str().c_str());
    return 0;
}

int RunApply(const std::wstring& file)
{
    std::string text;
    if (!ReadFileUtf8(Utf8(file), text)) { printf("Cannot read %s\n", Utf8(file).c_str()); return 1; }
    ToolConnection t;
    if (!ConnectTool(t, "apply")) return 1;
    Writer w(MsgType::SetConfig);
    w.str(text);
    if (!t.ch->Write(w.data())) { printf("Write failed.\n"); return 1; }
    // The service answers a Tool with an Error only on rejection; confirm via GetConfig.
    std::string reply;
    if (!Request(t, Writer(MsgType::GetConfig).data(), MsgType::Config, reply)) return 1;
    Reader r(reply);
    printf("Applied. Active config is now revision %llu.\n", (unsigned long long)r.u64());
    return 0;
}

int RunDrivers()
{
    ToolConnection t;
    std::string msg;
    if (!ConnectTool(t, "drivers") || !Request(t, Writer(MsgType::GetDriverStatus).data(), MsgType::DriverStatus, msg)) return 1;
    Reader r(msg);
    DriverReport rep;
    if (!rep.Read(r)) { printf("Malformed driver report.\n"); return 1; }
    auto ok = [](bool b, const std::string& e) { return b ? std::string("ok") : "unavailable: " + e; };
    printf("Config revision %llu\n", (unsigned long long)rep.configRevision);
    printf("  virtual input: %s\n  input filter:  %s\n  access filter: %s\n", ok(rep.vinputOk, rep.vinputError).c_str(),
           ok(rep.inputOk, rep.inputError).c_str(), ok(rep.accessOk, rep.accessError).c_str());
    for (auto& s : rep.seats)
        printf("Seat %u: session %s\n    keyboard %s\n    mouse    %s\n", s.seat + 1, s.session >= 0 ? std::to_string(s.session).c_str() : "(none)",
               s.keyboardInstance.empty() ? "(missing)" : s.keyboardInstance.c_str(), s.mouseInstance.empty() ? "(missing)" : s.mouseInstance.c_str());
    printf("Filtered devices: %zu\n", rep.devices.size());
    for (auto& d : rep.devices) {
        printf("  %s%s\n    %s\n", d.label.c_str(), d.seat >= 0 ? (" [seat " + std::to_string(d.seat + 1) + "]").c_str() : "", d.instanceId.c_str());
        if (d.inputFiltered) {
            const char* mode = d.routeMode == MSIN_MODE_DROP ? "drop" : d.routeMode == MSIN_MODE_REDIRECT ? "redirect" : "pass";
            printf("    route %s%s%s  packets %u (passed %u, dropped %u, redirected %u, failed %u)\n", mode,
                   d.routeMode == MSIN_MODE_REDIRECT ? " -> " : "", d.routeMode == MSIN_MODE_REDIRECT ? d.routeTarget.c_str() : "",
                   d.packets, d.passed, d.dropped, d.redirected, d.redirectFailed);
        }
        if (d.accessFiltered) {
            std::string sessions;
            for (int i = 0; i < 62; ++i)
                if ((d.allowedSessions >> i) & 1) sessions += (sessions.empty() ? "" : ",") + std::to_string(i);
            if ((d.allowedSessions >> 62) & 1) sessions += " (session 0: Splitseat only)";
            printf("    access %s  opens allowed %u, denied %u\n",
                   d.hasPolicy ? ("sessions " + (sessions.empty() ? std::string("none") : sessions)).c_str() : "unrestricted",
                   d.opensAllowed, d.opensDenied);
        }
    }
    for (auto& n : rep.notes) printf("Note: %s\n", n.c_str());
    if (!rep.netError.empty()) printf("Seat network: %s\n", rep.netError.c_str());
    for (auto& n : rep.seatNet) {
        const char* state = n.state == DriverReport::NetActive ? "on" : n.state == DriverReport::NetError ? "error" : "waiting";
        printf("Seat network %s: %s %s%s%s  binds %u, connections %u, errors %u%s%s\n", SeatLabel(n.seat).c_str(), state,
               n.address.empty() ? "-" : n.address.c_str(), n.adapter.empty() ? "" : " on ", n.adapter.c_str(),
               n.binds, n.connects, n.errors, n.detail.empty() ? "" : "  ", n.detail.c_str());
    }
    return 0;
}

int RunStatus()
{
    ToolConnection t;
    std::string msg;
    if (!ConnectTool(t, "status") || !Request(t, Writer(MsgType::GetStatus).data(), MsgType::Status, msg)) return 1;
    const uint32_t version = t.version;
    const std::string& build = t.build;
    const bool console = t.console;
    const uint32_t session = t.session;
    const std::string& cfgPath = t.cfgPath;
    Reader st(msg);
    const uint64_t rev = st.u64();
    const uint32_t frontends = st.u32();
    const uint32_t agents = st.count();
    printf("Splitseat service %s (protocol %u), %s mode, session %u\n", build.c_str(), version, console ? "console" : "service", session);
    printf("Active config: %s (revision %llu)\n", cfgPath.c_str(), (unsigned long long)rev);
    printf("Frontends connected: %u\nAgents connected: %u\n", frontends, agents);
    for (uint32_t i = 0; i < agents; ++i) {
        const uint32_t s = st.u32(), pid = st.u32();
        const std::string user = st.str();
        const uint64_t age = st.u64();
        printf("  session %u  pid %u  %s  (last report %.1fs ago)\n", s, pid, user.empty() ? "(no report yet)" : user.c_str(), age / 1000.0);
    }
    return st.good() ? 0 : 1;
}

std::wstring ExePath()
{
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    return path;
}

int Install()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) { printf("OpenSCManager failed (%lu). Run from an elevated prompt.\n", GetLastError()); return 1; }
    const std::wstring bin = L"\"" + ExePath() + L"\"";
    SC_HANDLE svc = CreateServiceW(scm, kServiceName, L"Splitseat Service", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                                   SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!svc) {
        const DWORD e = GetLastError();
        printf(e == ERROR_SERVICE_EXISTS ? "Already installed.\n" : "CreateService failed (%lu).\n", e);
        CloseServiceHandle(scm);
        return e == ERROR_SERVICE_EXISTS ? 0 : 1;
    }
    SERVICE_DESCRIPTIONW desc{ const_cast<LPWSTR>(L"Routes devices, displays, audio and network to Splitseat seats.") };
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
    const bool started = StartServiceW(svc, 0, nullptr) != FALSE;
    printf("Installed%s.\n", started ? " and started" : " (start failed; see the log)");
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

int Uninstall()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) { printf("OpenSCManager failed (%lu).\n", GetLastError()); return 1; }
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
    if (!svc) { printf("Not installed (or access denied: run elevated).\n"); CloseServiceHandle(scm); return 1; }
    SERVICE_STATUS st{};
    ControlService(svc, SERVICE_CONTROL_STOP, &st);
    const bool ok = DeleteService(svc) != FALSE;
    printf(ok ? "Removed.\n" : "DeleteService failed (%lu).\n", GetLastError());
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok ? 0 : 1;
}

void Usage()
{
    printf("MultiseatService %s\n"
           "  --console    run in this console (development)\n"
           "  --status     show the running service's status\n"
           "  --get        print the active config\n"
           "  --drivers    driver state pushed by the policy engine, with live counters\n"
           "  --set-password N  store Seat N's account password, N = 1..3 (prompted; LSA secret; elevated)\n"
           "  --start-seat N    start Seat N's session now (elevated; normally automatic)\n"
           "  --forget-passwords  delete every stored seat password (elevated)\n"
           "  --activate   turn Splitseat on (routing, seat sessions); it is off after every start\n"
           "  --deactivate turn it off: drivers to pass-through, seat sessions signed out\n"
           "  --apply F    make config file F the active config\n"
           "  --install    install and start as a Windows service (admin)\n"
           "  --uninstall  stop and remove the Windows service (admin)\n", kBuildVersion);
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    const std::wstring arg = argc > 1 ? argv[1] : L"";
    if (arg == L"--console") return RunConsole();
    if (arg == L"--status") return RunStatus();
    if (arg == L"--get") return RunGetConfig();
    if (arg == L"--drivers") return RunDrivers();
    if (arg == L"--set-password" && argc > 2) return RunSeatCommand(true, argv[2]);
    if (arg == L"--start-seat" && argc > 2) return RunSeatCommand(false, argv[2]);
    if (arg == L"--activate") return RunSetActive(true);
    if (arg == L"--deactivate") return RunSetActive(false);
    if (arg == L"--apply" && argc > 2) return RunApply(argv[2]);
    if (arg == L"--forget-passwords") return ForgetPasswords();
    if (arg == L"--install") return Install();
    if (arg == L"--uninstall") return Uninstall();
    if (!arg.empty()) { Usage(); return arg == L"--help" ? 0 : 1; }

    SERVICE_TABLE_ENTRYW table[] = { { const_cast<LPWSTR>(kServiceName), ServiceMain }, { nullptr, nullptr } };
    if (!StartServiceCtrlDispatcherW(table)) {
        if (GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) { Usage(); return 1; } // started from a console
        return 1;
    }
    return 0;
}
