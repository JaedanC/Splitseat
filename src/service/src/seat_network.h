// Seat network addresses: each seat's sockets on the seat's own IPv4 address, while Splitseat is
// on. Splitseat's own ForceBindIP, done in Windows' network stack instead of inside each game:
// the MultiseatNet driver (drivers/net, multiseat/net_ioctl.h) moves the sockets, this class
// decides which address each seat gets and gives the driver its rules (multiseat/net_redirect.h).
//
// Per seat (Config: SeatConfig::netMode):
//   Shared - nothing: the PC's own address, as without Splitseat.
//   Static - an address of this PC. If the PC does not have it, it is added to the chosen adapter
//            while Splitseat is on (Windows' "active" store: gone after a restart anyway), as a
//            "skip as source" address so the PC's own traffic keeps its usual address. On a DHCP
//            adapter Windows' DHCP/static coexistence is switched on first (without it, adding an
//            address turns DHCP off and the PC loses its own address; seen in the VM), and back
//            off at Off.
//   Dhcp   - the address the seat's own vNIC (Hyper-V virtual switch) got from the router.
// Whose sockets: a seat's Windows account (Seat 1-3), the account signed in at the PC (Desktop).
//
// Off removes the rules (the WFP session closes), the addresses Splitseat added and the
// coexistence it switched on. A state file lists what was added, so the next service start
// undoes it after a crash.
#pragma once
#include <multiseat/config.h>
#include <multiseat/driver_report.h>
#include <multiseat/net_redirect.h>

#include <set>
#include <string>

class SeatNetwork {
public:
    SeatNetwork() = default;
    ~SeatNetwork() { Stop(); }

    // Engine thread, every pass while on: rules, addresses and the seats' state in rep.
    void Apply(const multiseat::Config& cfg, multiseat::DriverReport& rep);
    void Stop(); // everything Splitseat changed, undone
    // At service start: undo what a run that ended without Stop (a crash) left.
    static void CleanupAfterCrash();

private:
    struct Added {
        unsigned long ifIndex = 0;
        std::string ip;
        bool operator<(const Added& o) const { return ifIndex != o.ifIndex ? ifIndex < o.ifIndex : ip < o.ip; }
    };
    void SaveState() const;
    void RemoveAddress(const Added& a);
    multiseat::NetRedirect redirect_;
    std::set<Added> added_;             // addresses we added
    bool driverStarted_ = false;
    ULONGLONG nextDriverTry_ = 0;
    std::string driverError_;
    std::string desktopSid_; // the last account signed in at the PC (the Desktop's sockets)
};
