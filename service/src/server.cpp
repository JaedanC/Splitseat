#include "server.h"

#include <multiseat/config.h>
#include <multiseat/log.h>
#include <multiseat/wire.h>

#include <algorithm>
#include <multiseat/driver_report.h>
#include <thread>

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

    // The policy engine turns the config into driver state and reports back.
    engine_ = std::make_unique<PolicyEngine>([this](const DriverReport& report) {
        Writer w(MsgType::DriverStatus);
        report.Write(w);
        BroadcastToFrontends(w.data());
    });
    engine_->Start(cfg, revision_);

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
    {
        std::lock_guard<std::mutex> lock(mu_);
        clients_.erase(std::remove(clients_.begin(), clients_.end(), c), clients_.end());
        if (wasAgent) agents = AgentsMessageLocked();
    }
    if (wasAgent) BroadcastToFrontends(agents);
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
        if (!engine_) return fail("the policy engine is not running");
        Log("Seat input request: seat %d, session %lu (termsrv pid %lu)", seat + 1, (unsigned long)session, c->pid);
        const SeatInputResult res = engine_->PrepareSeatInput(seat, session, c->pid);
        if (!res.ok) return fail(res.error);
        w.u8(1); w.u64(res.keyboard); w.u64(res.mouse); w.str("");
        SendTo(c, w.data());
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

bool Server::SaveConfigLocked()
{
    return WriteFileAtomic(configPath_, configText_);
}
