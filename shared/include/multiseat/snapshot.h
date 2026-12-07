// Ground truth measured by a seat agent from inside its own session: what that
// seat can actually see and open, independent of what the routing table says.
// The frontend compares it with the assignments ("Assigned vs Seen").
#pragma once
#include <multiseat/wire.h>

#include <cstdint>
#include <string>
#include <vector>

namespace multiseat {

enum class SeenKind : uint8_t {
    RawKeyboard = 1, // in GetRawInputDeviceList
    RawMouse = 2,
    RawHid = 3,
    HidInterface = 4, // HID device interface present in SetupDi; 'openable' = CreateFile succeeded
    AudioRender = 5,  // active playback endpoint
    AudioCapture = 6, // active recording endpoint
};
const char* SeenKindName(SeenKind k);

struct SeenDevice {
    SeenKind kind = SeenKind::RawHid;
    std::string instanceId;   // upper-cased PnP instance ID, matches the device tree
    std::string name;
    bool openable = true;     // HidInterface: false when the open was refused
    uint32_t openError = 0;   // Win32 error when the open was refused
};

struct SeenSocket {
    bool tcp = true;
    std::string localIp;
    uint16_t port = 0;
    std::string process;
};

struct Snapshot {
    uint32_t sessionId = 0;   // as reported by the agent; the service also records the verified one
    std::string user;         // DOMAIN\user the agent runs as
    std::string agentBuild;
    uint64_t timeUnixMs = 0;
    std::vector<SeenDevice> devices;
    uint8_t xinputMask = 0;   // bit n = XInput slot n has a controller
    std::vector<std::string> displays; // "\\.\DISPLAY1  2560x1440  on <adapter>"
    std::vector<SeenSocket> sockets;   // listening sockets owned by processes in this session

    void Write(Writer& w) const;
    bool Read(Reader& r);
    std::string Fingerprint() const; // encoding without the timestamp, to detect changes
};

} // namespace multiseat
