// Turns the active config into driver state:
//  - each enabled seat gets its own virtual keyboard and mouse (vinput, index 91 + seat)
//  - each assigned device's keyboard/mouse collections are routed (input filter)
//    into its seat's virtual keyboard/mouse
//  - assigned devices and seat virtual devices may only be opened from their
//    seat's session, plus session 0 where Windows services run (access filter);
//    a seat nobody is signed in to: no user session at all
// Re-applied on config changes and every few seconds (hot-plug, logons), pushing
// only differences. Stop() returns the drivers to pass-through.
#pragma once
#include <multiseat/config.h>
#include <multiseat/driver_report.h>
#include <multiseat/filter_clients.h>
#include <multiseat/hotkey.h>
#include <multiseat/vinput_client.h>

#include "seat_audio.h"
#include "seat_network.h"
#include "seat_compartment.h"
#include "steam_guard.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// Seat input for a session created by the protocol provider (see PrepareSeatInput).
struct SeatInputResult {
    bool ok = false;
    uint64_t keyboard = 0, mouse = 0; // handle values in the target process
    std::string error;
};

class PolicyEngine {
public:
    using ReportCallback = std::function<void(const multiseat::DriverReport&)>;
    explicit PolicyEngine(ReportCallback onReportChanged);
    ~PolicyEngine();

    void Start(const multiseat::Config& config, uint64_t revision);
    void SetConfig(const multiseat::Config& config, uint64_t revision);
    void Stop();                                   // clears routes/policies, removes seat virtual devices
    multiseat::DriverReport Report() const;
    void Wake() { SetEvent(wake_); } // re-apply now
    // A seat session's audio channel from the protocol provider (our end, owned from now on).
    void AddAudioChannel(int seat, uint32_t session, const std::string& channel, HANDLE pipe) { audio_->AddChannel(seat, session, channel, pipe); }

    // Make seat 'seat' (0-based) the input of session 'session': tag its virtual keyboard/mouse
    // with DEVPKEY_Device_SessionId (win32k scopes input devices by it), recreate them, open
    // them from kernel mode and duplicate the handles into process 'targetPid' (termsrv, which
    // hands them to the session through the provider's GetInputHandles). Runs on the caller's
    // thread and takes a few seconds.
    SeatInputResult PrepareSeatInput(int seat, uint32_t session, DWORD targetPid);
    // The same moment (a seat's new session, nobody signed in yet): a seat on Own network gets
    // its session into its own network stack first, so all of its sign-in uses it. Blocks up to
    // ~20 s while the seat's network is still being built; no-op for every other seat.
    void PrepareSeatNetwork(int seat, uint32_t session);

    // Called (on the engine thread; must not block) for an enabled seat with an account that
    // nobody is signed in to, at most once a minute per seat. Set before Start.
    void SetSeatStarter(std::function<void(int seat)> starter) { seatStarter_ = std::move(starter); }
    // The starter was refused because another seat is signing in: try again within seconds.
    void RetrySeatSoon(int seat) { if (seat >= 0 && seat < 32) retrySoon_ |= 1u << seat; }
    // As of the last evaluation, the seat could sign in: enabled, with an account, its virtual
    // keyboard and mouse present and settled (a seat that signs in without them has no input).
    bool SeatReady(int seat) const { return seat > 0 && seat < 32 && (seatReady_ & (1u << seat)); }

    static constexpr ULONG kSeatDeviceIndexBase = 91; // seat 1 -> KBD91 / MOU91

    // KVM: where the keyboards and mice go (kFocusAssigned, a seat = all of them to it,
    // kFocusAllDesktop; see protocol.h). The KVM shortcut on any keyboard (detected by the input
    // filter) moves to the next of FocusSeats(). SetFocus(-1 or kFocusNext) = the next one.
    // Takes effect at once. "" or why not.
    std::string SetFocus(int seat);
    // Seat screens hidden: every keyboard and mouse types into the Desktop (no routes at all)
    // until they are shown again, which also returns to kFocusAssigned (each keyboard and mouse to
    // its own seat). The "show/hide screens" shortcut toggles it from any keyboard.
    // hidden: 0, 1, or -1 = toggle.
    void SetViewsHidden(int hidden);
    bool ViewsHidden() const { return viewsHidden_; }
    int Focus() const { return focus_; }
    std::vector<int> FocusSeats() const; // the KVM cycle now: kFocusAssigned, seats, kFocusAllDesktop
    // Called (on any thread) when the focus or the list of seats it can move to changes, or a
    // shared desk changes seats.
    void SetFocusCallback(std::function<void()> cb) { onFocus_ = std::move(cb); }
    // Shared desks (Config::desks): give desk 'desk' to 'seat' (-1 = the next of its seats). The
    // seat must be one of the desk's and able to take input (or the Desktop). "" on success.
    std::string SetDeskSeat(int desk, int seat);
    std::vector<int> DeskTurns() const; // the seat whose turn each desk is (0 = the Desktop)
    // Called when Ctrl+Alt+PageDown could not switch (why), so the person at the PC can be told.
    void SetHotkeyErrorCallback(std::function<void(const std::string&)> cb) { onHotkeyError_ = std::move(cb); }

    // Empty the filters' list of physical devices (attach_list.h) and restart those devices,
    // so none is filtered. Called on Off and when the service starts (after a crash or a
    // restart while On, the list may still name devices).
    static void ReleasePhysicalDevices();

private:
    void Run();
    void HotkeyLoop();
    void ApplyOnce();
    void ResetDrivers();
    SeatInputResult DoSeatInput(int seat, uint32_t session, DWORD pid);

    std::mutex jobMu_; // one PrepareSeatInput at a time
    std::function<void(int)> seatStarter_;
    ULONGLONG lastStartAttempt_[multiseat::kMaxSeats] = {}; // engine thread
    std::atomic<uint32_t> retrySoon_{ 0 };                  // seats to retry after a busy refusal
    std::atomic<uint32_t> seatReady_{ 0 };                  // SeatReady
    std::map<std::string, int> padSession_; // engine thread: controller (HID instance) -> session its player light was cleared for
    std::map<std::string, std::set<std::string>> padAttach_; // engine thread: assigned device -> its wireless controllers' parent IDs
    std::set<std::string> poweredOff_;      // engine thread: wireless controllers switched off this On (once each)
    std::atomic<int> inputSession_[multiseat::kMaxSeats]; // session fed by the seat's devices (-1 = none; set in the constructor)

    ReportCallback onReportChanged_;
    mutable std::mutex mu_;
    multiseat::Config config_;
    uint64_t revision_ = 0;
    multiseat::DriverReport report_;
    std::unique_ptr<SteamGuard> steam_; // one Steam per seat, while on
    std::unique_ptr<SeatAudio> audio_;  // each seat session's own sound device, played on the seat's output
    std::unique_ptr<SeatCompartment> own_; // Own network seats: compartments, adapters, DHCP (engine thread; Stop after it ends)
    std::unique_ptr<SeatNetwork> net_;  // each seat's sockets on its own address (engine thread; Stop after it ends)
    // Seats signed in without a sound channel (engine thread): since when, per seat session.
    ULONGLONG noSoundSince_[multiseat::kMaxSeats] = {};
    int noSoundSession_[multiseat::kMaxSeats]; // -1 (set in the constructor)
    // Services that hold up Windows' session-change notifications (see DriverReport::audioBlockers),
    // found by a background check at most once a minute.
    // Shared with the check's thread, which may outlive the engine.
    struct Blockers {
        std::mutex mu;
        std::vector<std::string> list;
    };
    std::shared_ptr<Blockers> blockers_ = std::make_shared<Blockers>();
    ULONGLONG nextBlockerCheck_ = 0;
    std::string reportFingerprint_;
    HANDLE wake_ = nullptr, stop_ = nullptr;
    std::thread thread_;
    // Driver handles: only used on the engine thread (and in Stop after it ends).
    multiseat::VInputClient vinput_;
    multiseat::AccessClient access_;
    bool seatBits_ = false;      // the access filter has the session map: masks carry seat bits
    bool legacyLogged_ = false;
    multiseat::InputClient input_;

    // KVM focus. focusMu_ also covers pushing routes (ApplyOnce step 4), so a switch and an
    // engine pass never undo each other.
    mutable std::mutex focusMu_;
    std::atomic<int> focus_{ 0 };
    std::atomic<bool> viewsHidden_{ false };
    // Routes from the config (assigned devices), without the KVM overlay; pushed again when the
    // screens are shown.
    std::map<std::string, std::pair<ULONG, std::string>> baseRoutes_;
    std::map<std::string, std::pair<ULONG, std::string>> FullRoutesLocked() const; // base + KVM focus
    // Broadcast: (collection, target) copies (MSIN_MODE_COPY), from the config; they apply while
    // each keyboard and mouse goes to its own seat (FullCopiesLocked).
    using CopySet = std::set<std::pair<std::string, std::string>>;
    CopySet baseCopies_;
    CopySet FullCopiesLocked() const;
    // Makes the filter's routes and copies exactly these (copies only with a version 2+ driver).
    bool PushRoutesLocked(multiseat::InputClient& in, const std::map<std::string, std::pair<ULONG, std::string>>& want,
                          const CopySet& copies, bool log);
    // Shortcuts from the config, given to the input filter by HotkeyLoop.
    multiseat::Hotkey hotkeys_[3]; // [MSIN_HOTKEY_NEXT_SEAT, MSIN_HOTKEY_VIEWS, MSIN_HOTKEY_DESK], under focusMu_
    bool hotkeysDirty_ = true;
    void TakeHotkeys(const multiseat::Config& c);
    // The KVM cycle: kFocusAssigned, the seats that can take input, kFocusAllDesktop.
    std::vector<int> focusSeats_{ multiseat::kFocusAssigned, multiseat::kFocusAllDesktop };
    std::set<std::string> consoleInputs_[2];           // [keyboard, mouse] collections not assigned to a seat (or the Desktop's)
    std::set<std::string> allInputs_[2];               // every filtered keyboard/mouse collection but the seats' own
    std::string focusTarget_[multiseat::kMaxSeats][2]; // seat virtual keyboard/mouse collections
    multiseat::InputClient focusInput_;
    // Game controllers (every HID game collection): which seat each is (0 = the Desktop, also
    // for unassigned ones) and its access mask: its own seat only. Under focusMu_.
    struct PadAccess { int seat = 0; uint64_t active = 0, inactive = 0; };
    std::map<std::string, PadAccess> padAccess_;
    uint64_t PadMaskLocked(const PadAccess& p) const;
    void PushPadPoliciesLocked(multiseat::AccessClient& client);
    multiseat::AccessClient focusAccess_;
    std::thread hotkeyThread_;
    std::function<void()> onFocus_;
    std::function<void(const std::string&)> onHotkeyError_;
    // Shared desks, under focusMu_: the seats each takes turns between, its keyboard/mouse
    // collections ([keyboard, mouse]), and whose turn it is. Its devices are assigned to no seat,
    // so the Desktop's turn needs no route; another seat's turn routes them to that seat's virtual
    // keyboard and mouse (FullRoutesLocked).
    std::vector<uint64_t> deskSeats_;
    std::vector<std::array<std::set<std::string>, 2>> deskInputs_;
    std::vector<int> deskTurn_;
    int NextDeskSeatLocked(int desk) const; // -1: none can take it
};
