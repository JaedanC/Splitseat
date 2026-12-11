// One Steam per seat.
//
// Every Steam client creates the machine-wide event "Global\Valve_SteamIPC_Class" with a NULL
// DACL, so the Steam of any Windows session can open it. A Steam that starts while another
// session's Steam is running signals it, and that one shuts down: only one Steam per PC.
// Everything else Steam names is per session (\Sessions\N\BaseNamedObjects), so Steam in two
// seats works once that event is closed to other accounts.
//
// SteamGuard watches for the event (twice a second) and, when its DACL is NULL, gives it one
// that allows only its owner (the account whose Steam created it) and SYSTEM. Another seat's
// Steam then cannot open it, starts anyway and leaves the first one running. Steam itself is not
// modified. Off (or on Stop) restores the NULL DACL, so Steam behaves as without Multiseat.
//
// Each Steam must still sign in to a different Steam account: Steam's servers allow one session
// per account and sign the other out ("Session Replaced").
#pragma once
#include <multiseat/driver_report.h>

#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

class SteamGuard {
public:
    // onChange: called on the guard's thread when Status() changes (must not block).
    explicit SteamGuard(std::function<void()> onChange);
    ~SteamGuard();
    void SetEnabled(bool on); // starts/stops the watching thread
    // Fills the Steam fields of a driver report.
    void Status(multiseat::DriverReport& rep) const;

private:
    void Run();
    void Check();
    void Restore(); // the NULL DACL back, if we changed it and the event is still there

    std::function<void()> onChange_;
    std::thread thread_;
    HANDLE stop_ = nullptr;
    mutable std::mutex mu_;
    uint8_t state_ = multiseat::DriverReport::SteamOff;
    std::vector<int32_t> sessions_;
    std::string owner_, error_;
    ULONGLONG nextSessionScan_ = 0;
};
