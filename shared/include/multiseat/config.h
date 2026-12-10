// The Multiseat configuration: seats, device assignments and per-device
// policies. One model and one text format (.mscfg) shared by the frontend
// (documents the user saves) and the service (the active config).
#pragma once
#include <multiseat/display_layout.h>
#include <multiseat/protocol.h>

#include <array>
#include <cstdint>
#include <map>
#include <string>

namespace multiseat {

enum class NetMode : uint8_t {
    Shared, // the PC's normal address; servers on the same port clash between seats
    Dhcp,   // own vNIC (own MAC) gets its own lease from the router
    Static, // one of the PC's addresses, bound by the WFP redirect
};

struct SeatConfig {
    std::string name;
    std::string account;      // Windows user the seat logs in as, e.g. "seat1"
    bool enabled = true;
    NetMode netMode = NetMode::Shared;
    std::string staticIp;     // NetMode::Static
    std::string dhcpAdapter;  // NetMode::Dhcp: existing vEthernet name; empty = create "vEthernet (<seat>)"
    uint64_t affinity = 0;    // logical processor mask, 0 = all
};

struct DevicePolicy {
    SharingMode mode = SharingMode::Exclusive;
    IdentityPolicy identity = IdentityPolicy::FollowDevice;
    uint8_t sharedSeats = 0;  // bitmask of extra seats for shared modes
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

struct Config {
    int seatCount = 2;
    std::array<SeatConfig, kMaxSeats> seats;
    std::map<std::string, int> assigned;          // instance ID (upper-case) -> seat index
    std::map<std::string, DevicePolicy> policy;
    std::map<std::string, DeviceRecord> records;  // for assigned devices
    DisplayLayout display;                        // where seats' screens appear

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
