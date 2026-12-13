#include <multiseat/snapshot.h>

namespace multiseat {

const char* SeenKindName(SeenKind k)
{
    switch (k) {
    case SeenKind::RawKeyboard:  return "Raw keyboard";
    case SeenKind::RawMouse:     return "Raw mouse";
    case SeenKind::RawHid:       return "Raw HID";
    case SeenKind::HidInterface: return "HID";
    case SeenKind::AudioRender:  return "Speaker";
    case SeenKind::AudioCapture: return "Microphone";
    default:                     return "?";
    }
}

void Snapshot::Write(Writer& w) const
{
    w.u32(sessionId);
    w.str(user);
    w.str(agentBuild);
    w.u64(timeUnixMs);
    w.u32((uint32_t)devices.size());
    for (auto& d : devices) {
        w.u8((uint8_t)d.kind);
        w.str(d.instanceId);
        w.str(d.name);
        w.u8(d.openable ? 1 : 0);
        w.u32(d.openError);
    }
    w.u8(xinputMask);
    w.u32((uint32_t)displays.size());
    for (auto& s : displays) w.str(s);
    w.u32((uint32_t)sockets.size());
    for (auto& s : sockets) {
        w.u8(s.tcp ? 1 : 0);
        w.str(s.localIp);
        w.u16(s.port);
        w.str(s.process);
    }
}

bool Snapshot::Read(Reader& r)
{
    sessionId = r.u32();
    user = r.str();
    agentBuild = r.str();
    timeUnixMs = r.u64();
    devices.resize(r.count());
    for (auto& d : devices) {
        d.kind = (SeenKind)r.u8();
        d.instanceId = r.str();
        d.name = r.str();
        d.openable = r.u8() != 0;
        d.openError = r.u32();
    }
    xinputMask = r.u8();
    displays.resize(r.count());
    for (auto& s : displays) s = r.str();
    sockets.resize(r.count());
    for (auto& s : sockets) {
        s.tcp = r.u8() != 0;
        s.localIp = r.str();
        s.port = r.u16();
        s.process = r.str();
    }
    return r.good();
}

std::string Snapshot::Fingerprint() const
{
    Snapshot copy = *this;
    copy.timeUnixMs = 0;
    Writer w(MsgType::AgentReport);
    copy.Write(w);
    return w.data();
}

} // namespace multiseat
