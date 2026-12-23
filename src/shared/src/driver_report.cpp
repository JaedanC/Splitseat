#include <multiseat/driver_report.h>

namespace multiseat {

void DriverReport::Write(Writer& w) const
{
    w.u8(vinputOk); w.u8(accessOk); w.u8(inputOk); w.u8(accessSeatBits);
    w.str(vinputError); w.str(accessError); w.str(inputError);
    w.u64(configRevision);
    w.u32((uint32_t)seats.size());
    for (auto& s : seats) {
        w.u8(s.seat);
        w.u32((uint32_t)s.session);
        w.str(s.keyboardInstance);
        w.str(s.mouseInstance);
    }
    w.u32((uint32_t)devices.size());
    for (auto& d : devices) {
        w.str(d.instanceId); w.str(d.ownerId); w.str(d.label);
        w.u8(d.kind); w.u8((uint8_t)d.seat); w.u8(d.seatVirtual);
        w.u8(d.inputFiltered); w.u8(d.routeMode); w.str(d.routeTarget);
        w.u32(d.packets); w.u32(d.passed); w.u32(d.dropped); w.u32(d.redirected); w.u32(d.redirectFailed);
        w.u8(d.accessFiltered); w.u8(d.hasPolicy); w.u64(d.allowedSessions);
        w.u32(d.opensAllowed); w.u32(d.opensDenied);
    }
    w.u32((uint32_t)notes.size());
    for (auto& n : notes) w.str(n);
    w.u8(steamState);
    w.u32((uint32_t)steamSessions.size());
    for (int32_t s : steamSessions) w.u32((uint32_t)s);
    w.str(steamOwner);
    w.str(steamError);
    w.u32((uint32_t)seatAudio.size());
    for (auto& a : seatAudio) {
        w.u8(a.seat); w.u32(a.session);
        w.str(a.output); w.str(a.state); w.str(a.format); w.str(a.error);
        w.u64(a.blocks); w.u32(a.droppedMs); w.u32(a.queuedMs);
    }
    w.u32((uint32_t)seatOutputs.size());
    for (auto& o : seatOutputs) { w.u8(o.seat); w.str(o.name); }
    w.u32((uint32_t)seatsWithoutSound.size());
    for (uint8_t s : seatsWithoutSound) w.u8(s);
    w.u32((uint32_t)audioBlockers.size());
    for (auto& b : audioBlockers) w.str(b);
    w.u32((uint32_t)gamepads.size());
    for (auto& g : gamepads) { w.str(g.instanceId); w.u8((uint8_t)g.seat); w.u8(g.player); w.str(g.error); w.u8(g.needsReconnect ? 1 : 0); }
    w.u32((uint32_t)seatNet.size());
    for (auto& n : seatNet) {
        w.u8(n.seat); w.u8(n.state); w.str(n.address); w.str(n.adapter); w.str(n.detail); w.u8(n.added ? 1 : 0);
        w.u32(n.binds); w.u32(n.connects); w.u32(n.errors);
    }
    w.str(netError);
    w.u8(inputVersion);
}

bool DriverReport::Read(Reader& r)
{
    vinputOk = r.u8() != 0; accessOk = r.u8() != 0; inputOk = r.u8() != 0; accessSeatBits = r.u8() != 0;
    vinputError = r.str(); accessError = r.str(); inputError = r.str();
    configRevision = r.u64();
    seats.resize(r.count(64));
    for (auto& s : seats) {
        s.seat = r.u8();
        s.session = (int32_t)r.u32();
        s.keyboardInstance = r.str();
        s.mouseInstance = r.str();
    }
    devices.resize(r.count(1024));
    for (auto& d : devices) {
        d.instanceId = r.str(); d.ownerId = r.str(); d.label = r.str();
        d.kind = r.u8(); d.seat = (int8_t)r.u8(); d.seatVirtual = r.u8() != 0;
        d.inputFiltered = r.u8() != 0; d.routeMode = r.u8(); d.routeTarget = r.str();
        d.packets = r.u32(); d.passed = r.u32(); d.dropped = r.u32(); d.redirected = r.u32(); d.redirectFailed = r.u32();
        d.accessFiltered = r.u8() != 0; d.hasPolicy = r.u8() != 0; d.allowedSessions = r.u64();
        d.opensAllowed = r.u32(); d.opensDenied = r.u32();
    }
    notes.resize(r.count(256));
    for (auto& n : notes) n = r.str();
    steamState = r.u8();
    steamSessions.resize(r.count(64));
    for (auto& s : steamSessions) s = (int32_t)r.u32();
    steamOwner = r.str();
    steamError = r.str();
    seatAudio.resize(r.count(64));
    for (auto& a : seatAudio) {
        a.seat = r.u8(); a.session = r.u32();
        a.output = r.str(); a.state = r.str(); a.format = r.str(); a.error = r.str();
        a.blocks = r.u64(); a.droppedMs = r.u32(); a.queuedMs = r.u32();
    }
    seatOutputs.resize(r.count(4096));
    for (auto& o : seatOutputs) { o.seat = r.u8(); o.name = r.str(); }
    seatsWithoutSound.resize(r.count(256));
    for (auto& s : seatsWithoutSound) s = r.u8();
    audioBlockers.resize(r.count(64));
    for (auto& b : audioBlockers) b = r.str();
    if (!r.atEnd()) { // older services send no controllers
        gamepads.resize(r.count(64));
        for (auto& g : gamepads) { g.instanceId = r.str(); g.seat = (int8_t)r.u8(); g.player = r.u8(); g.error = r.str(); g.needsReconnect = r.u8() != 0; }
    }
    if (!r.atEnd()) { // older services have no seat network addresses
        seatNet.resize(r.count(16));
        for (auto& n : seatNet) {
            n.seat = r.u8(); n.state = r.u8(); n.address = r.str(); n.adapter = r.str(); n.detail = r.str(); n.added = r.u8() != 0;
            n.binds = r.u32(); n.connects = r.u32(); n.errors = r.u32();
        }
        netError = r.str();
    }
    if (!r.atEnd()) inputVersion = r.u8(); // older services: unknown
    return r.good();
}

} // namespace multiseat
