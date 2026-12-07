// Shared between service, seat agents and the frontend.
// The frontend is a client of the session-0 service over this named pipe.
#pragma once
#include <cstdint>

namespace multiseat {

inline constexpr int kMaxSeats = 4;
inline constexpr wchar_t kServicePipeName[] = LR"(\\.\pipe\multiseat.service)";
inline constexpr uint32_t kProtocolVersion = 1;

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

} // namespace multiseat
