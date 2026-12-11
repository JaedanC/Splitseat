#include <multiseat/driver_report.h>

namespace multiseat {

void DriverReport::Write(Writer& w) const
{
    w.u8(vinputOk); w.u8(accessOk); w.u8(inputOk);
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
}

bool DriverReport::Read(Reader& r)
{
    vinputOk = r.u8() != 0; accessOk = r.u8() != 0; inputOk = r.u8() != 0;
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
    return r.good();
}

} // namespace multiseat
