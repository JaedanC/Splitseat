// What the service's policy engine has pushed to the drivers, and what the
// drivers report back: per seat, its virtual keyboard/mouse; per filtered
// device, its input route, access policy and live counters.
#pragma once
#include <multiseat/wire.h>

#include <cstdint>
#include <string>
#include <vector>

namespace multiseat {

struct SeatVirtualDevices {
    uint8_t seat = 0;               // 0-based
    int32_t session = -1;           // Windows session the seat is signed in to, -1 = none
    std::string keyboardInstance;   // the seat virtual keyboard's keyboard collection ("" = missing)
    std::string mouseInstance;
};

struct FilteredDevice {
    std::string instanceId;         // the stack the filters are attached to
    std::string ownerId;            // config key it belongs to (assigned device), "" if none
    std::string label;              // human-readable
    uint8_t kind = 0;               // MSIN_KIND_*
    int8_t seat = -1;               // seat it feeds / belongs to, -1 = none
    bool seatVirtual = false;       // one of the seats' own virtual devices
    // input filter
    bool inputFiltered = false;
    uint8_t routeMode = 0;          // MSIN_MODE_*
    std::string routeTarget;
    uint32_t packets = 0, passed = 0, dropped = 0, redirected = 0, redirectFailed = 0;
    // access filter
    bool accessFiltered = false;
    bool hasPolicy = false;
    uint64_t allowedSessions = 0;
    uint32_t opensAllowed = 0, opensDenied = 0;
};

struct DriverReport {
    bool vinputOk = false, accessOk = false, inputOk = false;
    std::string vinputError, accessError, inputError;
    uint64_t configRevision = 0;
    std::vector<SeatVirtualDevices> seats;
    std::vector<FilteredDevice> devices;
    std::vector<std::string> notes; // things the engine could not do as configured

    // Applications (service/src/steam_guard.h): one Steam per seat.
    enum SteamState : uint8_t { SteamOff = 0, SteamNotRunning = 1, SteamGuarded = 2, SteamFailed = 3 };
    uint8_t steamState = SteamOff;      // SteamOff: the setting is off (or Multiseat is)
    std::vector<int32_t> steamSessions; // Windows sessions running steam.exe
    std::string steamOwner;             // account whose Steam holds the machine-wide event
    std::string steamError;             // SteamFailed: why

    // Seat audio (service/src/seat_audio.h): each seat session's own sound device, played on the
    // seat's output.
    struct SeatAudioStatus {
        uint8_t seat = 0;
        uint32_t session = 0;
        std::string output;             // the device it plays on now ("" = none yet)
        std::string state;              // "waiting for the session", "ready", "playing", "idle", "error"...
        std::string format;             // "PCM 48000 Hz 2 ch 16-bit"
        std::string error;
        uint64_t blocks = 0;            // audio blocks received
        uint32_t droppedMs = 0;         // sound dropped because the device's buffer was full
    };
    std::vector<SeatAudioStatus> seatAudio; // one per open audio channel
    struct SeatOutput { uint8_t seat = 0; std::string name; };
    std::vector<SeatOutput> seatOutputs;    // playback devices of the sound devices assigned to each seat

    void Write(Writer& w) const;
    bool Read(Reader& r);
};

} // namespace multiseat
