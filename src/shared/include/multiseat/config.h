// The Multiseat configuration: seats, device assignments and per-device
// policies. One model and one text format (.mscfg) shared by the frontend
// (documents the user saves) and the service (the active config).
#pragma once
#include <multiseat/display_layout.h>
#include <multiseat/hotkey.h>
#include <multiseat/protocol.h>

#include <array>
#include <cstdint>
#include <map>
#include <string>

namespace multiseat {

// A seat's network address (service/src/seat_network.h, drivers/net). Every mode but Shared puts
// the seat account's sockets on the seat's own IPv4 address while Splitseat is on.
enum class NetMode : uint8_t {
    Shared, // the PC's normal address; servers on the same port clash between seats
    Dhcp,   // own vNIC (own MAC) gets its own lease from the router
    Static, // an address of this PC (added to staticAdapter while on, if it is not there yet)
    // Own network: the seat's session gets a network stack of its own (a Windows network
    // compartment, as containers use) with its own adapter bridged onto the LAN, its own address
    // from the router, its own 127.0.0.1 and its own ports. Only while Config::ownNetwork is on
    // and the PC supports it (OwnNetworkSupport); otherwise the seat behaves as Shared.
    // Appended last: older Splitseat versions read "network=own" as Shared.
    Own,
};

// Own network support on this PC: the Host Network Service (Windows feature "Containers") and the
// HNS calls Splitseat uses. Cheap (no service call); for the UI and the service.
struct OwnNetworkSupport {
    bool available = false;
    std::string reason; // why not, for the UI ("" when available)
};
OwnNetworkSupport CheckOwnNetworkSupport();

// Seat index 0 is the Desktop: this PC's own desktop (the console session, whoever is signed
// in here; the admin, and a player too if they like). It has no account and Multiseat never
// signs it in or out. Indices 1-3 are Seat 1-3: sessions of their own, each with its own
// Windows account, shown on the monitors by the compositor.
std::string SeatLabel(int index); // "Desktop", "Seat 1", ...

struct SeatConfig {
    std::string name;         // index 0: always "Desktop"
    std::string account;      // Windows user the seat logs in as, e.g. "seat1" (index 0: none)
    bool enabled = true;
    NetMode netMode = NetMode::Shared;
    std::string staticIp;     // NetMode::Static
    // Seat audio: the output the seat's sound plays on, as the playback endpoint's device instance
    // ID ("SWD\MMDEVAPI\{0.0.0.00000000}.{guid}"), one of those of its assigned sound devices.
    // "" = automatic (headphones, then speakers, then the others, e.g. a monitor's).
    std::string audioOutput;
    // On speakers shared by several seats (SharingMode::Mix): this seat's volume (0-100) and
    // balance (-100 = left only, 0 = both, 100 = right only).
    int mixVolume = 100, mixPan = 0;
    std::string dhcpAdapter;  // NetMode::Dhcp: existing vEthernet name; empty = create "vEthernet (<seat>)"
    std::string staticAdapter; // NetMode::Static: the adapter staticIp is added to (friendly name) when the PC lacks it
    // Also move dual-stack IPv6 servers ([::], e.g. Java, .NET DualMode, Godot) onto the seat's
    // address. Off by default: an IPv6-only socket cannot bind there and the program fails.
    bool dualStack = false;
    uint64_t affinity = 0;    // logical processor mask, 0 = all
};

struct DevicePolicy {
    SharingMode mode = SharingMode::Exclusive;
    IdentityPolicy identity = IdentityPolicy::FollowDevice;
    uint64_t sharedSeats = 0; // bitmask of extra seats for shared modes (bit = seat index, 0 = the Desktop)
    bool IsDefault() const { return mode == SharingMode::Exclusive && identity == IdentityPolicy::FollowDevice && !sharedSeats; }
};

// What we remember about an assigned device so it can still be shown, and
// re-matched, while it is unplugged.
struct DeviceRecord {
    std::string name;         // human-readable (USB product string when available)
    std::string kind;
    std::string location;     // USB location path when last seen
    std::string hardwareKey;  // USB\VID_xxxx&PID_yyyy
    bool hasSerial = false;
};

// A shared desk (KVM): a keyboard, mouse, sound device and screen that one seat at a time uses.
// Its devices belong to no seat (so while it is the Desktop's turn they simply work here); the
// service routes them to the seat whose turn it is, and the compositor shows that seat on the
// desk's screen. The "next seat" shortcut pressed on the desk's own keyboard moves the desk on
// (docs/design-notes.md, "Shared desks").
struct DeskConfig {
    std::string name;
    uint64_t seats = 0;    // the seats it takes turns between (bit = seat index, 0 = the Desktop)
    std::string monitor;   // the desk's screen: monitor instance ID (upper-case), empty = none
};
inline constexpr int kMaxDesks = 8;

struct Config {
    int seatCount = 2;                            // the Desktop + seatCount - 1 seats
    std::array<SeatConfig, kMaxSeats> seats;
    std::map<std::string, int> assigned;          // instance ID (upper-case) -> seat index
    std::map<std::string, DevicePolicy> policy;
    std::map<std::string, DeviceRecord> records;  // for assigned devices (and desk devices)
    std::vector<DeskConfig> desks;                // at most kMaxDesks
    std::map<std::string, int> deskDevices;       // instance ID (upper-case) -> desk index; never also in 'assigned'
    DisplayLayout display;                        // where seats' screens appear
    std::string hotkeyViews = kDefaultHotkeyViews; // show/hide every seat screen (everything types into the Desktop while hidden)
    std::string hotkeyNext = kDefaultHotkeyNext;   // this PC's keyboard and mouse to the next seat
    std::string hotkeyDesk = kDefaultHotkeyDesk;   // on a shared desk's keyboard: the desk to its next seat
    // Applications: let each seat run its own Steam. Steam signs out the Steam of every other
    // Windows session when it starts (through its machine-wide event, see service/src/steam_guard.h);
    // while Multiseat is on, the service stops that.
    bool steamPerSeat = true;
    // Seat audio: the seat sound delay, the most sound queued for a seat's output (60..1000 ms).
    // Windows sends a seat's sound in ~186 ms blocks, so below ~200 ms it gets choppy.
    int audioLatencyMs = 250;
    // Seat sign-ins. Client Windows refuses a new sign-in while another session is active, so the
    // Desktop is disconnected for a moment while a seat signs in.
    // signInTogether: sign every seat in while the Desktop is away once (one blink, not one per seat).
    // keepSignedIn: turning Splitseat off disconnects the seat sessions instead of signing them
    // out; the next start only reconnects them, which needs no blink.
    bool signInTogether = true;
    bool keepSignedIn = false;
    // Own network (NetMode::Own): the master switch, off by default. Off = no seat uses it (seats
    // set to Own act as Shared) and Splitseat makes no network compartments at all.
    bool ownNetwork = false;
    std::string ownNetworkAdapter; // the wired adapter seats are bridged onto (friendly name)
    // How the service notices that Windows deleted a seat's compartment (a packaged app closed in
    // the seat, service/src/seat_compartment.cpp): true = Windows' interface-change notification
    // (within milliseconds; a 10 s check as a backstop), false = a check every second.
    bool ownNetworkNotify = true;
    // Bridge seats onto the LAN over Wi-Fi too (Own network and Own adapter). Off by default: a Wi-Fi
    // client may only use its own MAC, so Hyper-V rewrites the seats' MACs to the Wi-Fi one and
    // whether the router still gives each seat its own lease depends on the router (UniFi and many
    // others do). Wired Ethernet is the safe choice.
    bool wifiBridge = false;
    // Own network type. false = bridged onto the LAN through ownNetworkAdapter (each seat a device
    // of its own on the LAN, address from the router). true = NAT behind this PC (a private network
    // of Splitseat's; works on any connection, Wi-Fi included, but other PCs cannot reach a seat).
    bool ownNetworkNat = false;

    Config() { Reset(); }
    void Reset();                                 // default seats, no devices
};

inline constexpr int kConfigVersion = 1;

std::string SerializeConfig(const Config& c);
// Returns false with a human-readable error for files that are not configs or
// were written by a newer version. Unknown keys and sections are ignored.
bool ParseConfig(const std::string& text, Config& out, std::string& err);

// File helpers (UTF-8 paths). WriteFileAtomic writes a temp file and swaps it
// in, creating parent folders, so a crash mid-save never truncates the file.
bool ReadFileUtf8(const std::string& path, std::string& out);
bool WriteFileAtomic(const std::string& path, const std::string& text);
std::string ProgramDataDir();                    // "%ProgramData%\Multiseat"

} // namespace multiseat
