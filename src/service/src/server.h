// The service's pipe server: owns the active config, tracks connected
// frontends and seat agents, relays agent ground truth to frontends.
#pragma once
#include "policy_engine.h"

#include <multiseat/pipe.h>
#include <multiseat/snapshot.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class Server {
public:
    explicit Server(bool consoleMode);
    ~Server();
    // Loads the config and starts listening. Fails if another service instance
    // already owns the pipe.
    bool Start(std::string& err);
    void Stop();

private:
    struct Client {
        std::unique_ptr<multiseat::PipeChannel> ch;
        multiseat::ClientRole role = multiseat::ClientRole::Unknown;
        std::string name;
        DWORD session = 0, pid = 0;      // verified from the pipe, not claimed by the client
        bool hasSnapshot = false;
        multiseat::Snapshot snapshot;
        ULONGLONG lastReport = 0;
    };
    using ClientPtr = std::shared_ptr<Client>;

    void AcceptLoop(HANDLE firstInstance);
    void PadActivityLoop(); // which game controllers are in use, for the frontends' "in use" lights
    void ClientLoop(ClientPtr c);
    bool Handle(const ClientPtr& c, const std::string& msg); // false = drop the client
    void SendTo(const ClientPtr& c, const std::string& msg);
    void BroadcastToFrontends(const std::string& msg);
    std::string ConfigMessageLocked() const;
    std::string AgentsMessageLocked() const;
    std::string StatusMessageLocked() const;
    bool SaveConfigLocked();
    std::string DriverStatusMessage() const;
    bool CallerIsAdmin(const ClientPtr& c);  // elevated administrator (impersonates the pipe client)
    // Start seat 'seat's session through the protocol provider. Client Windows has one session
    // licence: a sign-in while any other session is active asks "Another user is signed in ...
    // sign in anyway?" (termsrv: "No license is available"), also for a seat reconnecting to its
    // own session. Only sign-ins are checked, so:
    //  - a seat with no session signs in alone: the console and every active seat session are
    //    disconnected first (they keep running) and put back once it signed in (or failed);
    //  - a seat whose session is disconnected is put back without a sign-in: the provider raises
    //    a connection without credentials and the old session is moved onto it
    //    (WTSConnectSession, as the console is), see ReconnectSeatTo.
    // restore: a seat RestoreSeats puts back (allowed while the others are being restored).
    // together: the next seat of a "sign seats in together" round (ContinueSignIns).
    bool StartSeatSession(int seat, std::string& error, bool restore = false, bool together = false);
    static constexpr const char* kSeatBusy = "another seat is signing in";
    // A seat sign-in ended (signedIn: successfully). Puts the console and the disconnected seats
    // back, unless "sign seats in together" signs the next seat in first.
    void ReattachConsole(const char* why, bool signedIn = false);
    void ContinueSignIns(); // signs in the seats still waiting while the console is away, then reattaches it
    static constexpr int kSigningInTogether = 1000; // startingSeat_ while ContinueSignIns looks for the next seat
    void ReconnectSeatTo(int seat, DWORD oldSession, DWORD tempSession);
    // After a sign-in: the seats disconnected for it, one at a time.
    void RestoreSeats(std::vector<int> seats);
    DWORD SeatSession(int seat, std::string* state = nullptr); // the seat account's session, 0 if none
    // Multiseat on/off. Off (the state after every start): drivers in pass-through, seat
    // sessions signed out, no seat sign-ins. On: the policy engine runs, seats start.
    void SetActive(bool on, const char* why);
    // Off: sign the seat sessions out, or with keep_signed_in (and !force) only disconnect them.
    void SignOutSeats(bool force = true);
    std::string ActiveMessage() const;
    std::string FocusMessage() const;
    std::string DeskMessage() const; // DeskState
    std::string SeatAccountsMessage();
    bool ConsoleOrAdmin(const ClientPtr& c);       // elevated administrator, or anyone in the console session
    bool AdminAtConsoleOrElevated(const ClientPtr& c); // also an administrator's UAC-filtered token at the console
    std::string SetSeatMonitors(int seat, const struct _MSSD_SET_MONITORS& req); // "" or the error

    bool consoleMode_;
    HANDLE stop_;
    std::atomic<int> threads_{ 0 };
    mutable std::mutex mu_;
    std::vector<ClientPtr> clients_;
    std::string configPath_;
    std::string configText_;   // normalized (re-serialized) active config
    uint64_t revision_ = 1;
    std::unique_ptr<PolicyEngine> engine_; // drives the drivers from the active config
    std::weak_ptr<Client> provider_;       // termsrv's protocol provider (persistent connection)
    std::mutex startMu_;                   // one seat sign-in at a time
    int pendingConsole_ = -1;              // console session disconnected for a seat sign-in (startMu_... see cpp)
    int startingSeat_ = -1;
    std::vector<int> pendingSeats_;        // seats whose sessions were disconnected for the current sign-in
    uint32_t togetherTried_ = 0;           // seats already tried in this "sign in together" round
    // A seat being put back (reconnected) comes back to its lock screen: the credential provider in
    // that session (credprov/) may unlock it until then (GetTickCount64), once it is active again.
    ULONGLONG unlockUntil_[multiseat::kMaxSeats] = {};
    DWORD unlockSession_[multiseat::kMaxSeats] = {};
    std::string SeatUnlockReply(const ClientPtr& c, DWORD session);
    int reconnectSeat_ = -1;               // seat being put back onto a credential-less connection
    DWORD reconnectFrom_ = 0;              // ...its (disconnected) session
    std::atomic<bool> restoring_{ false }; // RestoreSeats is putting seats back: no new sign-ins
    std::atomic<bool> active_{ false };
    std::weak_ptr<Client> activatedBy_;    // the frontend that turned Multiseat on (off when it disconnects)
    std::mutex activeMu_;                  // serializes SetActive
};
