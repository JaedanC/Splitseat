// Shared between service, seat agents and the frontend.
// The frontend is a client of the session-0 service over this named pipe.
#pragma once
#include <cstdint>

namespace multiseat {

// Seat bitmasks (DevicePolicy::sharedSeats, Feed::seats) are uint64_t: bit = seat index.
inline constexpr int kMaxSeats = 33; // the Desktop + Seats 1-32 (driver tables and the access filter's seat bits allow up to 61)

// Where the keyboards and mice go (SetFocus, FocusState, CompositorFocus). kFocusAssigned: each
// to the seat it is assigned to (unassigned ones and the Desktop's to the Desktop), the normal
// state. 1..kMaxSeats-1: every keyboard and mouse to that seat (the KVM shortcut, for when a seat
// lost its own). kFocusAllDesktop: every keyboard and mouse to the Desktop, seat screens shown.
// kFocusNext (SetFocus only): the next of those, like the KVM shortcut.
inline constexpr int kFocusAssigned = 0, kFocusAllDesktop = 0xFE, kFocusNext = 0xFF;
inline constexpr wchar_t kServicePipeName[] = LR"(\\.\pipe\multiseat.service)";
inline constexpr uint32_t kProtocolVersion = 1;
inline constexpr char kBuildVersion[] = "0.2.0";
inline constexpr wchar_t kServiceName[] = L"MultiseatService";

// How a physical device feeds seats (design notes: "Sharing modes").
enum class SharingMode : uint8_t {
    Exclusive,   // routed, one physical -> one seat's virtual device
    Broadcast,   // input copied to every sharing seat
    Kvm,         // hotkey picks the receiving seat
    SplitKeys,   // key subsets per seat (keyboards)
    SplitScreen, // compositor tiles seats (monitors)
    Mix,         // audio streams mixed (speakers)
    FanOut,      // capture copied to each seat (microphones)
    Passthrough, // real device given to one seat, blocked for others
};

// How a device is remembered (design notes: "Device identity").
enum class IdentityPolicy : uint8_t {
    FollowDevice, // keyed by serial number
    FollowPort,   // keyed by USB location path (prefix match = hub inheritance)
};

// ------------------------------------------------------------------ IPC
//
// The service owns the named pipe. Every pipe message is one Wire-encoded
// frame: u16 MsgType, then the body listed below (see wire.h for encoding).
// The service learns each client's session and process from the pipe itself
// (GetNamedPipeClientSessionId), never from what the client claims.

inline constexpr uint32_t kMaxMessageBytes = 4u << 20;

// Provider: the Multiseat protocol provider inside termsrv (NETWORK SERVICE). The service
// only answers its requests when the client process is termsrv's.
enum class ClientRole : uint8_t { Unknown = 0, Frontend = 1, Agent = 2, Tool = 3, Provider = 4 };

enum class SeatSessionEventKind : uint8_t { LoggedOn = 1, Closed = 2, Failed = 3 };

enum class MsgType : uint16_t {
    // client -> service
    Hello = 1,        // u32 protocolVersion, u8 ClientRole, str clientName
    GetConfig = 10,   // (empty)
    SetConfig = 11,   // str configText                -> Config broadcast, or Error
    AgentReport = 20, // Snapshot                      (agents only)
    GetStatus = 30,   // (empty)                       -> Status
    GetDriverStatus = 31, // (empty)                   -> DriverStatus
    // Provider only, at NotifySessionId (before termsrv asks for input handles): make seat
    // u8 seat's virtual keyboard/mouse the input of session u32 session.  -> SeatInputReply
    SeatInputRequest = 40, // u8 seat, u32 session
    // Provider only: u8 seat, u32 session, u8 SeatSessionEventKind
    SeatSessionEvent = 41,
    // Provider only: the seat session's audio channel (Remote Desktop audio, MS-RDPEA) was opened.
    // u8 seat, u32 session, str channel name. The service creates a pipe for it and keeps the
    // server end (it plays the seat's sound on the seat's own output device, service/src/seat_audio.h);
    // the provider opens the client end and hands it to the session, as Remote Desktop's own
    // provider does with its TSVCPIPE pipes.                       -> Ack (str pipe name) or Error
    SeatAudioChannel = 42,
    // Seat 2-4's account password: u8 seat, str account ("" = the config's), str password (empty =
    // forget). Windows must accept it first (LogonUser); stored as an LSA secret with the account;
    // the account is let into Remote Desktop Users (seat sessions need it). Administrators, or
    // anyone in the console session.                                                -> Ack or Error
    SetSeatPassword = 32,
    StartSeat = 33,       // u8 seat: start the seat's session now (elevated administrators)  -> Ack or Error
    // Multiseat on/off (administrators, or anyone in the console session): u8 on.
    // On: routing applied, seat sessions started. Off: drivers back to pass-through, seat
    // sessions signed out. The service always starts Off (nothing survives a restart).  -> Ack or Error; ActiveState to frontends
    SetActive = 34,
    // The compositor (console session; administrators or the console user): give seat u8 seat
    // the monitors u8 count x (u32 width, u32 height, u32 refresh Hz). The service finds the seat's session
    // itself and sends IOCTL_MSSD_SET_MONITORS to its seat display, which only session 0 may
    // open.                                                                         -> Ack or Error
    SetSeatMonitors = 35,
    // KVM (administrators, or anyone in the console session): where the keyboards and mice go,
    // u8 focus (kFocusAssigned, a seat, kFocusAllDesktop, or kFocusNext like the KVM shortcut).
    // Nothing on success (FocusState to frontends), Error otherwise.
    SetFocus = 38,
    // Show or hide every seat screen: u8 hidden (0, 1, 0xFF = toggle). While hidden every keyboard
    // and mouse types into the Desktop. Administrators, or anyone in the console session.
    // Nothing on success (FocusState to frontends), Error otherwise.
    SetViewsHidden = 39,
    // A new local account for seat u8 seat: str account, str password. Member of Users and Remote
    // Desktop Users; its password is stored for the seat. Administrators only (elevated, or an
    // administrator signed in at the console).                                    -> Ack or Error
    CreateSeatAccount = 36,
    GetSeatAccounts = 37, // (empty)                                                 -> SeatAccounts
    // Sign every seat session out now (only while Splitseat is off; with "keep seats signed in"
    // they stay, disconnected). Administrators, or anyone in the console session.  -> Ack or Error
    SignOutSeats = 43,
    // The credential provider in a session's LogonUI (lock screen): u32 session. The service
    // checks that the caller is LogonUI in that session, and answers SeatUnlockReply.
    SeatUnlock = 44,
    // Shared desks (Config::desks): give desk u8 desk to seat u8 seat (0xFF = the next of its
    // seats, like its keyboard's shortcut). Only seats that can take input (signed in by
    // Splitseat) and the Desktop. Administrators, or anyone in the console session.
    // Nothing on success (DeskState to frontends), Error otherwise.
    SetDeskSeat = 45,

    // service -> client
    Welcome = 100,    // u32 protocolVersion, str serviceBuild, u8 consoleMode, u32 serviceSession, str configPath
    Error = 101,      // str message
    Ack = 102,        // str message (a tool request succeeded)
    Config = 110,     // u64 revision, str configText  (sent on GetConfig and to every frontend when it changes)
    Agents = 120,     // u32 count, then per agent: u32 session, u32 pid, u64 msSinceReport, u8 hasSnapshot, [Snapshot]
    Status = 130,     // u64 configRevision, u32 frontends, u32 agents, then per agent: u32 session, u32 pid, str user, u64 msSinceReport
    DriverStatus = 140, // DriverReport (sent to frontends when it changes, and on GetDriverStatus)
    // u8 ok, u64 keyboard, u64 mouse, str error. The handles are already in the requesting
    // process (read handles opened from kernel mode); it owns them (GetInputHandles).
    SeatInputReply = 150,
    // service -> provider: raise a connection that signs the seat's account in to a new session.
    // u8 seat, str user, str domain, str password (sent only to termsrv's provider; never logged)
    StartSeatSession = 160,
    // service -> frontends: u8 active (after Welcome and whenever it changes)
    ActiveState = 170,
    // service -> frontends: u8 focus (kFocusAssigned, a seat, kFocusAllDesktop), u8 count, count x
    // u8 the KVM cycle (kFocusAssigned, the seats that can take input, kFocusAllDesktop), u8 seat
    // screens hidden. After Welcome and whenever it changes.
    FocusState = 172,
    // u8 n, n x (str local account (enabled, normal accounts), u8 may sign in to a seat (Remote
    // Desktop Users or Administrators)), then u8 kMaxSeats x (u8 password stored, str the account
    // it was stored for, "" = unknown (stored by an older build)), str why the service cannot
    // manage seat accounts ("" = it can: it runs as SYSTEM or elevated)
    SeatAccounts = 171,
    // To SeatUnlock: u8 state (0 = not a seat session, or nothing to do: stop asking; 1 = a seat
    // the service may be putting back: ask again; 2 = unlock now), str user, str domain, str
    // password (only with 2).
    SeatUnlockReply = 173,
    // service -> frontends: game controllers in use now, u32 n, n x str instance ID (of the device
    // carrying its XUSB interface). Sent every ~100 ms while any is in use. The service reads every
    // controller; a frontend cannot read another seat's.
    PadActivity = 174,
    // service -> frontends: u8 n, n x u8 the seat whose turn each shared desk is (Config::desks
    // order; 0 = the Desktop, also while Splitseat is off). After Welcome and whenever it changes.
    DeskState = 175,

    // Compositor control pipe (CompositorPipeName(): frontend <-> MultiseatCompositor in the
    // same session; not the service pipe).
    // frontend -> compositor
    CompositorLayout = 200,    // str layout (SerializeDisplayLayout), str seat accounts ("a1|a2|..")
    CompositorKvmSwitch = 201, // u32 group, u32 view index to show (0xFFFFFFFF = next)
    CompositorQuit = 202,      // (empty)
    CompositorEditor = 203,    // u64 editor HWND (0 = none): views are stacked just below it, so
                               //   the editor can never end up hidden behind them
    CompositorHideViews = 204, // u8 hidden (also toggled by Ctrl+Alt+End)
    CompositorFocus = 205,     // u8 seat that has this PC's keyboard and mouse (0 = this PC)
    CompositorDesks = 206,     // u8 n, n x u8 the seat whose turn each shared desk is: a view with
                               //   desk d is shown only while it is its seat's turn at desk d
    // compositor -> frontend
    CompositorStatus = 210,    // u32 count, then per view: u32 index, u8 ViewState, u32 session,
                               //   u32 width, u32 height, u32 fps*10, u32 latency avg us,
                               //   u32 latency max us, u64 dropped, u8 shown (KVM)
    CompositorWindowMoved = 211, // u32 view index, i32 x, i32 y, i32 w, i32 h (desktop coords; framed windows)
};

} // namespace multiseat
