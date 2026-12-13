// One Steam per seat.
//
// Every Steam client creates the machine-wide event "Global\Valve_SteamIPC_Class" with a NULL
// DACL, so the Steam of any Windows session can open it. A Steam that starts while another
// session's Steam is running signals it, and that one shuts down: only one Steam per PC.
// Everything else Steam names is per session (\Sessions\N\BaseNamedObjects), so Steam in two
// seats works once that event is closed to other accounts.
//
// Per seat (preferred): while no Steam holds the event, SteamGuard puts a symbolic link in its
// place, \BaseNamedObjects\Valve_SteamIPC_Class -> \??\Valve_SteamIPC_Class. \?? is each sign-in's
// own DosDevices directory (where mapped drives live), so every account's Steam that creates or
// opens "Global\Valve_SteamIPC_Class" gets its own event: each seat's Steam, and the games in that
// seat looking for "the" Steam, see only their seat's. Nothing is refused, so no Steam stalls.
// (VM-tested 2026-12-13: three seat accounts got three events.) The link lives while the service
// holds its handle: Off (or a service stop) removes it.
//
// Fallback: a Steam that started before Multiseat was on (e.g. the Desktop's, at Windows sign-in)
// holds the real event, so the link cannot be placed. Then the guard gives that event a DACL that
// allows only its owner and SYSTEM, so another seat's Steam cannot shut it down. That Steam's
// CreateEvent fails with access denied, which Steam copes with badly (asserts, its main loop
// stalls, "steamwebhelper is not responding"), so the frontend asks to restart the first Steam;
// as soon as that event is gone the link goes in. Off restores the NULL DACL. Steam itself is never
// modified.
//
// Each Steam must still sign in to a different Steam account: Steam's servers allow one session
// per account and sign the other out ("Session Replaced").
#pragma once
#include <multiseat/driver_report.h>

#include <functional>
#include <map>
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
    void Restore(); // the link removed; the NULL DACL back, if we changed it and the event is still there
    bool TryLink(); // place the per-seat link if the name is free; true while we hold it
    // An administrator signs in twice (UAC): the limited and the elevated logon each have their own
    // \?? directory, so "Run as administrator" would get another event than the user's normal Steam.
    // Each elevated \??\Valve_SteamIPC_Class is linked to the limited one's, as without Multiseat.
    void LinkElevatedHalves();
    HANDLE link_ = nullptr;
    std::map<std::wstring, HANDLE> elevatedLinks_; // elevated logon \?? path -> our link handle

    std::function<void()> onChange_;
    std::thread thread_;
    HANDLE stop_ = nullptr;
    mutable std::mutex mu_;
    uint8_t state_ = multiseat::DriverReport::SteamOff;
    std::vector<int32_t> sessions_;
    std::string owner_, error_;
    ULONGLONG nextSessionScan_ = 0;
};
