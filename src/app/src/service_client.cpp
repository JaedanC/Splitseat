#include "service_client.h"

#include <multiseat/wire.h>

#include <cstdio>

using namespace multiseat;

ServiceClient::ServiceClient() : stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

ServiceClient::~ServiceClient()
{
    Disconnect("shutting down");
    CloseHandle(stop_);
}

void ServiceClient::Disconnect(const char* why)
{
    if (!ch_) return;
    SetEvent(stop_);              // makes the reader's Read() return
    if (reader_.joinable()) reader_.join();
    ch_.reset();
    ResetEvent(stop_);
    readerDone_ = false;
    connected_ = false;
    active = -1;
    hasConfig = false;
    agents.clear();
    hasDriverReport = false;
    {
        std::lock_guard<std::mutex> lock(inboxMutex_);
        inbox_.clear();
    }
    status_ = why;
}

void ServiceClient::ReaderLoop()
{
    std::string msg;
    while (ch_->Read(msg, stop_)) {
        std::lock_guard<std::mutex> lock(inboxMutex_);
        inbox_.push_back(std::move(msg));
    }
    readerDone_ = true;
}

void ServiceClient::Poll(double now)
{
    if (ch_ && readerDone_) Disconnect("connection lost");

    if (!ch_ && now >= nextTry_) {
        nextTry_ = now + 2.0;
        DWORD e = 0;
        ch_ = PipeChannel::Connect(kServicePipeName, &e);
        if (!ch_) {
            if (e == ERROR_FILE_NOT_FOUND) status_ = "service not running";
            else if (e == ERROR_PIPE_BUSY) status_ = "service busy";
            else if (e == ERROR_ACCESS_DENIED) status_ = "access denied";
            else { char b[48]; snprintf(b, sizeof(b), "error %lu", e); status_ = b; }
            return;
        }
        Writer hello(MsgType::Hello);
        hello.u32(kProtocolVersion);
        hello.u8((uint8_t)ClientRole::Frontend);
        hello.str("frontend");
        if (!ch_->Write(hello.data())) { ch_.reset(); status_ = "handshake failed"; return; }
        reader_ = std::thread(&ServiceClient::ReaderLoop, this);
        connected_ = true;
        status_ = "connected";
    }

    if (ch_ && connected_ && now >= nextAccounts_) {
        nextAccounts_ = now + 3.0;
        ch_->Write(Writer(MsgType::GetSeatAccounts).data());
    }

    std::deque<std::string> batch;
    {
        std::lock_guard<std::mutex> lock(inboxMutex_);
        batch.swap(inbox_);
    }
    for (auto& m : batch) Apply(m, now);
}

void ServiceClient::Apply(const std::string& msg, double now)
{
    Reader r(msg);
    switch (r.type()) {
    case MsgType::Welcome: {
        r.u32();
        serviceBuild = r.str();
        serviceConsoleMode = r.u8() != 0;
        serviceSession = r.u32();
        serviceConfigPath = r.str();
        break;
    }
    case MsgType::Config: {
        const uint64_t rev = r.u64();
        std::string text = r.str();
        if (r.good()) {
            configRevision = rev;
            configText = std::move(text);
            hasConfig = true;
        }
        break;
    }
    case MsgType::Agents: {
        std::vector<AgentInfo> list(r.count(64));
        for (auto& a : list) {
            a.session = r.u32();
            a.pid = r.u32();
            a.msSinceReport = r.u64();
            a.hasSnapshot = r.u8() != 0;
            if (a.hasSnapshot) a.snapshot.Read(r);
        }
        if (r.good()) {
            agents = std::move(list);
            agentsReceivedAt = now;
        }
        break;
    }
    case MsgType::DriverStatus: {
        multiseat::DriverReport rep;
        if (rep.Read(r)) {
            driverReport = std::move(rep);
            hasDriverReport = true;
            driverReportAt = now;
        }
        break;
    }
    case MsgType::PadActivity: {
        const uint32_t n = r.count(256);
        for (uint32_t i = 0; i < n && r.good(); ++i) {
            std::string id = r.str();
            if (r.good()) padActiveAt[std::move(id)] = now;
        }
        break;
    }
    case MsgType::ActiveState: {
        const uint8_t on = r.u8();
        if (r.good()) { active = on ? 1 : 0; if (!on) { viewsHidden = false; focus = 0; deskTurns.clear(); } }
        break;
    }
    case MsgType::FocusState: {
        const int f = r.u8();
        std::vector<int> seats(r.u8());
        for (auto& s : seats) s = r.u8();
        const bool hidden = !r.atEnd() && r.u8() != 0;
        if (r.good() && !seats.empty()) { focus = f; focusSeats = std::move(seats); viewsHidden = hidden; }
        break;
    }
    case MsgType::DeskState: {
        std::vector<int> turns(r.u8());
        for (auto& t : turns) t = r.u8();
        if (r.good()) deskTurns = std::move(turns);
        break;
    }
    case MsgType::SeatAccounts: {
        std::vector<LocalAccount> list(r.u8());
        for (auto& a : list) { a.name = r.str(); a.canSignIn = r.u8() != 0; }
        const int seats = r.u8();
        bool stored[multiseat::kMaxSeats] = {};
        std::string account[multiseat::kMaxSeats];
        for (int s = 0; s < seats; ++s) {
            const bool st = r.u8() != 0;
            std::string a = r.str();
            if (s < multiseat::kMaxSeats) { stored[s] = st; account[s] = std::move(a); }
        }
        std::string problem = r.atEnd() ? std::string() : r.str();
        if (r.good()) {
            accountsProblem = std::move(problem);
            localAccounts = std::move(list);
            for (int s = 0; s < multiseat::kMaxSeats; ++s) { passwordStored[s] = stored[s]; passwordAccount[s] = account[s]; }
            hasSeatAccounts = true;
        }
        break;
    }
    case MsgType::Ack:
        lastAck = r.str();
        lastAckAt = now;
        nextAccounts_ = 0; // something changed: refresh the accounts now
        break;
    case MsgType::Error:
        lastError = r.str();
        lastErrorAt = now;
        break;
    default:
        break;
    }
}

bool ServiceClient::SendActive(bool on)
{
    if (!ch_) return false;
    Writer w(MsgType::SetActive);
    w.u8(on ? 1 : 0);
    return ch_->Write(w.data());
}

bool ServiceClient::SendSignOutSeats()
{
    if (!ch_) return false;
    Writer w(MsgType::SignOutSeats);
    return ch_->Write(w.data());
}

bool ServiceClient::SendViewsHidden(int hidden)
{
    if (!ch_) return false;
    Writer w(MsgType::SetViewsHidden);
    w.u8(hidden < 0 ? 0xFF : (uint8_t)(hidden ? 1 : 0));
    return ch_->Write(w.data());
}

bool ServiceClient::SendDeskSeat(int desk, int seat)
{
    if (!ch_) return false;
    Writer w(MsgType::SetDeskSeat);
    w.u8((uint8_t)desk);
    w.u8(seat < 0 ? 0xFF : (uint8_t)seat);
    return ch_->Write(w.data());
}

bool ServiceClient::SendFocus(int seat)
{
    if (!ch_) return false;
    Writer w(MsgType::SetFocus);
    w.u8(seat < 0 ? 0xFF : (uint8_t)seat);
    return ch_->Write(w.data());
}

static bool SendSecret(PipeChannel* ch, MsgType type, int seat, const std::string& account, const std::string& password)
{
    if (!ch) return false;
    Writer w(type);
    w.u8((uint8_t)seat);
    w.str(account);
    w.str(password);
    const bool ok = ch->Write(w.data());
    SecureZeroMemory(const_cast<std::string&>(w.data()).data(), w.data().size());
    return ok;
}

bool ServiceClient::SendSeatPassword(int seat, const std::string& account, const std::string& password)
{
    return SendSecret(ch_.get(), MsgType::SetSeatPassword, seat, account, password);
}

bool ServiceClient::SendCreateAccount(int seat, const std::string& account, const std::string& password)
{
    return SendSecret(ch_.get(), MsgType::CreateSeatAccount, seat, account, password);
}

bool ServiceClient::SendConfig(const std::string& text)
{
    if (!ch_) return false;
    Writer w(MsgType::SetConfig);
    w.str(text);
    return ch_->Write(w.data());
}
