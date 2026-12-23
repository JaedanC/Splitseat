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
    uint8_t inputVersion = 0;           // the input filter's MSIN_VERSION (2+: Broadcast copies); 0 = not loaded / unknown
    bool accessSeatBits = false;        // allowedSessions masks: bit 0 session 0, bit 1+s seat s (else bit n = session n)
    std::string vinputError, accessError, inputError;
    uint64_t configRevision = 0;
    std::vector<SeatVirtualDevices> seats;
    std::vector<FilteredDevice> devices;
    std::vector<std::string> notes; // things the engine could not do as configured

    // Applications (service/src/steam_guard.h): one Steam per seat.
    // SteamPerSeat: every account's Steam gets its own copy of the event (the preferred state).
    // SteamGuarded: fallback while a Steam that started before Multiseat holds the real event.
    enum SteamState : uint8_t { SteamOff = 0, SteamNotRunning = 1, SteamGuarded = 2, SteamFailed = 3, SteamPerSeat = 4 };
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
        uint32_t droppedMs = 0;         // sound skipped to keep within the seat sound delay
        uint32_t queuedMs = 0;          // sound queued after the last block (about what the seat hears late)
    };
    std::vector<SeatAudioStatus> seatAudio; // one per open audio channel
    struct SeatOutput { uint8_t seat = 0; std::string name; };
    std::vector<SeatOutput> seatOutputs;    // playback devices of the sound devices assigned to each seat
    // Seats signed in for a while without a sound channel (seat audio on), and the services that
    // accept session-change notifications but do not answer their control handler: Windows hands
    // those notifications to services in turn, so one hung service (e.g. NVIDIA's FrameView SDK
    // service) keeps Remote Desktop's redirector from hearing that a seat connected, and the seat
    // never gets its sound channel. "Display name (service name)".
    std::vector<uint8_t> seatsWithoutSound;
    std::vector<std::string> audioBlockers;

    // Game controllers (service/src/gamepads.h): every XInput controller present, the seat it
    // belongs to and its player number (its player light, which XInput numbers from).
    struct Gamepad {
        std::string instanceId;         // the controller's physical device (what is assigned)
        int8_t seat = -1;               // -1 = assigned to no seat: every seat can use it
        uint8_t player = 0;             // 1-4 = XInput player number, 0 = none yet
        std::string error;              // its player light could not be read or cleared
        bool needsReconnect = false;    // assigned, wireless, not yet behind the filters: switch it off and on
    };
    std::vector<Gamepad> gamepads;

    // Seat network addresses (service/src/seat_network.h): each seat not on the PC's shared
    // address, and whether its sockets are on its own address now.
    enum NetState : uint8_t { NetWaiting = 0, NetActive = 1, NetError = 2 };
    struct SeatNet {
        uint8_t seat = 0;
        uint8_t state = NetWaiting;
        std::string address;            // "192.168.1.51/24" ("" = not known yet)
        std::string adapter;            // the adapter it is on
        std::string detail;             // NetWaiting / NetError: why
        bool added = false;             // Splitseat added the address to the adapter (removed at Off)
        uint32_t binds = 0, connects = 0, errors = 0; // sockets moved since On (driver counters)
    };
    std::vector<SeatNet> seatNet;
    std::string netError;               // the network driver as a whole (missing, not starting)

    void Write(Writer& w) const;
    bool Read(Reader& r);
};

} // namespace multiseat
