// Frontend side of the service pipe. Connects in the background, a reader
// thread queues incoming messages, and Poll() (once per frame, UI thread)
// applies them, so all state below is only touched on the UI thread.
#pragma once
#include <multiseat/pipe.h>
#include <multiseat/driver_report.h>
#include <multiseat/protocol.h>
#include <multiseat/snapshot.h>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct AgentInfo {
    uint32_t session = 0;        // verified by the service from the pipe
    uint32_t pid = 0;
    uint64_t msSinceReport = 0;  // at the time the list was received
    bool hasSnapshot = false;
    multiseat::Snapshot snapshot;
};

struct LocalAccount {
    std::string name;
    bool canSignIn = false; // Remote Desktop Users or Administrators: may sign in to a seat
};

class ServiceClient {
public:
    ServiceClient();
    ~ServiceClient();
    void Poll(double now);
    bool Connected() const { return connected_; }
    const std::string& Status() const { return status_; }
    bool SendConfig(const std::string& text);
    bool SendActive(bool on);    // Multiseat on/off
    bool SendFocus(int seat);    // KVM: this PC's keyboard and mouse to 'seat' (0 = the Desktop, -1 = next)
    bool SendDeskSeat(int desk, int seat); // a shared desk to 'seat' (-1 = the next of its seats)
    bool SendViewsHidden(int hidden); // 0, 1, -1 = toggle
    bool SendSignOutSeats();     // only while Splitseat is off
    // Seat accounts. The password is only passed on (never kept); "" = forget.
    bool SendSeatPassword(int seat, const std::string& account, const std::string& password);
    bool SendCreateAccount(int seat, const std::string& account, const std::string& password);

    // Received from the service; valid while connected.
    std::string serviceBuild, serviceConfigPath;
    bool serviceConsoleMode = false;
    uint32_t serviceSession = 0;
    bool hasConfig = false;
    uint64_t configRevision = 0;
    std::string configText;
    std::vector<AgentInfo> agents;
    bool hasDriverReport = false;
    multiseat::DriverReport driverReport; // what the service pushed to the drivers, with live counters
    double driverReportAt = 0;
    double agentsReceivedAt = 0;
    // Game controllers the service saw in use (PadActivity): instance ID -> when (ImGui time).
    std::unordered_map<std::string, double> padActiveAt;
    int active = -1;             // Multiseat on (1) / off (0) as the service reports it; -1 = unknown
    int focus = 0;               // where the keyboards and mice go (multiseat::kFocusAssigned, a seat, kFocusAllDesktop)
    bool viewsHidden = false;    // seat screens hidden: everything types into the Desktop
    std::vector<int> focusSeats{ 0, 0xFE }; // the KVM cycle now (see protocol.h FocusState)
    std::vector<int> deskTurns;  // shared desks: whose turn each is (DeskState; 0 = the Desktop)
    std::string lastError;       // last Error message from the service
    double lastErrorAt = -100;
    std::string lastAck;         // last Ack message (a request succeeded)
    double lastAckAt = -100;
    // Local accounts and stored seat passwords (refreshed every few seconds).
    bool hasSeatAccounts = false;
    std::vector<LocalAccount> localAccounts;
    bool passwordStored[multiseat::kMaxSeats] = {};
    std::string passwordAccount[multiseat::kMaxSeats]; // account a seat's password was stored for ("" = unknown)
    std::string accountsProblem; // why the service cannot manage seat accounts ("" = it can)

private:
    void Disconnect(const char* why);
    void ReaderLoop();
    void Apply(const std::string& msg, double now);

    std::unique_ptr<multiseat::PipeChannel> ch_;
    std::thread reader_;
    HANDLE stop_;
    std::mutex inboxMutex_;
    std::deque<std::string> inbox_;
    std::atomic<bool> readerDone_{ false };
    bool connected_ = false;
    double nextTry_ = 0;
    double nextAccounts_ = 0;
    std::string status_ = "not connected";
};
