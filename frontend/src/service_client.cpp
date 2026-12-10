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
    case MsgType::ActiveState: {
        const uint8_t on = r.u8();
        if (r.good()) active = on ? 1 : 0;
        break;
    }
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

bool ServiceClient::SendConfig(const std::string& text)
{
    if (!ch_) return false;
    Writer w(MsgType::SetConfig);
    w.str(text);
    return ch_->Write(w.data());
}
