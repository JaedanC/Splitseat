#include "server.h"

#include <multiseat/config.h>
#include <multiseat/log.h>
#include <multiseat/wire.h>

#include "seat_credentials.h"
#include <multiseat/seatdisplay_ioctl.h>
#include "probes.h"

#include <algorithm>
#include <multiseat/driver_report.h>
#include <multiseat/strings.h>
#include <thread>
#include <wtsapi32.h>

using namespace multiseat;

namespace {

const char* RoleName(ClientRole r)
{
    switch (r) {
    case ClientRole::Frontend: return "frontend";
    case ClientRole::Agent:    return "agent";
    case ClientRole::Tool:     return "tool";
    case ClientRole::Provider: return "provider";
    default:                   return "client";
    }
}

// "DOMAIN\user" signed in to a session ("" if none).
std::string SessionUser(DWORD session)
{
    auto query = [&](WTS_INFO_CLASS cls) {
        LPWSTR buf = nullptr;
        DWORD bytes = 0;
        std::string s;
        if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, cls, &buf, &bytes) && buf) s = Utf8(std::wstring(buf));
        if (buf) WTSFreeMemory(buf);
        return s;
    };
    const std::string user = query(WTSUserName);
    return user.empty() ? std::string() : query(WTSDomainName) + "\\" + user;
}

// Process ID of the Remote Desktop Services service (termsrv), 0 if not running.
DWORD TermServicePid()
{
    DWORD pid = 0;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 0;
    if (SC_HANDLE svc = OpenServiceW(scm, L"TermService", SERVICE_QUERY_STATUS)) {
        SERVICE_STATUS_PROCESS st{};
        DWORD needed = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (BYTE*)&st, sizeof(st), &needed)) pid = st.dwProcessId;
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return pid;
}

std::string ErrorMessage(const std::string& text)
{
    Writer w(MsgType::Error);
    w.str(text);
    return w.data();
}

} // namespace

Server::Server(bool consoleMode)
    : consoleMode_(consoleMode), stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
}

Server::~Server()
{
    Stop();
    CloseHandle(stop_);
}

bool Server::Start(std::string& err)
{
    configPath_ = ProgramDataDir() + R"(\service.mscfg)";
    Config cfg;
    std::string text, perr;
    if (ReadFileUtf8(configPath_, text)) {
        if (!ParseConfig(text, cfg, perr)) {
            Log("Active config %s is invalid (%s); starting with defaults", configPath_.c_str(), perr.c_str());
            cfg.Reset();
        } else {
            Log("Loaded active config %s (%zu assigned devices)", configPath_.c_str(), cfg.assigned.size());
        }
    } else {
        Log("No active config at %s yet; starting with defaults", configPath_.c_str());
    }
    configText_ = SerializeConfig(cfg);

    // Multiseat starts off: no physical device stays with the filters from an earlier run.
    PolicyEngine::ReleasePhysicalDevices();

    // The policy engine turns the config into driver state and reports back.
    engine_ = std::make_unique<PolicyEngine>([this](const DriverReport& report) {
        Writer w(MsgType::DriverStatus);
        report.Write(w);
        BroadcastToFrontends(w.data());
    });
    // Seats nobody is signed in to: start their session through the protocol provider.
    engine_->SetSeatStarter([this](int seat) {
        if (!active_ || provider_.expired() || !seatcred::Has(seat)) return;
        ++threads_;
        std::thread([this, seat] {
            std::string e;
            if (!StartSeatSession(seat, e)) Log("Seat %d session not started: %s", seat + 1, e.c_str());
            --threads_;
        }).detach();
    });
    // Off until someone turns Multiseat on (frontend switch, or --activate): nothing the
    // service does survives a restart, so rebooting always gives a normal PC.
    Log("Multiseat is off (turn it on from the frontend, or MultiseatService --activate)");

    DWORD e = 0;
    HANDLE first = PipeChannel::CreateServerInstance(kServicePipeName, true, &e);
    if (first == INVALID_HANDLE_VALUE) {
        err = e == ERROR_ACCESS_DENIED ? "another Multiseat service is already running (the pipe is taken)"
                                       : "CreateNamedPipe failed, error " + std::to_string(e);
        return false;
    }
    ResetEvent(stop_);
    ++threads_;
    std::thread(&Server::AcceptLoop, this, first).detach();
    Log("Listening on \\\\.\\pipe\\multiseat.service (%s mode)", consoleMode_ ? "console" : "service");
    return true;
}

void Server::Stop()
{
    if (engine_) engine_->Stop(); // drivers back to pass-through first
    SetEvent(stop_);
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& c : clients_) CancelIoEx(c->ch->handle(), nullptr);
    }
    // Client and accept threads exit on the stop event; wait for them briefly.
    for (int i = 0; i < 100 && threads_ > 0; ++i) Sleep(20);
}

void Server::AcceptLoop(HANDLE instance)
{
    while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
        if (instance == INVALID_HANDLE_VALUE) {
            DWORD e = 0;
            instance = PipeChannel::CreateServerInstance(kServicePipeName, false, &e);
            if (instance == INVALID_HANDLE_VALUE) {
                Log("CreateNamedPipe failed, error %lu", e);
                if (WaitForSingleObject(stop_, 1000) == WAIT_OBJECT_0) break;
                continue;
            }
        }
        if (!PipeChannel::WaitForClient(instance, stop_)) {
            CloseHandle(instance);
            instance = INVALID_HANDLE_VALUE;
            continue;
        }
        auto c = std::make_shared<Client>();
        c->ch = std::make_unique<PipeChannel>(instance);
        instance = INVALID_HANDLE_VALUE; // the channel owns it now
        ULONG session = 0, pid = 0;
        GetNamedPipeClientSessionId(c->ch->handle(), &session);
        GetNamedPipeClientProcessId(c->ch->handle(), &pid);
        c->session = session;
        c->pid = pid;
        {
            std::lock_guard<std::mutex> lock(mu_);
            clients_.push_back(c);
        }
        ++threads_;
        std::thread(&Server::ClientLoop, this, c).detach();
    }
    if (instance != INVALID_HANDLE_VALUE) CloseHandle(instance);
    --threads_;
}

void Server::ClientLoop(ClientPtr c)
{
    std::string msg;
    while (c->ch->Read(msg, stop_))
        if (!Handle(c, msg)) break;

    const bool wasAgent = c->role == ClientRole::Agent;
    Log("%s pid %lu (session %lu) disconnected", RoleName(c->role), c->pid, c->session);
    c->ch->Close();
    std::string agents;
    bool ownerGone = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        clients_.erase(std::remove(clients_.begin(), clients_.end(), c), clients_.end());
        if (wasAgent) agents = AgentsMessageLocked();
        if (activatedBy_.lock() == c) { activatedBy_.reset(); ownerGone = true; }
    }
    if (wasAgent) BroadcastToFrontends(agents);
    if (ownerGone && active_ && WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
        Log("The frontend that turned Multiseat on is gone (pid %lu); turning it off", c->pid);
        SetActive(false, "its frontend closed");
    }
    --threads_;
}

bool Server::Handle(const ClientPtr& c, const std::string& msg)
{
    Reader r(msg);
    if (!r.good()) return false;

    if (c->role == ClientRole::Unknown && r.type() != MsgType::Hello) {
        SendTo(c, ErrorMessage("send Hello first"));
        return false;
    }

    switch (r.type()) {
    case MsgType::Hello: {
        const uint32_t version = r.u32();
        const auto role = (ClientRole)r.u8();
        const std::string name = r.str();
        if (!r.good() || version != kProtocolVersion) {
            SendTo(c, ErrorMessage("protocol version mismatch: service speaks " + std::to_string(kProtocolVersion)));
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mu_); // broadcasts read role under the lock
            c->role = role;
            c->name = name;
        }
        Log("%s '%s' connected: pid %lu, session %lu", RoleName(role), name.c_str(), c->pid, c->session);
        // The provider's persistent control connection receives StartSeatSession.
        if (role == ClientRole::Provider && name == "termsrv provider control" && c->pid == TermServicePid()) {
            std::lock_guard<std::mutex> lock(mu_);
            provider_ = c;
            Log("Protocol provider control connection registered");
        }
        Writer w(MsgType::Welcome);
        w.u32(kProtocolVersion);
        w.str(kBuildVersion);
        w.u8(consoleMode_ ? 1 : 0);
        DWORD mySession = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &mySession);
        w.u32(mySession);
        w.str(configPath_);
        SendTo(c, w.data());
        if (role == ClientRole::Frontend) {
            std::string cfg, agents;
            {
                std::lock_guard<std::mutex> lock(mu_);
                cfg = ConfigMessageLocked();
                agents = AgentsMessageLocked();
            }
            SendTo(c, cfg);
            SendTo(c, agents);
            SendTo(c, DriverStatusMessage());
            SendTo(c, ActiveMessage());
        }
        return true;
    }
    case MsgType::GetConfig: {
        std::string cfg;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cfg = ConfigMessageLocked();
        }
        SendTo(c, cfg);
        return true;
    }
    case MsgType::SetConfig: {
        const std::string text = r.str();
        if (!r.good()) return false;
        if (c->role != ClientRole::Frontend && c->role != ClientRole::Tool) {
            SendTo(c, ErrorMessage("only the frontend may change the config"));
            return true;
        }
        Config cfg;
        std::string err;
        if (!ParseConfig(text, cfg, err)) {
            SendTo(c, ErrorMessage("config rejected: " + err));
            return true;
        }
        std::string broadcast;
        {
            std::lock_guard<std::mutex> lock(mu_);
            configText_ = SerializeConfig(cfg);
            ++revision_;
            if (!SaveConfigLocked()) Log("WARNING: could not write %s", configPath_.c_str());
            Log("Config revision %llu applied by pid %lu (%zu assigned devices)", (unsigned long long)revision_, c->pid, cfg.assigned.size());
            broadcast = ConfigMessageLocked();
        }
        BroadcastToFrontends(broadcast);
        if (engine_) engine_->SetConfig(cfg, revision_); // routes, access policies, seat virtual devices
        return true;
    }
    case MsgType::AgentReport: {
        Snapshot s;
        if (!s.Read(r)) return false;
        if (c->role != ClientRole::Agent) return true;
        std::string agents;
        {
            std::lock_guard<std::mutex> lock(mu_);
            c->snapshot = std::move(s);
            c->hasSnapshot = true;
            c->lastReport = GetTickCount64();
            agents = AgentsMessageLocked();
        }
        BroadcastToFrontends(agents);
        return true;
    }
    case MsgType::GetDriverStatus:
        SendTo(c, DriverStatusMessage());
        return true;
    case MsgType::SeatInputRequest: {
        const int seat = r.u8();
        const uint32_t session = r.u32();
        Writer w(MsgType::SeatInputReply);
        auto fail = [&](const std::string& why) {
            Log("Seat input request from pid %lu refused: %s", c->pid, why.c_str());
            w.u8(0); w.u64(0); w.u64(0); w.str(why);
            SendTo(c, w.data());
            return true;
        };
        if (!r.good()) return false;
        // Only the provider inside termsrv may ask: the handles go into the requesting process.
        if (c->role != ClientRole::Provider) return fail("only the protocol provider may request seat input");
        if (c->pid != TermServicePid()) return fail("the requesting process is not termsrv");
        if (!engine_ || !active_) return fail("Multiseat is off");
        Log("Seat input request: seat %d, session %lu (termsrv pid %lu)", seat + 1, (unsigned long)session, c->pid);
        const SeatInputResult res = engine_->PrepareSeatInput(seat, session, c->pid);
        if (!res.ok) return fail(res.error);
        w.u8(1); w.u64(res.keyboard); w.u64(res.mouse); w.str("");
        SendTo(c, w.data());
        return true;
    }
    case MsgType::SeatSessionEvent: {
        const int seat = r.u8();
        const uint32_t session = r.u32();
        const auto kind = (SeatSessionEventKind)r.u8();
        if (!r.good() || c->role != ClientRole::Provider || c->pid != TermServicePid()) return false;
        const char* what = kind == SeatSessionEventKind::LoggedOn ? "signed in" : kind == SeatSessionEventKind::Closed ? "closed" : "failed";
        Log("Seat %d session %lu %s", seat + 1, (unsigned long)session, what);
        bool mine;
        {
            std::lock_guard<std::mutex> lock(mu_);
            mine = startingSeat_ == seat;
        }
        if (mine) ReattachConsole(what);
        if (engine_) engine_->Wake(); // re-evaluate now (routes, policies)
        return true;
    }
    case MsgType::SetSeatPassword:
    case MsgType::StartSeat: {
        const int seat = r.u8();
        std::string password = r.type() == MsgType::SetSeatPassword ? r.str() : std::string();
        if (!r.good()) return false;
        std::string error;
        if (!CallerIsAdmin(c)) error = "only an elevated administrator may do this";
        else if (seat < 0 || seat >= kMaxSeats) error = "no such seat";
        else if (r.type() == MsgType::SetSeatPassword) {
            std::wstring copy = Wide(password);
            if (seatcred::Store(seat, copy, &error)) {
                Log("Seat %d password %s by pid %lu", seat + 1, password.empty() ? "removed" : "stored", c->pid);
                Writer w(MsgType::Ack);
                w.str(password.empty() ? "Password removed." : "Password stored.");
                SendTo(c, w.data());
            }
            seatcred::Wipe(copy);
            SecureZeroMemory(password.data(), password.size());
        } else if (StartSeatSession(seat, error)) {
            Writer w(MsgType::Ack);
            w.str("Seat " + std::to_string(seat + 1) + " session starting.");
            SendTo(c, w.data());
        }
        if (!error.empty()) SendTo(c, ErrorMessage(error));
        return true;
    }
    case MsgType::SetSeatMonitors: {
        const int seat = r.u8();
        const int count = r.u8();
        MSSD_SET_MONITORS req = {};
        req.Size = sizeof(req);
        req.Count = (ULONG)std::clamp(count, 0, MSSD_MAX_MONITORS);
        for (int k = 0; k < count; ++k) {
            const uint32_t w = r.u32(), h = r.u32();
            if (k < MSSD_MAX_MONITORS) { req.Monitors[k].Width = w; req.Monitors[k].Height = h; req.Monitors[k].RefreshHz = 60; }
        }
        if (!r.good()) return false;
        std::string error;
        if (!CallerIsAdmin(c) && c->session != WTSGetActiveConsoleSessionId()) error = "only an administrator or the console user may change seat monitors";
        else if (!active_) error = "Multiseat is off";
        else if (seat < 0 || seat >= kMaxSeats || req.Count < 1) error = "bad request";
        else error = SetSeatMonitors(seat, req);
        if (error.empty()) {
            Writer w(MsgType::Ack);
            w.str("ok");
            SendTo(c, w.data());
        } else {
            SendTo(c, ErrorMessage(error));
        }
        return true;
    }
    case MsgType::SetActive: {
        const bool on = r.u8() != 0;
        if (!r.good()) return false;
        // Administrators, or whoever sits at the console (the person the seats belong to).
        if (!CallerIsAdmin(c) && c->session != WTSGetActiveConsoleSessionId()) {
            SendTo(c, ErrorMessage("only an administrator or the console user may turn Multiseat on or off"));
            return true;
        }
        const std::string who = "pid " + std::to_string(c->pid);
        ++threads_;
        // Turned on from a frontend: that frontend owns "on". When it goes away (closed,
        // crashed, killed), Multiseat turns off. From a tool (--activate) it stays on.
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (on) activatedBy_ = c->role == ClientRole::Frontend ? c : ClientPtr();
            else activatedBy_.reset();
        }
        std::thread([this, c, on, who] { // signing seats out can take a while
            SetActive(on, who.c_str());
            Writer w(MsgType::Ack);
            w.str(on ? "Multiseat is on." : "Multiseat is off.");
            SendTo(c, w.data());
            --threads_;
        }).detach();
        return true;
    }
    case MsgType::GetStatus: {
        std::string status;
        {
            std::lock_guard<std::mutex> lock(mu_);
            status = StatusMessageLocked();
        }
        SendTo(c, status);
        return true;
    }
    default:
        SendTo(c, ErrorMessage("unknown message type " + std::to_string((int)r.type())));
        return true;
    }
}

void Server::SendTo(const ClientPtr& c, const std::string& msg)
{
    if (!c->ch->Write(msg)) {
        Log("write to %s pid %lu failed; dropping it", RoleName(c->role), c->pid);
        CancelIoEx(c->ch->handle(), nullptr); // wakes its reader so ClientLoop cleans up
    }
}

void Server::BroadcastToFrontends(const std::string& msg)
{
    std::vector<ClientPtr> targets;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& c : clients_)
            if (c->role == ClientRole::Frontend) targets.push_back(c);
    }
    for (auto& c : targets) SendTo(c, msg); // outside the lock: writes can block
}

std::string Server::ConfigMessageLocked() const
{
    Writer w(MsgType::Config);
    w.u64(revision_);
    w.str(configText_);
    return w.data();
}

std::string Server::AgentsMessageLocked() const
{
    Writer w(MsgType::Agents);
    std::vector<const Client*> agents;
    for (auto& c : clients_)
        if (c->role == ClientRole::Agent) agents.push_back(c.get());
    w.u32((uint32_t)agents.size());
    const ULONGLONG now = GetTickCount64();
    for (const Client* a : agents) {
        w.u32(a->session);
        w.u32(a->pid);
        w.u64(a->hasSnapshot ? now - a->lastReport : 0);
        w.u8(a->hasSnapshot ? 1 : 0);
        if (a->hasSnapshot) a->snapshot.Write(w);
    }
    return w.data();
}

std::string Server::StatusMessageLocked() const
{
    Writer w(MsgType::Status);
    w.u64(revision_);
    uint32_t frontends = 0;
    std::vector<const Client*> agents;
    for (auto& c : clients_) {
        if (c->role == ClientRole::Frontend) ++frontends;
        if (c->role == ClientRole::Agent) agents.push_back(c.get());
    }
    w.u32(frontends);
    w.u32((uint32_t)agents.size());
    const ULONGLONG now = GetTickCount64();
    for (const Client* a : agents) {
        w.u32(a->session);
        w.u32(a->pid);
        w.str(a->hasSnapshot ? a->snapshot.user : std::string());
        w.u64(a->hasSnapshot ? now - a->lastReport : 0);
    }
    return w.data();
}

std::string Server::DriverStatusMessage() const
{
    Writer w(MsgType::DriverStatus);
    (engine_ ? engine_->Report() : DriverReport{}).Write(w);
    return w.data();
}

// Send the seat's monitor list to the seat display of its session (session 0 may open it).
std::string Server::SetSeatMonitors(int seat, const MSSD_SET_MONITORS& req)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> l(mu_);
        std::string err;
        ParseConfig(configText_, cfg, err);
    }
    const std::string& account = cfg.seats[seat].account;
    uint32_t session = 0;
    for (auto& si : EnumerateSessions())
        if (si.id != 0 && !account.empty() && (EqualsI(si.user, account) || EndsWithI(si.user, "\\" + account))) session = si.id;
    if (!session) return "seat " + std::to_string(seat + 1) + " has no session";
    wchar_t path[160];
    swprintf_s(path, L"\\\\?\\SWD#RemoteDisplayEnum#MultiseatSeatDisplay&SessionId_%04lu#%s", (unsigned long)session, MSSD_INTERFACE_GUID_TEXT);
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "cannot open seat " + std::to_string(seat + 1) + "'s display: error " + std::to_string(GetLastError());
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, IOCTL_MSSD_SET_MONITORS, (void*)&req, sizeof(req), nullptr, 0, &got, nullptr);
    const DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);
    std::string desc;
    for (ULONG k = 0; k < req.Count; ++k) desc += (k ? " + " : "") + std::to_string(req.Monitors[k].Width) + "x" + std::to_string(req.Monitors[k].Height);
    Log("Seat %d (session %lu) monitors %s%s", seat + 1, (unsigned long)session, desc.c_str(), ok ? "" : (" failed: error " + std::to_string(err)).c_str());
    return ok ? std::string() : "seat display refused the monitors: error " + std::to_string(err);
}

std::string Server::ActiveMessage() const
{
    Writer w(MsgType::ActiveState);
    w.u8(active_ ? 1 : 0);
    return w.data();
}

void Server::SetActive(bool on, const char* why)
{
    std::lock_guard<std::mutex> lock(activeMu_);
    if (active_ == on) { BroadcastToFrontends(ActiveMessage()); return; }
    if (on) {
        Config cfg;
        uint64_t revision;
        {
            std::lock_guard<std::mutex> l(mu_);
            std::string err;
            ParseConfig(configText_, cfg, err);
            revision = revision_;
        }
        active_ = true;
        engine_->Start(cfg, revision);
        Log("Multiseat turned ON (%s)", why);
    } else {
        active_ = false;
        SignOutSeats();  // first: their sessions release the seat devices
        engine_->Stop(); // then routes and policies cleared, seat virtual devices removed
        Log("Multiseat turned OFF (%s)", why);
    }
    BroadcastToFrontends(ActiveMessage());
}

// Sign out every seat's session (not the console's, even if a seat uses the console account).
void Server::SignOutSeats()
{
    Config cfg;
    {
        std::lock_guard<std::mutex> l(mu_);
        std::string err;
        ParseConfig(configText_, cfg, err);
    }
    const DWORD console = WTSGetActiveConsoleSessionId();
    std::vector<uint32_t> pending;
    for (auto& si : EnumerateSessions()) {
        if (si.id == 0 || si.id == console || si.user.empty()) continue;
        for (int s = 0; s < cfg.seatCount; ++s) {
            const std::string& account = cfg.seats[s].account;
            if (account.empty() || !(EqualsI(si.user, account) || EndsWithI(si.user, "\\" + account))) continue;
            const BOOL ok = WTSLogoffSession(WTS_CURRENT_SERVER_HANDLE, si.id, FALSE);
            Log("Seat %d: signing out session %lu (%s)%s", s + 1, (unsigned long)si.id, si.user.c_str(), ok ? "" : " failed");
            if (ok) pending.push_back(si.id);
            break;
        }
    }
    // Wait for them to end (sign-out is asynchronous), so the drivers can then release
    // everything those sessions held. At most 15 s.
    for (int i = 0; i < 150 && !pending.empty(); ++i) {
        Sleep(100);
        const auto live = EnumerateSessions();
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&](uint32_t id) { return std::none_of(live.begin(), live.end(), [&](const SessionInfo& si) { return si.id == id; }); }),
                      pending.end());
    }
    if (!pending.empty()) Log("%zu seat session(s) still signing out after 15 s", pending.size());
}

bool Server::SaveConfigLocked()
{
    return WriteFileAtomic(configPath_, configText_);
}

// ------------------------------------------------------------------ seat sessions

bool Server::CallerIsAdmin(const ClientPtr& c)
{
    if (!ImpersonateNamedPipeClient(c->ch->handle())) return false;
    BOOL member = FALSE;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID admins = nullptr;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &admins)) {
        if (!CheckTokenMembership(nullptr, admins, &member)) member = FALSE;
        FreeSid(admins);
    }
    RevertToSelf();
    return member != FALSE;
}

bool Server::StartSeatSession(int seat, std::string& error)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::string perr;
        ParseConfig(configText_, cfg, perr);
    }
    if (seat < 0 || seat >= cfg.seatCount || !cfg.seats[seat].enabled) { error = "seat " + std::to_string(seat + 1) + " is not enabled"; return false; }
    const std::string account = cfg.seats[seat].account;
    if (account.empty()) { error = "seat " + std::to_string(seat + 1) + " has no account"; return false; }
    ClientPtr prov = provider_.lock();
    if (!prov) { error = "the Multiseat protocol provider is not connected (is its WinStation installed and termsrv running?)"; return false; }
    std::wstring password;
    if (!seatcred::Load(seat, password)) {
        error = "no password stored for seat " + std::to_string(seat + 1) + " (MultiseatService --set-password " + std::to_string(seat + 1) + ")";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (startingSeat_ >= 0) { seatcred::Wipe(password); error = "another seat is signing in"; return false; }
        startingSeat_ = seat;
    }
    const size_t slash = account.find('\\');
    const std::string domain = slash == std::string::npos ? "." : account.substr(0, slash);
    const std::string user = slash == std::string::npos ? account : account.substr(slash + 1);

    // Another user active on the console would make client Windows ask the seat "sign in anyway?"
    // and the console user to agree. The check is made at sign-in only: disconnect the console
    // session now (it keeps running) and reattach it once the seat has signed in.
    const DWORD console = WTSGetActiveConsoleSessionId();
    const std::string consoleUser = SessionUser(console);
    if (!consoleUser.empty() && !EqualsI(consoleUser, account) && !EndsWithI(consoleUser, "\\" + user)) {
        if (WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, console, TRUE)) {
            std::lock_guard<std::mutex> lock(mu_);
            pendingConsole_ = (int)console;
            Log("Seat %d sign-in: console session %lu (%s) disconnected for it", seat + 1, console, consoleUser.c_str());
        } else {
            Log("Seat %d sign-in: cannot disconnect console session %lu (error %lu)", seat + 1, console, GetLastError());
        }
    }

    Writer w(MsgType::StartSeatSession);
    w.u8((uint8_t)seat);
    w.str(user);
    w.str(domain);
    std::string utf8 = Utf8(password);
    seatcred::Wipe(password);
    w.str(utf8);
    SecureZeroMemory(utf8.data(), utf8.size());
    SendTo(prov, w.data());
    Log("Seat %d sign-in started for %s\\%s", seat + 1, domain.c_str(), user.c_str());

    // If the provider never reports back, give the console back anyway.
    ++threads_;
    std::thread([this, seat] {
        if (WaitForSingleObject(stop_, 90000) == WAIT_TIMEOUT) {
            bool still;
            {
                std::lock_guard<std::mutex> lock(mu_);
                still = startingSeat_ == seat;
            }
            if (still) ReattachConsole("no answer from the provider within 90 s");
        }
        --threads_;
    }).detach();
    return true;
}

void Server::ReattachConsole(const char* why)
{
    int session;
    {
        std::lock_guard<std::mutex> lock(mu_);
        session = pendingConsole_;
        pendingConsole_ = -1;
        startingSeat_ = -1;
    }
    if (session < 0) return;
    // Not on the caller's thread: WTS calls wait for termsrv, which may still be finishing the logon.
    ++threads_;
    std::thread([this, session, why] {
        for (int attempt = 1; attempt <= 10; ++attempt) {
            if (WaitForSingleObject(stop_, 1000) == WAIT_OBJECT_0) break;
            const DWORD console = WTSGetActiveConsoleSessionId();
            if (console == (DWORD)session) break; // already back
            if (WTSConnectSessionW((ULONG)session, console, const_cast<PWSTR>(L""), TRUE)) {
                Log("Console session %d reattached to the console (%s)", session, why);
                break;
            }
            Log("Reattaching console session %d failed (attempt %d, error %lu)", session, attempt, GetLastError());
        }
        --threads_;
    }).detach();
}
