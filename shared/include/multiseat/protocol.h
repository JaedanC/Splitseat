// Shared between service, seat agents and the frontend.
// The frontend is a client of the session-0 service over this named pipe.
#pragma once
#include <cstdint>

namespace multiseat {

inline constexpr int kMaxSeats = 4;
inline constexpr wchar_t kServicePipeName[] = LR"(\\.\pipe\multiseat.service)";
inline constexpr uint32_t kProtocolVersion = 1;
inline constexpr char kBuildVersion[] = "0.1.0";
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
    // Tools (elevated administrators only):
    SetSeatPassword = 32, // u8 seat, str password (stored as an LSA secret; empty = forget)  -> Ack or Error
    StartSeat = 33,       // u8 seat: start the seat's session now                           -> Ack or Error
    // Multiseat on/off (administrators, or anyone in the console session): u8 on.
    // On: routing applied, seat sessions started. Off: drivers back to pass-through, seat
    // sessions signed out. The service always starts Off (nothing survives a restart).  -> Ack or Error; ActiveState to frontends
    SetActive = 34,
    // The compositor (console session; administrators or the console user): give seat u8 seat
    // the monitors u8 count x (u32 width, u32 height). The service finds the seat's session
    // itself and sends IOCTL_MSSD_SET_MONITORS to its seat display, which only session 0 may
    // open.                                                                         -> Ack or Error
    SetSeatMonitors = 35,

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

    // Compositor control pipe (CompositorPipeName(): frontend <-> MultiseatCompositor in the
    // same session; not the service pipe).
    // frontend -> compositor
    CompositorLayout = 200,    // str layout (SerializeDisplayLayout), str seat accounts ("a1|a2|..")
    CompositorKvmSwitch = 201, // u32 group, u32 view index to show (0xFFFFFFFF = next)
    CompositorQuit = 202,      // (empty)
    CompositorEditor = 203,    // u64 editor HWND (0 = none): views are stacked just below it, so
                               //   the editor can never end up hidden behind them
    CompositorHideViews = 204, // u8 hidden (also toggled by Ctrl+Alt+End)
    // compositor -> frontend
    CompositorStatus = 210,    // u32 count, then per view: u32 index, u8 ViewState, u32 session,
                               //   u32 width, u32 height, u32 fps*10, u32 latency avg us,
                               //   u32 latency max us, u64 dropped, u8 shown (KVM)
    CompositorWindowMoved = 211, // u32 view index, i32 x, i32 y, i32 w, i32 h (desktop coords; framed windows)
};

} // namespace multiseat
