#include "server.h"

#include <multiseat/config.h>
#include <multiseat/log.h>
#include <multiseat/wire.h>

#include "seat_credentials.h"
#include <multiseat/seatdisplay_ioctl.h>
#include "probes.h"

#include <algorithm>
#include <atomic>
#include <lm.h>
#include <sddl.h>
#include <multiseat/driver_report.h>
#include <multiseat/strings.h>
#include <multiseat/xusb.h>

#include <map>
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

// ---- local accounts (seat accounts)

void SplitAccount(const std::string& account, std::wstring& domain, std::wstring& user)
{
    const size_t slash = account.find('\\');
    domain = slash == std::string::npos ? L"." : Wide(account.substr(0, slash));
    user = Wide(slash == std::string::npos ? account : account.substr(slash + 1));
}

// Seat accounts need the installed service (SYSTEM) or at least an elevated one: Windows groups
// and LSA secrets are administrators' business. "" if this process may, otherwise why not.
std::string AccountRightsProblem(bool consoleMode)
{
    bool admin = false;
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof(sid);
    BOOL member = FALSE;
    if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &size) && CheckTokenMembership(nullptr, sid, &member)) admin = member != FALSE;
    if (admin) return {};
    return consoleMode ? "the Splitseat service is running as a development copy in a console window, without administrator rights, "
                         "so it cannot manage seat accounts or store passwords. Install Splitseat (python setup.py install), or start "
                         "the development service from an elevated prompt"
                       : "the Splitseat service has no administrator rights, so it cannot manage seat accounts or store passwords";
}

// "" if Windows accepts this password for the account, otherwise why not (in plain words).
std::string VerifyPassword(const std::string& account, const std::wstring& password)
{
    std::wstring domain, user;
    SplitAccount(account, domain, user);
    HANDLE token = nullptr;
    if (LogonUserW(user.c_str(), domain.c_str(), password.c_str(), LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT, &token)) {
        CloseHandle(token);
        return {};
    }
    switch (const DWORD e = GetLastError()) {
    case ERROR_LOGON_TYPE_NOT_GRANTED: return {}; // the password is right; this logon type is just not allowed
    case ERROR_LOGON_FAILURE: return "Windows did not accept that password for " + account + " (wrong password, or no such account)";
    case ERROR_ACCOUNT_RESTRICTION: return account + " has no password; a seat's account needs one (Windows allows blank passwords only at the PC itself)";
    case ERROR_ACCOUNT_DISABLED: return account + " is disabled";
    case ERROR_ACCOUNT_LOCKED_OUT: return account + " is locked out after too many wrong passwords; try again later";
    case ERROR_PASSWORD_EXPIRED:
    case ERROR_PASSWORD_MUST_CHANGE: return account + "'s password has expired: sign in as it once and change it";
    default: return "Windows did not accept it (error " + std::to_string(e) + ")";
    }
}

std::wstring WellKnownGroupName(WELL_KNOWN_SID_TYPE type)
{
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof(sid);
    if (!CreateWellKnownSid(type, nullptr, sid, &size)) return {};
    wchar_t name[256], domain[256];
    DWORD n = 256, d = 256;
    SID_NAME_USE use;
    return LookupAccountSidW(nullptr, sid, name, &n, domain, &d, &use) ? std::wstring(name) : std::wstring();
}

// Local groups the account is in (directly or through another group), upper-cased.
std::vector<std::wstring> LocalGroupsOf(const std::wstring& user)
{
    std::vector<std::wstring> out;
    LOCALGROUP_USERS_INFO_0* groups = nullptr;
    DWORD read = 0, total = 0;
    if (NetUserGetLocalGroups(nullptr, user.c_str(), 0, LG_INCLUDE_INDIRECT, (LPBYTE*)&groups, MAX_PREFERRED_LENGTH, &read, &total) == NERR_Success) {
        for (DWORD i = 0; i < read; ++i) out.push_back(groups[i].lgrui0_name);
    }
    if (groups) NetApiBufferFree(groups);
    return out;
}

bool InGroup(const std::vector<std::wstring>& groups, WELL_KNOWN_SID_TYPE type)
{
    const std::wstring name = WellKnownGroupName(type);
    for (auto& g : groups)
        if (!name.empty() && _wcsicmp(g.c_str(), name.c_str()) == 0) return true;
    return false;
}

// "" or what went wrong. Already a member is fine.
std::string AddToGroup(WELL_KNOWN_SID_TYPE type, const std::wstring& user)
{
    const std::wstring group = WellKnownGroupName(type);
    if (group.empty()) return "cannot find the group";
    std::wstring member = user;
    if (member.find(L'\\') == std::wstring::npos) {
        wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1];
        DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(pc, &n)) member = std::wstring(pc) + L"\\" + user;
    }
    LOCALGROUP_MEMBERS_INFO_3 m{ const_cast<LPWSTR>(member.c_str()) };
    const NET_API_STATUS st = NetLocalGroupAddMembers(nullptr, group.c_str(), 3, (LPBYTE)&m, 1);
    if (st == NERR_Success || st == ERROR_MEMBER_IN_ALIAS) return {};
    return "adding it to " + Utf8(group) + " failed (error " + std::to_string(st) + ")";
}

bool AccountExists(const std::wstring& user)
{
    USER_INFO_0* info = nullptr;
    const bool ok = NetUserGetInfo(nullptr, user.c_str(), 0, (LPBYTE*)&info) == NERR_Success;
    if (info) NetApiBufferFree(info);
    return ok;
}

// Enabled, normal local accounts.
std::vector<std::string> LocalAccounts()
{
    std::vector<std::string> out;
    DWORD resume = 0;
    NET_API_STATUS st;
    do {
        USER_INFO_1* users = nullptr;
        DWORD read = 0, total = 0;
        st = NetUserEnum(nullptr, 1, FILTER_NORMAL_ACCOUNT, (LPBYTE*)&users, MAX_PREFERRED_LENGTH, &read, &total, &resume);
        if (st == NERR_Success || st == ERROR_MORE_DATA)
            for (DWORD i = 0; i < read; ++i)
                if (!(users[i].usri1_flags & UF_ACCOUNTDISABLE)) out.push_back(Utf8(std::wstring(users[i].usri1_name)));
        if (users) NetApiBufferFree(users);
    } while (st == ERROR_MORE_DATA);
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) < 0; });
    return out;
}

std::string NetError(NET_API_STATUS st)
{
    switch (st) {
    case NERR_UserExists: return "an account with that name already exists";
    case NERR_GroupExists: return "a group with that name already exists";
    case NERR_PasswordTooShort: return "Windows' password rules refused that password (too short, too simple or used before)";
    case NERR_BadUsername:
    case ERROR_INVALID_ACCOUNT_NAME: return "that is not a valid account name";
    case ERROR_ACCESS_DENIED: return "access denied";
    default: return "error " + std::to_string(st);
    }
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
    SeatNetwork::CleanupAfterCrash(); // seat addresses a crashed run added
    SeatCompartment::CleanupAfterCrash(); // Own network compartments and adapters a crashed run left

    // The policy engine turns the config into driver state and reports back.
    engine_ = std::make_unique<PolicyEngine>([this](const DriverReport& report) {
        Writer w(MsgType::DriverStatus);
        report.Write(w);
        BroadcastToFrontends(w.data());
    });
    engine_->SetFocusCallback([this] {
        BroadcastToFrontends(FocusMessage());
        BroadcastToFrontends(DeskMessage());
    });
    engine_->SetHotkeyErrorCallback([this](const std::string& why) { BroadcastToFrontends(ErrorMessage(why)); });
    // Seats nobody is signed in to: start their session through the protocol provider.
    engine_->SetSeatStarter([this](int seat) {
        if (!active_ || provider_.expired() || !seatcred::Has(seat)) return;
        ++threads_;
        std::thread([this, seat] {
            std::string e;
            if (StartSeatSession(seat, e)) {
            } else if (e == kSeatBusy) {
                if (engine_) engine_->RetrySeatSoon(seat); // after the current sign-in, not in a minute
            } else {
                Log("%s session not started: %s", SeatLabel(seat).c_str(), e.c_str());
            }
            --threads_;
        }).detach();
    });
    // Off until someone turns Multiseat on (frontend switch, or --activate): nothing the
    // service does survives a restart, so rebooting always gives a normal PC.
    Log("Splitseat is off (turn it on from the frontend, or MultiseatService --activate)");

    DWORD e = 0;
    HANDLE first = PipeChannel::CreateServerInstance(kServicePipeName, true, &e);
    if (first == INVALID_HANDLE_VALUE) {
        err = e == ERROR_ACCESS_DENIED ? "another Splitseat service is already running (the pipe is taken)"
                                       : "CreateNamedPipe failed, error " + std::to_string(e);
        return false;
    }
    ResetEvent(stop_);
    ++threads_;
    std::thread(&Server::AcceptLoop, this, first).detach();
    ++threads_;
    std::thread(&Server::PadActivityLoop, this).detach();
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

// Every ~100 ms while a frontend is connected: each XInput controller's state (the access filter
// lets the service read every seat's), and the ones in use go to the frontends. A frontend can
// read only its own session's controllers; this lights up the rest. Nothing is kept open, so a
// controller's restart is never held up by it.
void Server::PadActivityLoop()
{
    std::vector<multiseat::xusb::Device> devices;
    std::map<std::wstring, multiseat::xusb::State> last;
    ULONGLONG nextList = 0;
    for (;;) {
        bool frontend = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (auto& c : clients_) frontend |= c->role == ClientRole::Frontend;
        }
        if (WaitForSingleObject(stop_, frontend ? 100 : 1000) == WAIT_OBJECT_0) break;
        if (!frontend) { last.clear(); continue; }
        const ULONGLONG now = GetTickCount64();
        if (now >= nextList) {
            nextList = now + 2000;
            devices = multiseat::xusb::Enumerate();
        }
        std::vector<std::string> active;
        for (const auto& d : devices) {
            multiseat::xusb::State st;
            if (!multiseat::xusb::ReadStateOnce(d.path, st)) { last.erase(d.path); continue; }
            auto it = last.find(d.path);
            if (multiseat::xusb::InUse(st, it != last.end() ? &it->second : nullptr)) active.push_back(d.instanceId);
            last[d.path] = st;
        }
        if (active.empty()) continue;
        Writer w(MsgType::PadActivity);
        w.u32((uint32_t)active.size());
        for (const auto& id : active) w.str(id);
        BroadcastToFrontends(w.data());
    }
    --threads_;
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
        Log("The frontend that turned Splitseat on is gone (pid %lu); turning it off", c->pid);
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
            SendTo(c, FocusMessage());
            SendTo(c, DeskMessage());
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
        if (!engine_ || !active_) return fail("Splitseat is off");
        Log("Seat input request: %s, session %lu (termsrv pid %lu)", SeatLabel(seat).c_str(), (unsigned long)session, c->pid);
        // Own network: the session into the seat's network stack before anyone signs in to it.
        engine_->PrepareSeatNetwork(seat, session);
        const SeatInputResult res = engine_->PrepareSeatInput(seat, session, c->pid);
        if (!res.ok) return fail(res.error);
        w.u8(1); w.u64(res.keyboard); w.u64(res.mouse); w.str("");
        SendTo(c, w.data());
        // A credential-less connection for a seat being put back: this is its new session.
        DWORD from = 0;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (reconnectSeat_ == seat && reconnectFrom_ && session != reconnectFrom_) {
                from = reconnectFrom_;
                reconnectFrom_ = 0;
            }
        }
        if (from) ReconnectSeatTo(seat, from, session);
        return true;
    }
    case MsgType::SeatAudioChannel: {
        const int seat = r.u8();
        const uint32_t session = r.u32();
        const std::string channel = r.str();
        if (!r.good() || c->role != ClientRole::Provider || c->pid != TermServicePid()) {
            Log("Seat audio channel from pid %lu refused", c->pid);
            return false;
        }
        std::string error;
        HANDLE pipe = INVALID_HANDLE_VALUE;
        static std::atomic<unsigned> counter{ 0 };
        const std::string pipeName = std::string(R"(\\.\pipe\multiseat.audio.)") + std::to_string(session) + "." + std::to_string(++counter);
        if (!engine_ || seat < 1 || seat >= kMaxSeats) {
            error = engine_ ? "not a seat" : "Splitseat is off";
        } else {
            // Like Remote Desktop's own channel pipes (TSVCPIPE-*): message mode, 64 KB. SYSTEM,
            // termsrv's account (Network Service) and Local Service: the Windows Audio service
            // (Local Service) gets its own handle to the channel from rdpdr.sys
            // (DrSession::GetSndChannel opens it with OBJ_FORCE_ACCESS_CHECK), so without read/write
            // for it the session's sound never reaches the channel.
            PSECURITY_DESCRIPTOR sd = nullptr;
            ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;NS)(A;;0x12019f;;;LS)", SDDL_REVISION_1, &sd, nullptr);
            SECURITY_ATTRIBUTES sa = { sizeof(sa), sd, FALSE };
            pipe = CreateNamedPipeW(Wide(pipeName).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 64 * 1024, 64 * 1024, 0,
                                    sd ? &sa : nullptr);
            if (sd) LocalFree(sd);
            if (pipe == INVALID_HANDLE_VALUE) error = "cannot create " + pipeName + ": error " + std::to_string(GetLastError());
        }
        if (!error.empty()) {
            Log("Seat audio channel for %s refused: %s", SeatLabel(seat).c_str(), error.c_str());
            SendTo(c, ErrorMessage(error));
            return true;
        }
        engine_->AddAudioChannel(seat, session, channel, pipe); // waits for the provider to connect
        Writer ack(MsgType::Ack);
        ack.str(pipeName);
        SendTo(c, ack.data());
        return true;
    }
    case MsgType::SeatSessionEvent: {
        const int seat = r.u8();
        const uint32_t session = r.u32();
        const auto kind = (SeatSessionEventKind)r.u8();
        if (!r.good() || c->role != ClientRole::Provider || c->pid != TermServicePid()) return false;
        // Closed/Failed: the provider's connection for the seat ended (the session ended, or was
        // disconnected, e.g. for another seat's sign-in); Failed = nobody signed in on that connection.
        const char* what = kind == SeatSessionEventKind::LoggedOn ? "signed in"
                         : kind == SeatSessionEventKind::Closed   ? "connection closed"
                                                                  : "connection closed without a sign-in";
        Log("%s session %lu %s", SeatLabel(seat).c_str(), (unsigned long)session, what);
        bool mine;
        {
            std::lock_guard<std::mutex> lock(mu_);
            mine = startingSeat_ == seat;
        }
        if (mine) ReattachConsole(what, kind == SeatSessionEventKind::LoggedOn);
        if (engine_) engine_->Wake(); // re-evaluate now (routes, policies)
        return true;
    }
    case MsgType::SetSeatPassword:
    case MsgType::CreateSeatAccount: {
        const bool create = r.type() == MsgType::CreateSeatAccount;
        const int seat = r.u8();
        std::string account = r.str();
        std::string password = r.str();
        if (!r.good()) { SecureZeroMemory(password.data(), password.size()); return false; }
        std::wstring pw = Wide(password);
        SecureZeroMemory(password.data(), password.size());
        std::string error, done;
        if (create ? !AdminAtConsoleOrElevated(c) : !ConsoleOrAdmin(c))
            error = create ? "only an administrator can create accounts" : "only an administrator or the person at this PC may set seat passwords";
        else if (seat == 0) error = "the Desktop is this PC's own desktop: it has no account of its own";
        else if (seat < 0 || seat >= kMaxSeats) error = "no such seat";
        else error = AccountRightsProblem(consoleMode_);
        if (error.empty() && account.empty()) {
            std::lock_guard<std::mutex> lock(mu_);
            Config cfg;
            std::string perr;
            ParseConfig(configText_, cfg, perr);
            account = cfg.seats[seat].account;
            if (account.empty()) error = SeatLabel(seat) + " has no account";
        }
        std::wstring domain, user;
        SplitAccount(account, domain, user);
        if (error.empty() && create) {
            if (account.find('\\') != std::string::npos || user.empty() || user.size() > 20 || user.find_first_of(L"\"/[]:|<>+=;,?*@") != std::wstring::npos)
                error = "account names are up to 20 letters or digits, without \\ / [ ] : | < > + = ; , ? * @ or quotes";
            else if (pw.empty()) error = "a seat's account needs a password";
            else if (AccountExists(user)) error = "an account called " + account + " already exists; pick it from the list instead";
            else {
                std::wstring comment = L"Splitseat " + Wide(SeatLabel(seat));
                USER_INFO_1 ui{};
                ui.usri1_name = const_cast<LPWSTR>(user.c_str());
                ui.usri1_password = const_cast<LPWSTR>(pw.c_str());
                ui.usri1_priv = USER_PRIV_USER;
                ui.usri1_comment = const_cast<LPWSTR>(comment.c_str());
                ui.usri1_flags = UF_SCRIPT | UF_NORMAL_ACCOUNT | UF_DONT_EXPIRE_PASSWD;
                DWORD bad = 0;
                const NET_API_STATUS st = NetUserAdd(nullptr, 1, (LPBYTE)&ui, &bad);
                if (st != NERR_Success) error = "creating " + account + " failed: " + NetError(st);
                else {
                    Log("Created local account %s for %s (pid %lu)", account.c_str(), SeatLabel(seat).c_str(), c->pid);
                    const std::string e = AddToGroup(WinBuiltinUsersSid, user);
                    if (!e.empty()) Log("%s: %s", account.c_str(), e.c_str());
                }
            }
        } else if (error.empty() && !pw.empty()) {
            error = VerifyPassword(account, pw);
        }
        // Seat sessions are remote-type sign-ins: the account must be allowed them.
        if (error.empty() && !pw.empty()) {
            const auto groups = LocalGroupsOf(user);
            if (!InGroup(groups, WinBuiltinRemoteDesktopUsersSid) && !InGroup(groups, WinBuiltinAdministratorsSid)) {
                const std::string e = AddToGroup(WinBuiltinRemoteDesktopUsersSid, user);
                if (e.empty()) Log("%s may now sign in to a seat (Remote Desktop Users)", account.c_str());
                else error = account + ": " + e;
            }
        }
        if (error.empty() && seatcred::Store(seat, Wide(account), pw, &error)) {
            Log("%s password for %s %s by pid %lu", SeatLabel(seat).c_str(), account.c_str(), pw.empty() ? "removed" : "stored", c->pid);
            done = create ? "Account " + account + " created for seat " + std::to_string(seat + 1) + "; its password is stored."
                 : pw.empty() ? SeatLabel(seat) + ": password forgotten."
                              : SeatLabel(seat) + ": password for " + account + " stored.";
        }
        seatcred::Wipe(pw);
        if (!error.empty()) SendTo(c, ErrorMessage(error));
        else {
            Writer w(MsgType::Ack);
            w.str(done);
            SendTo(c, w.data());
            BroadcastToFrontends(SeatAccountsMessage());
            if (engine_) engine_->Wake(); // a seat may be able to start now
        }
        return true;
    }
    case MsgType::GetSeatAccounts:
        SendTo(c, SeatAccountsMessage());
        return true;
    case MsgType::SeatUnlock: {
        const uint32_t session = r.u32();
        if (!r.good()) return false;
        SendTo(c, SeatUnlockReply(c, session));
        return true;
    }
    case MsgType::SignOutSeats: {
        if (!CallerIsAdmin(c) && c->session != WTSGetActiveConsoleSessionId()) {
            SendTo(c, ErrorMessage("only an administrator or the console user may sign seats out"));
            return true;
        }
        ++threads_;
        std::thread([this, c] { // waits for the sessions to end
            std::string error;
            {
                std::lock_guard<std::mutex> lock(activeMu_);
                if (active_) error = "turn Splitseat off first";
                else SignOutSeats(true);
            }
            if (error.empty()) {
                Writer w(MsgType::Ack);
                w.str("Seats signed out.");
                SendTo(c, w.data());
            } else {
                SendTo(c, ErrorMessage(error));
            }
            --threads_;
        }).detach();
        return true;
    }
    case MsgType::StartSeat: {
        const int seat = r.u8();
        if (!r.good()) return false;
        std::string error;
        if (!CallerIsAdmin(c)) error = "only an elevated administrator may do this";
        else if (seat < 0 || seat >= kMaxSeats) error = "no such seat";
        else if (StartSeatSession(seat, error)) {
            Writer w(MsgType::Ack);
            w.str(SeatLabel(seat) + " session starting.");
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
            const uint32_t w = r.u32(), h = r.u32(), hz = r.u32();
            if (k < MSSD_MAX_MONITORS) {
                req.Monitors[k].Width = w;
                req.Monitors[k].Height = h;
                req.Monitors[k].RefreshHz = std::clamp<uint32_t>(hz ? hz : 60, kMinSeatHz, kMaxSeatHz);
            }
        }
        if (!r.good()) return false;
        std::string error;
        if (!CallerIsAdmin(c) && c->session != WTSGetActiveConsoleSessionId()) error = "only an administrator or the console user may change seat monitors";
        else if (!active_) error = "Splitseat is off";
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
            SendTo(c, ErrorMessage("only an administrator or the console user may turn Splitseat on or off"));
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
            w.str(on ? "Splitseat is on." : "Splitseat is off.");
            SendTo(c, w.data());
            --threads_;
        }).detach();
        return true;
    }
    case MsgType::SetFocus: {
        const int seat = r.u8();
        if (!r.good()) return false;
        std::string error;
        if (!CallerIsAdmin(c) && c->session != WTSGetActiveConsoleSessionId()) error = "only an administrator or the console user may move the keyboard and mouse";
        else if (!active_ || !engine_) error = "Splitseat is off";
        else if (seat != kFocusNext && seat != kFocusAllDesktop && seat >= kMaxSeats) error = "no such seat";
        else error = engine_->SetFocus(seat);
        if (!error.empty()) SendTo(c, ErrorMessage(error));
        return true;
    }
    case MsgType::SetDeskSeat: {
        const int desk = r.u8(), seat = r.u8();
        if (!r.good()) return false;
        std::string error;
        if (!ConsoleOrAdmin(c)) error = "only an administrator or the person at this PC may switch a shared desk";
        else if (!active_ || !engine_) error = "Splitseat is off";
        else error = engine_->SetDeskSeat(desk, seat == 0xFF ? -1 : seat);
        if (!error.empty()) SendTo(c, ErrorMessage(error));
        return true;
    }
    case MsgType::SetViewsHidden: {
        const int hidden = r.u8();
        if (!r.good()) return false;
        std::string error;
        if (!ConsoleOrAdmin(c)) error = "only an administrator or the person at this PC may show or hide the seat screens";
        else if (!active_ || !engine_) error = "Splitseat is off";
        else engine_->SetViewsHidden(hidden == 0xFF ? -1 : hidden ? 1 : 0);
        if (!error.empty()) SendTo(c, ErrorMessage(error));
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
    if (!session) return SeatLabel(seat) + " has no session";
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
    Log("%s (session %lu) monitors %s%s", SeatLabel(seat).c_str(), (unsigned long)session, desc.c_str(), ok ? "" : (" failed: error " + std::to_string(err)).c_str());
    return ok ? std::string() : "seat display refused the monitors: error " + std::to_string(err);
}

std::string Server::ActiveMessage() const
{
    Writer w(MsgType::ActiveState);
    w.u8(active_ ? 1 : 0);
    return w.data();
}

bool Server::ConsoleOrAdmin(const ClientPtr& c)
{
    return c->session == WTSGetActiveConsoleSessionId() || CallerIsAdmin(c);
}

// An elevated administrator, or an administrator signed in at the console whose token UAC
// filtered (Administrators is in it, deny-only): the person who owns this PC.
bool Server::AdminAtConsoleOrElevated(const ClientPtr& c)
{
    if (CallerIsAdmin(c)) return true;
    if (c->session != WTSGetActiveConsoleSessionId()) return false;
    if (!ImpersonateNamedPipeClient(c->ch->handle())) return false;
    bool admin = false;
    HANDLE token = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        BYTE sid[SECURITY_MAX_SID_SIZE];
        DWORD sidSize = sizeof(sid);
        DWORD size = 0;
        GetTokenInformation(token, TokenGroups, nullptr, 0, &size);
        std::vector<BYTE> buf(size);
        if (size && CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, sid, &sidSize) &&
            GetTokenInformation(token, TokenGroups, buf.data(), size, &size)) {
            const auto* groups = (const TOKEN_GROUPS*)buf.data();
            for (DWORD i = 0; i < groups->GroupCount && !admin; ++i) admin = EqualSid(groups->Groups[i].Sid, sid) != FALSE;
        }
        CloseHandle(token);
    }
    RevertToSelf();
    return admin;
}

std::string Server::SeatAccountsMessage()
{
    Writer w(MsgType::SeatAccounts);
    const std::vector<std::string> accounts = LocalAccounts();
    const size_t n = std::min<size_t>(accounts.size(), 255);
    w.u8((uint8_t)n);
    for (size_t i = 0; i < n; ++i) {
        const auto groups = LocalGroupsOf(Wide(accounts[i]));
        w.str(accounts[i]);
        w.u8(InGroup(groups, WinBuiltinRemoteDesktopUsersSid) || InGroup(groups, WinBuiltinAdministratorsSid) ? 1 : 0);
    }
    w.u8((uint8_t)kMaxSeats);
    for (int s = 0; s < kMaxSeats; ++s) {
        std::wstring password, account;
        const bool stored = s > 0 && seatcred::Load(s, password, &account);
        seatcred::Wipe(password);
        w.u8(stored ? 1 : 0);
        w.str(stored ? Utf8(account) : std::string());
    }
    w.str(AccountRightsProblem(consoleMode_));
    return w.data();
}

std::string Server::DeskMessage() const
{
    Writer w(MsgType::DeskState);
    const std::vector<int> turns = engine_ ? engine_->DeskTurns() : std::vector<int>{};
    w.u8((uint8_t)std::min<size_t>(turns.size(), kMaxDesks));
    for (size_t d = 0; d < turns.size() && d < (size_t)kMaxDesks; ++d) w.u8((uint8_t)turns[d]);
    return w.data();
}

std::string Server::FocusMessage() const
{
    Writer w(MsgType::FocusState);
    const std::vector<int> seats = engine_ ? engine_->FocusSeats() : std::vector<int>{ 0 };
    w.u8((uint8_t)(engine_ ? engine_->Focus() : 0));
    w.u8((uint8_t)seats.size());
    for (int s : seats) w.u8((uint8_t)s);
    w.u8(engine_ && engine_->ViewsHidden() ? 1 : 0);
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
        Log("Splitseat turned ON (%s)", why);
    } else {
        active_ = false;
        SignOutSeats(false); // first: their sessions release the seat devices (unless kept, disconnected)
        engine_->Stop(); // then routes and policies cleared, seat virtual devices removed
        Log("Splitseat turned OFF (%s)", why);
    }
    BroadcastToFrontends(ActiveMessage());
}

// Sign out every seat's session (not the console's, even if a seat uses the console account).
// With "keep seats signed in" (and !force), disconnect them instead: they keep running, and the
// next start reconnects them without a sign-in, so the Desktop does not blink.
void Server::SignOutSeats(bool force)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> l(mu_);
        std::string err;
        ParseConfig(configText_, cfg, err);
    }
    const DWORD console = WTSGetActiveConsoleSessionId();
    if (cfg.keepSignedIn && !force) {
        for (auto& si : EnumerateSessions()) {
            if (si.id == 0 || si.id == console || si.user.empty() || si.state == "Disconnected") continue;
            for (int s = 1; s < cfg.seatCount; ++s) {
                const std::string& account = cfg.seats[s].account;
                if (account.empty() || !(EqualsI(si.user, account) || EndsWithI(si.user, "\\" + account))) continue;
                const BOOL ok = WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, si.id, TRUE);
                Log("%s: session %lu (%s) kept signed in, disconnected%s", SeatLabel(s).c_str(), (unsigned long)si.id, si.user.c_str(), ok ? "" : " failed");
                break;
            }
        }
        return;
    }
    std::vector<uint32_t> pending;
    for (auto& si : EnumerateSessions()) {
        if (si.id == 0 || si.id == console || si.user.empty()) continue;
        for (int s = 1; s < cfg.seatCount; ++s) { // the Desktop is the console: never signed out
            const std::string& account = cfg.seats[s].account;
            if (account.empty() || !(EqualsI(si.user, account) || EndsWithI(si.user, "\\" + account))) continue;
            const BOOL ok = WTSLogoffSession(WTS_CURRENT_SERVER_HANDLE, si.id, FALSE);
            Log("%s: signing out session %lu (%s)%s", SeatLabel(s).c_str(), (unsigned long)si.id, si.user.c_str(), ok ? "" : " failed");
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

bool Server::StartSeatSession(int seat, std::string& error, bool restore, bool together)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::string perr;
        ParseConfig(configText_, cfg, perr);
    }
    if (seat == 0) { error = "the Desktop is this PC's own desktop; Splitseat never signs it in"; return false; }
    if (seat < 0 || seat >= cfg.seatCount || !cfg.seats[seat].enabled) { error = SeatLabel(seat) + " is not enabled"; return false; }
    const std::string account = cfg.seats[seat].account;
    if (account.empty()) { error = SeatLabel(seat) + " has no account"; return false; }
    ClientPtr prov = provider_.lock();
    if (!prov) { error = "the Splitseat protocol provider is not connected (is its WinStation installed and termsrv running?)"; return false; }
    std::wstring password, storedFor;
    if (!seatcred::Load(seat, password, &storedFor)) {
        error = "no password stored for seat " + std::to_string(seat + 1) + " (set it on the seat's card in Splitseat)";
        return false;
    }
    if (!storedFor.empty() && !seatcred::SameAccount(storedFor, Wide(account))) {
        seatcred::Wipe(password);
        error = SeatLabel(seat) + "'s stored password is for " + Utf8(storedFor) + ", not " + account + ": set its password again";
        return false;
    }
    std::string state;
    const DWORD existing = SeatSession(seat, &state);
    if (existing && state != "Disconnected") {
        seatcred::Wipe(password);
        error = SeatLabel(seat) + " is already signed in (session " + std::to_string(existing) + ", " + state + ")";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        const bool mineToTake = together && startingSeat_ == kSigningInTogether;
        if ((startingSeat_ >= 0 && !mineToTake) || (restoring_ && !restore)) { seatcred::Wipe(password); error = kSeatBusy; return false; }
        startingSeat_ = seat;
        reconnectSeat_ = existing ? seat : -1;
        reconnectFrom_ = existing;
    }

    // Its session is still there, disconnected: put it back without a sign-in (no "another user"
    // question). The provider raises a connection without credentials; once termsrv reports that
    // connection's (LogonUI) session, ReconnectSeatTo moves the old session onto it.
    if (existing) {
        // (Tried 2026-12-15: the same connection WITH the seat's credentials gets client Windows'
        // "another user is signed in" question too. Hence the move, then UnlockSeat.)
        seatcred::Wipe(password);
        {
            std::lock_guard<std::mutex> lock(mu_);
            unlockUntil_[seat] = GetTickCount64() + 120000; // it comes back locked: the credential provider unlocks it
            unlockSession_[seat] = existing;
        }
        Writer w(MsgType::StartSeatSession);
        w.u8((uint8_t)seat);
        w.str("");
        w.str("");
        w.str("");
        SendTo(prov, w.data());
        Log("%s: reconnecting its session %lu", SeatLabel(seat).c_str(), (unsigned long)existing);
        ++threads_;
        std::thread([this, seat, existing] {
            std::string st;
            bool back = false;
            for (int i = 0; i < 60 && !back; ++i) {
                if (WaitForSingleObject(stop_, 500) == WAIT_OBJECT_0) break;
                back = SeatSession(seat, &st) == existing && st == "Active";
            }
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (reconnectSeat_ == seat) { reconnectSeat_ = -1; reconnectFrom_ = 0; }
                if (startingSeat_ == seat) startingSeat_ = -1;
            }
            Log("%s session %lu %s", SeatLabel(seat).c_str(), (unsigned long)existing, back ? "reconnected" : "not reconnected within 30 s");
            if (engine_) engine_->Wake();
            --threads_;
        }).detach();
        return true;
    }

    const size_t slash = account.find('\\');
    const std::string domain = slash == std::string::npos ? "." : account.substr(0, slash);
    const std::string user = slash == std::string::npos ? account : account.substr(slash + 1);

    // A sign-in while any other session is active makes client Windows ask "sign in anyway?"
    // (and the other user to agree). The check is made at sign-in only: disconnect every other
    // active session now (they keep running) and put them back once the seat has signed in.
    std::vector<int> others;
    for (int s = 1; s < cfg.seatCount; ++s) {
        if (s == seat) continue;
        std::string st;
        const DWORD id = SeatSession(s, &st);
        if (!id || st != "Active") continue;
        if (WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, id, TRUE)) {
            others.push_back(s);
            Log("%s sign-in: %s's session %lu disconnected for it", SeatLabel(seat).c_str(), SeatLabel(s).c_str(), (unsigned long)id);
        } else {
            Log("%s sign-in: cannot disconnect %s's session %lu (error %lu)", SeatLabel(seat).c_str(), SeatLabel(s).c_str(), (unsigned long)id, GetLastError());
        }
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (int s : others) // in a "sign in together" round, added to the seats already waiting
            if (std::find(pendingSeats_.begin(), pendingSeats_.end(), s) == pendingSeats_.end()) pendingSeats_.push_back(s);
    }
    const DWORD console = WTSGetActiveConsoleSessionId();
    const std::string consoleUser = SessionUser(console);
    if (!consoleUser.empty() && !EqualsI(consoleUser, account) && !EndsWithI(consoleUser, "\\" + user)) {
        if (WTSDisconnectSession(WTS_CURRENT_SERVER_HANDLE, console, TRUE)) {
            std::lock_guard<std::mutex> lock(mu_);
            pendingConsole_ = (int)console;
            Log("%s sign-in: console session %lu (%s) disconnected for it", SeatLabel(seat).c_str(), console, consoleUser.c_str());
        } else {
            Log("%s sign-in: cannot disconnect console session %lu (error %lu)", SeatLabel(seat).c_str(), console, GetLastError());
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
    Log("%s sign-in started for %s\\%s", SeatLabel(seat).c_str(), domain.c_str(), user.c_str());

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

void Server::ContinueSignIns()
{
    // The next enabled seat with a stored password and no session. Waits up to 10 s for one whose
    // virtual keyboard and mouse are still being set up.
    for (int i = 0; i < 40; ++i) {
        if (WaitForSingleObject(stop_, 250) == WAIT_OBJECT_0 || !active_ || !engine_) break;
        Config cfg;
        uint32_t tried;
        {
            std::lock_guard<std::mutex> lock(mu_);
            std::string perr;
            ParseConfig(configText_, cfg, perr);
            tried = togetherTried_;
        }
        int next = -1;
        bool waiting = false;
        for (int s = 1; s < cfg.seatCount && next < 0; ++s) {
            if (!cfg.seats[s].enabled || cfg.seats[s].account.empty() || (tried & (1u << s)) || !seatcred::Has(s) || SeatSession(s)) continue;
            if (engine_->SeatReady(s)) next = s;
            else waiting = true;
        }
        if (next < 0) {
            if (waiting) continue;
            break;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            togetherTried_ |= 1u << next;
        }
        Log("%s: signing in while the console is still away (sign seats in together)", SeatLabel(next).c_str());
        std::string e;
        if (StartSeatSession(next, e, false, true)) return; // its sign-in ends in ReattachConsole again
        Log("%s session not started: %s", SeatLabel(next).c_str(), e.c_str());
    }
    ReattachConsole("seats signed in together");
}

// The credential provider in a session's lock screen asks whether to unlock it (credprov/). Only
// LogonUI itself, in that session, gets an answer; it gets the seat's password only for a seat the
// service is putting back right now (StartSeatSession), once that session is active again.
std::string Server::SeatUnlockReply(const ClientPtr& c, DWORD session)
{
    Writer w(MsgType::SeatUnlockReply);
    auto answer = [&](int state) { w.u8((uint8_t)state); w.str(""); w.str(""); w.str(""); return w.data(); };
    if (c->session != session) return answer(0);
    wchar_t image[MAX_PATH] = {}, expected[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, c->pid);
    const bool named = proc && QueryFullProcessImageNameW(proc, 0, image, &len);
    if (proc) CloseHandle(proc);
    GetSystemDirectoryW(expected, MAX_PATH);
    wcscat_s(expected, L"\\LogonUI.exe");
    if (!named || _wcsicmp(image, expected) != 0) {
        Log("Seat unlock request from pid %lu refused: not LogonUI", c->pid);
        return answer(0);
    }
    int seat = -1;
    for (int s = 1; s < kMaxSeats && seat < 0; ++s)
        if (SeatSession(s) == session) seat = s;
    if (seat < 0) return answer(0); // the Desktop, or nobody's seat
    std::string state;
    SeatSession(seat, &state);
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (unlockSession_[seat] != session || GetTickCount64() > unlockUntil_[seat] || state != "Active") return answer(1);
        unlockUntil_[seat] = 0;
    }
    Config cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::string perr;
        ParseConfig(configText_, cfg, perr);
    }
    std::wstring password, storedFor;
    if (!seatcred::Load(seat, password, &storedFor)) return answer(1);
    const std::string& account = cfg.seats[seat].account;
    const size_t slash = account.find('\\');
    w.u8(2);
    w.str(slash == std::string::npos ? account : account.substr(slash + 1));
    w.str(slash == std::string::npos ? "." : account.substr(0, slash));
    std::string utf8 = Utf8(password);
    seatcred::Wipe(password);
    w.str(utf8);
    SecureZeroMemory(utf8.data(), utf8.size());
    Log("%s: unlocking its session %lu after putting it back", SeatLabel(seat).c_str(), (unsigned long)session);
    return w.data();
}

DWORD Server::SeatSession(int seat, std::string* state)
{
    Config cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        std::string perr;
        ParseConfig(configText_, cfg, perr);
    }
    if (seat < 1 || seat >= cfg.seatCount) return 0;
    const std::string& account = cfg.seats[seat].account;
    if (account.empty()) return 0;
    for (auto& si : EnumerateSessions())
        if (si.id != 0 && !si.user.empty() && (EqualsI(si.user, account) || EndsWithI(si.user, "\\" + account))) {
            if (state) *state = si.state;
            return si.id;
        }
    return 0;
}

// termsrv reported the credential-less connection's session (its seat input request): move the
// seat's old session onto it. Not on the caller's thread: termsrv waits for the input reply.
void Server::ReconnectSeatTo(int seat, DWORD oldSession, DWORD tempSession)
{
    ++threads_;
    std::thread([this, seat, oldSession, tempSession] {
        for (int attempt = 1; attempt <= 10; ++attempt) {
            if (WaitForSingleObject(stop_, 1000) == WAIT_OBJECT_0) break;
            // The service runs as SYSTEM: no password needed.
            if (WTSConnectSessionW(oldSession, tempSession, const_cast<PWSTR>(L""), TRUE)) {
                Log("%s: session %lu moved onto its new connection (session %lu)", SeatLabel(seat).c_str(), (unsigned long)oldSession, (unsigned long)tempSession);
                break;
            }
            Log("%s: moving session %lu onto session %lu failed (attempt %d, error %lu)", SeatLabel(seat).c_str(), (unsigned long)oldSession,
                (unsigned long)tempSession, attempt, GetLastError());
        }
        --threads_;
    }).detach();
}

void Server::RestoreSeats(std::vector<int> seats)
{
    restoring_ = true;
    ++threads_;
    std::thread([this, seats] {
        for (int seat : seats) {
            if (WaitForSingleObject(stop_, 500) == WAIT_OBJECT_0 || !active_) break;
            std::string e;
            if (!StartSeatSession(seat, e, true)) {
                Log("%s: not reconnected: %s", SeatLabel(seat).c_str(), e.c_str());
                continue;
            }
            for (int i = 0; i < 80; ++i) { // until its reconnect finished (StartSeatSession's watcher)
                if (WaitForSingleObject(stop_, 500) == WAIT_OBJECT_0) break;
                std::lock_guard<std::mutex> lock(mu_);
                if (startingSeat_ != seat) break;
            }
        }
        restoring_ = false;
        if (engine_) engine_->Wake();
        --threads_;
    }).detach();
}

void Server::ReattachConsole(const char* why, bool signedIn)
{
    // "Sign seats in together": the console is away already, so sign the other waiting seats in
    // now rather than putting it back and taking it away again for each of them.
    if (signedIn && active_) {
        Config cfg;
        std::lock_guard<std::mutex> lock(mu_);
        std::string perr;
        ParseConfig(configText_, cfg, perr);
        if (cfg.signInTogether && pendingConsole_ >= 0) {
            if (startingSeat_ > 0 && startingSeat_ < 32) togetherTried_ |= 1u << startingSeat_;
            startingSeat_ = kSigningInTogether; // nobody else starts a seat meanwhile
            reconnectSeat_ = -1;
            reconnectFrom_ = 0;
            ++threads_;
            std::thread([this] { ContinueSignIns(); --threads_; }).detach();
            return;
        }
    }
    int session;
    std::vector<int> seats;
    {
        std::lock_guard<std::mutex> lock(mu_);
        session = pendingConsole_;
        pendingConsole_ = -1;
        startingSeat_ = -1;
        reconnectSeat_ = -1;
        reconnectFrom_ = 0;
        togetherTried_ = 0;
        seats.swap(pendingSeats_);
    }
    if (!seats.empty()) RestoreSeats(seats);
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
