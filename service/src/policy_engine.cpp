#include "policy_engine.h"

#include <multiseat/log.h>
#include <multiseat/strings.h>
#include <probes.h>

#include <cstdlib>
#include <map>
#include <set>

using namespace multiseat;

namespace {

const char* kModeNames[] = { "Exclusive", "Broadcast", "KVM", "Split keys", "Split-screen", "Mix", "Fan-out", "Passthrough" };

bool StartsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

// The VHF node of a Multiseat virtual device: VHF\HID_DEVICE_SYSTEM_VHF\...&KBD91
std::string VirtualTag(const std::string& instanceId)
{
    if (!StartsWith(instanceId, "VHF\\")) return {};
    const size_t amp = instanceId.find_last_of('&');
    return amp == std::string::npos ? std::string() : instanceId.substr(amp + 1);
}

bool IsSeatVirtualTag(const std::string& tag)
{
    if (tag.size() != 5 || (!StartsWith(tag, "KBD") && !StartsWith(tag, "MOU"))) return false;
    const int index = atoi(tag.c_str() + 3);
    return index >= (int)PolicyEngine::kSeatDeviceIndexBase && index < (int)PolicyEngine::kSeatDeviceIndexBase + kMaxSeats;
}

void Subtree(const DeviceTree& tree, int idx, std::vector<int>& out)
{
    out.push_back(idx);
    for (int c : tree.nodes[idx].children) Subtree(tree, c, out);
}

// The keyboard or mouse collection under a node (the stack the input filter attaches to).
int FindCollection(const DeviceTree& tree, int idx, DeviceKind kind)
{
    std::vector<int> nodes;
    Subtree(tree, idx, nodes);
    for (int n : nodes)
        if (tree.nodes[n].kind == kind) return n;
    return -1;
}

std::string WideToUtf8Upper(const WCHAR* w) { return ToUpper(Utf8(w)); }

} // namespace

PolicyEngine::PolicyEngine(ReportCallback onReportChanged)
    : onReportChanged_(std::move(onReportChanged)),
      wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
      stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
}

PolicyEngine::~PolicyEngine()
{
    Stop();
    CloseHandle(wake_);
    CloseHandle(stop_);
}

void PolicyEngine::Start(const Config& config, uint64_t revision)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        config_ = config;
        revision_ = revision;
    }
    ResetEvent(stop_);
    thread_ = std::thread(&PolicyEngine::Run, this);
}

void PolicyEngine::SetConfig(const Config& config, uint64_t revision)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        config_ = config;
        revision_ = revision;
    }
    SetEvent(wake_);
}

DriverReport PolicyEngine::Report() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return report_;
}

void PolicyEngine::Stop()
{
    if (!thread_.joinable()) return;
    SetEvent(stop_);
    thread_.join();
    ResetDrivers();
}

void PolicyEngine::Run()
{
    Log("Policy engine started");
    for (;;) {
        ApplyOnce();
        HANDLE waits[2] = { stop_, wake_ };
        if (WaitForMultipleObjects(2, waits, FALSE, 3000) == WAIT_OBJECT_0) break;
    }
}

// Clean disable: everything back to pass-through, seat virtual devices removed.
void PolicyEngine::ResetDrivers()
{
    if (input_.Open()) input_.ClearRoute("");
    if (access_.Open()) access_.ClearPolicy("");
    if (vinput_.IsOpen() || vinput_.Open() == VInputState::Ready) {
        std::vector<MSVI_DEVICE_INFO> devices;
        if (vinput_.List(devices))
            for (auto& d : devices)
                if (d.Index >= kSeatDeviceIndexBase && d.Index < kSeatDeviceIndexBase + kMaxSeats) vinput_.Destroy(d.Id);
    }
    Log("Policy engine stopped: routes and policies cleared, seat virtual devices removed");
}

void PolicyEngine::ApplyOnce()
{
    Config cfg;
    uint64_t revision;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cfg = config_;
        revision = revision_;
    }
    DriverReport rep;
    rep.configRevision = revision;
    auto seatEnabled = [&](int s) { return s >= 0 && s < cfg.seatCount && cfg.seats[s].enabled; };

    // ------------------------------------------------ 1. seat virtual devices
    rep.vinputOk = vinput_.IsOpen() || vinput_.Open() == VInputState::Ready;
    std::vector<MSVI_DEVICE_INFO> vdevs;
    if (rep.vinputOk && !vinput_.List(vdevs)) { vinput_.Close(); rep.vinputOk = false; }
    if (!rep.vinputOk) {
        rep.vinputError = vinput_.LastError();
    } else {
        bool created = false;
        for (int s = 0; s < kMaxSeats; ++s) {
            for (ULONG kind : { (ULONG)MSVI_KIND_KEYBOARD, (ULONG)MSVI_KIND_MOUSE }) {
                const ULONG index = kSeatDeviceIndexBase + s;
                const MSVI_DEVICE_INFO* existing = nullptr;
                for (auto& d : vdevs)
                    if (d.Kind == kind && d.Index == index) existing = &d;
                if (seatEnabled(s) && !existing) {
                    if (vinput_.Create(kind, index)) {
                        created = true;
                        Log("Created seat %d virtual %s", s + 1, kind == MSVI_KIND_KEYBOARD ? "keyboard" : "mouse");
                    } else {
                        rep.notes.push_back("Seat " + std::to_string(s + 1) + ": cannot create its virtual device: " + vinput_.LastError());
                    }
                } else if (!seatEnabled(s) && existing) {
                    vinput_.Destroy(existing->Id);
                    Log("Removed seat %d virtual %s", s + 1, kind == MSVI_KIND_KEYBOARD ? "keyboard" : "mouse");
                }
            }
        }
        if (created) Sleep(1500); // let PnP start the new HID devices (and the filters attach)
    }

    // ------------------------------------------------ 2. what is present, who is signed in
    const DeviceTree tree = EnumerateDevices();
    const std::vector<SessionInfo> sessions = EnumerateSessions();
    int seatSession[kMaxSeats];
    for (int s = 0; s < kMaxSeats; ++s) {
        seatSession[s] = -1;
        const std::string& account = cfg.seats[s].account;
        if (!seatEnabled(s) || account.empty()) continue;
        for (auto& si : sessions)
            if (!si.user.empty() && (EqualsI(si.user, account) || EndsWithI(si.user, "\\" + account))) seatSession[s] = (int)si.id;
    }
    // Session 0 is where Windows services run (e.g. ShellHWDetection opens HID
    // devices); it is never a seat, so it is always allowed. Isolation is between
    // seats' interactive sessions.
    auto seatMask = [&](int s) -> uint64_t {
        return 1ull | (seatSession[s] > 0 && seatSession[s] < 64 ? 1ull << seatSession[s] : 0);
    };

    // Desired driver state.
    std::map<std::string, std::pair<ULONG, std::string>> routes; // collection -> (mode, target)
    std::map<std::string, uint64_t> policies;                    // instance -> allowed sessions
    std::map<std::string, std::pair<std::string, int>> owners;   // instance -> (config key, seat)
    std::map<std::string, std::string> labels;
    std::set<std::string> seatVirtual;

    int seatCollection[kMaxSeats][2]; // [seat][0 keyboard, 1 mouse] -> node
    for (int s = 0; s < kMaxSeats; ++s) {
        seatCollection[s][0] = seatCollection[s][1] = -1;
        if (!seatEnabled(s)) continue;
        SeatVirtualDevices sv;
        sv.seat = (uint8_t)s;
        sv.session = seatSession[s];
        for (size_t i = 0; i < tree.nodes.size(); ++i) {
            const std::string tag = VirtualTag(tree.nodes[i].instanceId);
            if (!IsSeatVirtualTag(tag) || atoi(tag.c_str() + 3) != (int)kSeatDeviceIndexBase + s) continue;
            const bool keyboard = StartsWith(tag, "KBD");
            const int coll = FindCollection(tree, (int)i, keyboard ? DeviceKind::Keyboard : DeviceKind::Mouse);
            seatCollection[s][keyboard ? 0 : 1] = coll;
            (keyboard ? sv.keyboardInstance : sv.mouseInstance) = coll >= 0 ? tree.nodes[coll].instanceId : "";
            std::vector<int> nodes;
            Subtree(tree, (int)i, nodes);
            for (int n : nodes) {
                const std::string& id = tree.nodes[n].instanceId;
                policies[id] = seatMask(s) | MSAC_POLICY_INCLUDE_KERNEL; // the console's win32k must not claim it
                owners[id] = { "", s };
                labels[id] = "Seat " + std::to_string(s + 1) + " virtual " + (keyboard ? "keyboard" : "mouse");
                seatVirtual.insert(id);
            }
        }
        if (sv.keyboardInstance.empty() || sv.mouseInstance.empty())
            rep.notes.push_back("Seat " + std::to_string(s + 1) + ": virtual keyboard/mouse not present yet");
        if (seatSession[s] < 0)
            rep.notes.push_back("Seat " + std::to_string(s + 1) + ": nobody is signed in as '" + cfg.seats[s].account +
                                "', so no user session can open its devices");
        rep.seats.push_back(sv);
    }

    // ------------------------------------------------ 3. assigned devices
    const DWORD consoleSession = WTSGetActiveConsoleSessionId();
    std::set<int> heldBack; // seats whose input is dropped because they are not on the console
    for (auto& [id, seat] : cfg.assigned) {
        const int idx = tree.Find(id);
        auto rec = cfg.records.find(id);
        const std::string name = rec != cfg.records.end() && !rec->second.name.empty() ? rec->second.name : id;
        if (idx < 0) continue; // offline: nothing to route
        if (IsSeatVirtualTag(VirtualTag(id))) {
            rep.notes.push_back(name + ": a seat's own virtual device cannot be assigned; ignored");
            continue;
        }
        const bool enabled = seatEnabled(seat);
        const auto pol = cfg.policy.find(id);
        const SharingMode mode = pol != cfg.policy.end() ? pol->second.mode : SharingMode::Exclusive;
        if (mode != SharingMode::Exclusive && mode != SharingMode::Passthrough)
            rep.notes.push_back(name + ": " + kModeNames[(int)mode] + " is not implemented yet; treated as Exclusive");
        std::vector<int> nodes;
        Subtree(tree, idx, nodes);
        for (int n : nodes) {
            const DeviceNode& node = tree.nodes[n];
            owners[node.instanceId] = { id, seat };
            labels[node.instanceId] = name;
            policies[node.instanceId] = enabled ? seatMask(seat) : 1ull; // disabled seat: services only
            const bool keyboard = node.kind == DeviceKind::Keyboard, mouse = node.kind == DeviceKind::Mouse;
            if (!keyboard && !mouse) continue;
            if (!enabled) {
                routes[node.instanceId] = { MSIN_MODE_DROP, "" }; // assigned to a disabled seat: nobody gets it
            } else if (seatSession[seat] < 0 || (DWORD)seatSession[seat] != consoleSession) {
                // Windows delivers keyboard/mouse input to the console session only, so routing this
                // seat's input anywhere would hand it to whoever is on the console. Fail closed until
                // per-session input delivery exists (design: session creation milestone).
                routes[node.instanceId] = { MSIN_MODE_DROP, "" };
                heldBack.insert(seat);
            } else if (mode == SharingMode::Passthrough) {
                // the seat gets the real device: no redirect, access restricted only
            } else {
                const int target = seatCollection[seat][keyboard ? 0 : 1];
                if (target >= 0) routes[node.instanceId] = { MSIN_MODE_REDIRECT, tree.nodes[target].instanceId };
                else {
                    routes[node.instanceId] = { MSIN_MODE_DROP, "" };
                    rep.notes.push_back(name + ": seat " + std::to_string(seat + 1) + " has no virtual " +
                                        (keyboard ? "keyboard" : "mouse") + " yet; input dropped");
                }
            }
        }
    }

    for (int s : heldBack)
        rep.notes.push_back("Seat " + std::to_string(s + 1) + " is not the console session (" + std::to_string(consoleSession) +
                            "): its keyboard/mouse input is held back, since Windows would deliver it to the console. "
                            "Per-session input delivery is not implemented yet.");

    // ------------------------------------------------ 4. push differences to the filters
    rep.inputOk = input_.Open();
    std::unique_ptr<MSIN_STATUS> in = rep.inputOk ? input_.Query() : nullptr;
    if (rep.inputOk && !in) rep.inputOk = false;
    if (!rep.inputOk) rep.inputError = input_.LastError();
    if (in) {
        std::set<std::string> attached;
        for (ULONG i = 0; i < in->DeviceCount; ++i) attached.insert(WideToUtf8Upper(in->Devices[i].InstanceId));
        std::map<std::string, std::pair<ULONG, std::string>> current;
        for (ULONG i = 0; i < in->RouteCount; ++i)
            current[WideToUtf8Upper(in->Routes[i].InstanceId)] = { in->Routes[i].Mode, WideToUtf8Upper(in->Routes[i].TargetInstanceId) };
        for (auto& [inst, r] : routes) {
            if (!attached.count(inst)) continue;
            auto c = current.find(inst);
            if (c != current.end() && c->second == r) continue;
            if (input_.SetRoute(inst, r.first, r.second))
                Log("Route %s -> %s %s", inst.c_str(), r.first == MSIN_MODE_DROP ? "drop" : "redirect", r.second.c_str());
        }
        for (auto& [inst, r] : current)
            if (!routes.count(inst) && input_.ClearRoute(inst)) Log("Route %s cleared", inst.c_str());
        in = input_.Query(); // counters after the changes
    }

    rep.accessOk = access_.Open();
    std::unique_ptr<MSAC_STATUS> ac = rep.accessOk ? access_.Query() : nullptr;
    if (rep.accessOk && !ac) rep.accessOk = false;
    if (!rep.accessOk) rep.accessError = access_.LastError();
    if (ac) {
        std::set<std::string> attached;
        for (ULONG i = 0; i < ac->DeviceCount; ++i) attached.insert(WideToUtf8Upper(ac->Devices[i].InstanceId));
        std::map<std::string, uint64_t> current;
        for (ULONG i = 0; i < ac->PolicyCount; ++i) current[WideToUtf8Upper(ac->Policies[i].InstanceId)] = ac->Policies[i].AllowedSessions;
        for (auto& [inst, mask] : policies) {
            if (!attached.count(inst)) continue;
            auto c = current.find(inst);
            if (c != current.end() && c->second == mask) continue;
            if (access_.SetPolicy(inst, mask)) Log("Policy %s -> sessions mask 0x%llx", inst.c_str(), (unsigned long long)mask);
        }
        for (auto& [inst, mask] : current)
            if (!policies.count(inst) && access_.ClearPolicy(inst)) Log("Policy %s cleared", inst.c_str());
        ac = access_.Query();
    }

    // ------------------------------------------------ 5. report
    std::map<std::string, FilteredDevice> devices;
    auto entry = [&](const std::string& inst) -> FilteredDevice& {
        FilteredDevice& d = devices[inst];
        if (d.instanceId.empty()) {
            d.instanceId = inst;
            if (auto o = owners.find(inst); o != owners.end()) { d.ownerId = o->second.first; d.seat = (int8_t)o->second.second; }
            if (auto l = labels.find(inst); l != labels.end()) d.label = l->second;
            else if (int idx = tree.Find(inst); idx >= 0) d.label = tree.nodes[idx].name;
            d.seatVirtual = seatVirtual.count(inst) > 0;
        }
        return d;
    };
    if (in)
        for (ULONG i = 0; i < in->DeviceCount; ++i) {
            const auto& s = in->Devices[i];
            FilteredDevice& d = entry(WideToUtf8Upper(s.InstanceId));
            d.inputFiltered = true;
            d.kind = (uint8_t)s.Kind;
            d.routeMode = (uint8_t)s.Mode;
            d.routeTarget = WideToUtf8Upper(s.TargetInstanceId);
            d.packets = s.Packets; d.passed = s.Passed; d.dropped = s.Dropped; d.redirected = s.Redirected; d.redirectFailed = s.RedirectFailed;
        }
    if (ac)
        for (ULONG i = 0; i < ac->DeviceCount; ++i) {
            const auto& s = ac->Devices[i];
            FilteredDevice& d = entry(WideToUtf8Upper(s.InstanceId));
            d.accessFiltered = true;
            d.hasPolicy = s.HasPolicy != 0;
            d.allowedSessions = s.AllowedSessions;
            d.opensAllowed = s.Allowed;
            d.opensDenied = s.Denied;
        }
    for (auto& [inst, d] : devices) rep.devices.push_back(d);

    Writer w(MsgType::DriverStatus);
    rep.Write(w);
    bool changed;
    {
        std::lock_guard<std::mutex> lock(mu_);
        changed = w.data() != reportFingerprint_;
        reportFingerprint_ = w.data();
        report_ = rep;
    }
    if (changed && onReportChanged_) onReportChanged_(rep);
}
