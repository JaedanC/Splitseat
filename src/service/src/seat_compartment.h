// Own network (NetMode::Own): each such seat's session gets a network stack of its own, a Windows
// network compartment as process-isolated containers use, with its own adapter bridged onto the
// LAN. The seat then has its own address from the router, its own 127.0.0.1 and its own ports,
// like a separate PC. Learned on branch compartment-test (MultiseatCompartmentCtl):
//
//   - HCN (computenetwork.dll): one Transparent network on the chosen wired adapter (shared by
//     the seats), per seat a namespace created with ReadyOnCreate (= the compartment) and an
//     endpoint added to it;
//   - the HNS v1 "host attach" (vmcompute.dll HNSCall POST /endpoints/<id>/attach) puts the
//     endpoint's adapter into the compartment (without it there is no adapter);
//   - Windows' DHCP client does not serve other compartments, so each seat has a DHCP client
//     thread of ours, switched into its compartment (port 68 is free there);
//   - SetSessionCompartmentId puts the seat's session in it: programs started afterwards use it.
//
// Nothing here runs unless Config::ownNetwork is on, the PC supports it, and a seat is set to
// Own. Other seats and modes are SeatNetwork's and untouched. HNS calls are slow (creating the
// network moves the adapter onto a virtual switch: tens of seconds), so a worker thread does them;
// Apply only says what is wanted and reports how far it got.
//
// Off undoes everything: leases released, sessions back in the default compartment, endpoints,
// namespaces and the network (if Splitseat made it) deleted. A state file lists what exists, so
// the next service start removes what a crash left.
#pragma once
#include <multiseat/config.h>
#include <multiseat/driver_report.h>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>

#include <array>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class SeatCompartment {
public:
    SeatCompartment();
    ~SeatCompartment();

    // Engine thread, every pass while on: what is wanted, and each Own seat's state into rep
    // (rep.seats must hold the seats' sessions already).
    void Apply(const multiseat::Config& cfg, multiseat::DriverReport& rep);
    // Splitseat off: everything undone (waits for the worker), except, with keepSignedInSeats,
    // the seats whose sessions stay (disconnected): their programs keep their network.
    void Stop(bool keepSignedInSeats);
    // A seat's new session, before anyone signs in to it (the provider's seat input request):
    // into the seat's compartment, so every program of the sign-in uses the seat's network.
    // Waits up to timeoutMs for the compartment (Splitseat may have just been turned on).
    // Only for seats set to Own (the caller checks); false = not in time / failed.
    bool AttachBeforeSignIn(int seat, uint32_t session, DWORD timeoutMs);
    // Any other seat's new session: back in the default compartment if its (reused) session ID
    // still points at an old one.
    static void EnsureDefaultCompartment(int seat, uint32_t session);
    // The chosen adapter may be used: wired, or Wi-Fi with wifi_bridge on.
    static bool AdapterAllowed(const multiseat::Config& cfg);
    // At service start: undo what a run that ended without Stop (a crash) left.
    static void CleanupAfterCrash();

    struct Lease; // DHCP state of one seat (seat_compartment.cpp)
    struct SeatSlot;

private:
    static bool CheckOwnNetworkSupportCached();
    void Worker();
    void ShellGuard();
    void Reconcile();
    void RepairCompartments();
    void Watch(int seat, SeatSlot& slot);
    void Unwatch(SeatSlot& slot);
    static void WINAPI OnInterfaceChange(PVOID context, PMIB_IPINTERFACE_ROW row, MIB_NOTIFICATION_TYPE type);
    void SaveState();
    bool EnsureNetwork(const std::string& adapter, std::string& err);
    bool EnsureNatNetwork(std::string& err);
    bool EnsureHyperVSwitch(const std::string& adapter, std::string& err);
    // The network key (adapter_) of Splitseat's NAT; any other key is a bridged adapter's name.
    static constexpr const char* kNatKey = "*nat*";
    void DeleteNetwork();
    bool SetUpSeat(int seat, SeatSlot& slot, std::string& err);
    void TearDownSeat(int seat, SeatSlot& slot);
    bool AttachLocked(int seat, SeatSlot& slot, uint32_t session, const char* when);

    std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    std::thread shell_;          // ShellGuard
    bool quit_ = false;
    bool dirty_ = false;
    bool stopping_ = false;       // Stop waits for the worker to take everything down
    bool stateDirty_ = false;     // the state file needs writing (a session joined outside the worker)

    // Wanted (from Apply), under mu_.
    std::array<bool, multiseat::kMaxSeats> want_{};
    std::array<int32_t, multiseat::kMaxSeats> session_{};
    std::array<bool, multiseat::kMaxSeats> kept_{};
    std::array<uint32_t, multiseat::kMaxSeats> repairs_{}; // compartments Windows deleted and we restored (worker) // kept on its network while off (kept signed in)
    std::array<std::string, multiseat::kMaxSeats> seatName_;
    std::string adapter_;
    bool notify_ = true;          // own_network_watch=notify (Config::ownNetworkNotify)
    bool watchChanged_ = false;   // notify_ changed: the worker switches the seats' watches
    std::string pcName_;

    // The network (worker thread).
    GUID network_{};
    bool haveNetwork_ = false;
    bool networkOurs_ = false;    // Splitseat created it (deleted at Off)
    std::string vmSwitch_;        // a Hyper-V switch Splitseat made (Wi-Fi bridging), removed at Off
    std::string networkAdapter_;
    std::string networkError_;    // under mu_ (reported)
    std::string failedKey_;       // the network that failed to come up last (worker), for the back-off
    ULONGLONG nextNetworkTry_ = 0, networkBackoff_ = 0;

    // Per seat; created and removed by the worker under mu_ (Apply reads them under mu_).
    std::array<std::unique_ptr<SeatSlot>, multiseat::kMaxSeats> seats_;
};
