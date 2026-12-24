#include "policy_engine.h"
#include "gamepads.h"

#include <initguid.h> // DEVPKEY_Device_SessionId
#include <devpkey.h>
#include <cfgmgr32.h>
#include <setupapi.h>

#include <multiseat/attach_list.h>

#include <multiseat/log.h>
#include <multiseat/strings.h>
#include <probes.h>

#include <algorithm>
#include <array>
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

// Services that accept session-change notifications (SERVICE_ACCEPT_SESSIONCHANGE) but do not
// answer an INTERROGATE within 'waitMs': Windows hands those notifications to services in turn,
// so such a service holds them up for others, Remote Desktop's redirector (UmRdpService) among
// them, which then never opens a seat's sound channel. Seen: NVIDIA FrameView SDK service (FvSvc).
// "Display name (service name)". Threads stuck in ControlService are left to SCM's own timeout.
std::vector<std::string> HungSessionChangeServices(DWORD waitMs)
{
    std::vector<std::string> hung;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE | SC_MANAGER_CONNECT);
    if (!scm) return hung;
    DWORD need = 0, count = 0, resume = 0;
    EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE, nullptr, 0, &need, &count, &resume, nullptr);
    std::vector<BYTE> buf(need + 4096);
    resume = 0;
    if (!EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32, SERVICE_ACTIVE, buf.data(), (DWORD)buf.size(), &need, &count, &resume, nullptr)) {
        CloseServiceHandle(scm);
        return hung;
    }
    struct Probe {
        std::string label;
        std::atomic<bool> done{ false };
    };
    std::vector<std::shared_ptr<Probe>> probes;
    const auto* list = reinterpret_cast<const ENUM_SERVICE_STATUS_PROCESSW*>(buf.data());
    for (DWORD i = 0; i < count; ++i) {
        if (!(list[i].ServiceStatusProcess.dwControlsAccepted & SERVICE_ACCEPT_SESSIONCHANGE)) continue;
        auto p = std::make_shared<Probe>();
        p->label = Utf8(std::wstring(list[i].lpDisplayName)) + " (" + Utf8(std::wstring(list[i].lpServiceName)) + ")";
        probes.push_back(p);
        std::thread([p, name = std::wstring(list[i].lpServiceName)] {
            if (SC_HANDLE scm2 = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)) {
                if (SC_HANDLE svc = OpenServiceW(scm2, name.c_str(), SERVICE_INTERROGATE)) {
                    SERVICE_STATUS st{};
                    ControlService(svc, SERVICE_CONTROL_INTERROGATE, &st);
                    CloseServiceHandle(svc);
                }
                CloseServiceHandle(scm2);
            }
            p->done = true;
        }).detach();
    }
    CloseServiceHandle(scm);
    const ULONGLONG end = GetTickCount64() + waitMs;
    while (GetTickCount64() < end) {
        bool all = true;
        for (auto& p : probes) all &= p->done.load();
        if (all) break;
        Sleep(100);
    }
    for (auto& p : probes)
        if (!p->done) hung.push_back(p->label);
    return hung;
}

bool IsSeatVirtualTag(const std::string& tag)
{
    if ((tag.size() != 5 && tag.size() != 6) || (!StartsWith(tag, "KBD") && !StartsWith(tag, "MOU"))) return false; // KBD91..KBD123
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

// DEVPKEY_Device_SessionId of a present device, -1 if it has none.
int SessionTagOf(const std::string& instanceId)
{
    DEVINST dev = 0;
    const std::wstring id = Wide(instanceId);
    if (CM_Locate_DevNodeW(&dev, const_cast<DEVINSTID_W>(id.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) return -1;
    DEVPROPTYPE type = 0;
    ULONG value = 0, size = sizeof(value);
    if (CM_Get_DevNode_PropertyW(dev, &DEVPKEY_Device_SessionId, &type, (PBYTE)&value, &size, 0) != CR_SUCCESS || type != DEVPROP_TYPE_UINT32)
        return -1;
    return (int)value;
}

// ---- physical devices the filters attach to (shared/include/multiseat/attach_list.h)

const wchar_t* const kAttachKeys[] = {
    LR"(SYSTEM\CurrentControlSet\Services\MultiseatInput\Parameters)",
    LR"(SYSTEM\CurrentControlSet\Services\MultiseatAccess\Parameters)",
};

std::set<std::string> ReadAttachList()
{
    std::set<std::string> out;
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kAttachKeys[0], MS_ATTACH_LIST_VALUE, RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &bytes) != ERROR_SUCCESS)
        return out;
    std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 2, 0);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, kAttachKeys[0], MS_ATTACH_LIST_VALUE, RRF_RT_REG_MULTI_SZ, nullptr, buf.data(), &bytes) != ERROR_SUCCESS)
        return out;
    for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) out.insert(ToUpper(Utf8(p)));
    return out;
}

// Writes the list for both filters (only where the filter's service is installed).
bool WriteAttachList(const std::set<std::string>& ids)
{
    std::wstring multi;
    for (auto& id : ids) { multi += Wide(id); multi.push_back(L'\0'); }
    multi.push_back(L'\0');
    bool ok = true;
    for (const wchar_t* path : kAttachKeys) {
        std::wstring service = path;
        service.resize(service.rfind(L'\\'));
        HKEY probe = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, service.c_str(), 0, KEY_READ, &probe) != ERROR_SUCCESS) continue; // not installed
        RegCloseKey(probe);
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, path, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) { ok = false; continue; }
        ok &= RegSetValueExW(key, MS_ATTACH_LIST_VALUE, 0, REG_MULTI_SZ, (const BYTE*)multi.data(), (DWORD)(multi.size() * sizeof(wchar_t))) == ERROR_SUCCESS;
        RegCloseKey(key);
    }
    return ok;
}

// Restart a device and everything below it (like unplugging and replugging it), so its
// stacks are rebuilt and the filters decide again whether to attach. "" or what went wrong.
std::string RestartDevice(const std::string& instanceId)
{
    const std::wstring id = Wide(instanceId);
    HDEVINFO set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (set == INVALID_HANDLE_VALUE) return "SetupDiCreateDeviceInfoList failed";
    SP_DEVINFO_DATA info = { sizeof(info) };
    std::string error;
    if (!SetupDiOpenDeviceInfoW(set, id.c_str(), nullptr, 0, &info)) {
        error = "not present";
    } else {
        SP_PROPCHANGE_PARAMS pc = {};
        pc.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        pc.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        pc.StateChange = DICS_PROPCHANGE;
        pc.Scope = DICS_FLAG_GLOBAL;
        if (!SetupDiSetClassInstallParamsW(set, &info, &pc.ClassInstallHeader, sizeof(pc)) ||
            !SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &info)) {
            error = "restart failed (error " + std::to_string(GetLastError()) + ")";
        } else {
            SP_DEVINSTALL_PARAMS_W params = { sizeof(params) };
            if (SetupDiGetDeviceInstallParamsW(set, &info, &params) && (params.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART)))
                error = "Windows could not restart it now; unplug it and plug it back in";
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return error;
}

// ---- class filter registration, only while Multiseat is on
//
// The filters are listed in the Keyboard/Mouse/HIDClass UpperFilters only while Multiseat is
// on, so a normal boot never loads them (if they could not load, for example after Secure
// Boot was turned back on, a class filter would leave every keyboard and mouse dead).
// Devices pick up a change when their stack is rebuilt: Multiseat's virtual devices are
// created while on, assigned devices are restarted (SyncAttachList); the PC's other
// keyboards and mice are never restarted, so they keep their unfiltered stacks.

struct ClassFilter { const wchar_t* classGuid; const wchar_t* service; bool first; };
const ClassFilter kClassFilters[] = {
    { L"{4D36E96B-E325-11CE-BFC1-08002BE10318}", L"MultiseatInput", true },  // Keyboard: below kbdclass
    { L"{4D36E96F-E325-11CE-BFC1-08002BE10318}", L"MultiseatInput", true },  // Mouse: below mouclass
    { L"{4D36E96B-E325-11CE-BFC1-08002BE10318}", L"MultiseatAccess", false }, // above kbdclass
    { L"{4D36E96F-E325-11CE-BFC1-08002BE10318}", L"MultiseatAccess", false },
    { L"{745A17A0-74D3-11D0-B6FE-00A0C90F57DA}", L"MultiseatAccess", false }, // HIDClass
};

bool ServiceExists(const wchar_t* service)
{
    HKEY key = nullptr;
    const std::wstring path = std::wstring(LR"(SYSTEM\CurrentControlSet\Services\)") + service;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
    RegCloseKey(key);
    return true;
}

// Adds (where the filter's service is installed) or removes every Multiseat class filter.
void SetClassFilters(bool on)
{
    for (const ClassFilter& f : kClassFilters) {
        const std::wstring path = std::wstring(LR"(SYSTEM\CurrentControlSet\Control\Class\)") + f.classGuid;
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS) continue;
        std::vector<std::wstring> list;
        DWORD bytes = 0, type = 0;
        if (RegQueryValueExW(key, L"UpperFilters", nullptr, &type, nullptr, &bytes) == ERROR_SUCCESS && type == REG_MULTI_SZ) {
            std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 2, 0);
            if (RegQueryValueExW(key, L"UpperFilters", nullptr, nullptr, (BYTE*)buf.data(), &bytes) == ERROR_SUCCESS)
                for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) list.push_back(p);
        }
        std::vector<std::wstring> next;
        for (auto& s : list)
            if (_wcsicmp(s.c_str(), f.service) != 0) next.push_back(s);
        if (on && ServiceExists(f.service)) {
            if (f.first) next.insert(next.begin(), f.service);
            else next.push_back(f.service);
        }
        if (next != list) {
            std::wstring multi;
            for (auto& s : next) { multi += s; multi.push_back(L'\0'); }
            multi.push_back(L'\0');
            const LSTATUS st = next.empty() ? RegDeleteValueW(key, L"UpperFilters")
                                            : RegSetValueExW(key, L"UpperFilters", 0, REG_MULTI_SZ, (const BYTE*)multi.data(), (DWORD)(multi.size() * sizeof(wchar_t)));
            Log("%s %ls in UpperFilters of %ls%s", on ? "Listed" : "Removed", f.service, f.classGuid, st == ERROR_SUCCESS ? "" : " FAILED");
        }
        RegCloseKey(key);
    }
}

// The topmost nodes of 'changed' (a node whose parent is also changed is restarted with it).
std::vector<std::string> RestartRoots(const DeviceTree& tree, const std::set<std::string>& changed)
{
    std::vector<std::string> out;
    for (auto& id : changed) {
        const int idx = tree.Find(id);
        if (idx < 0) continue; // unplugged
        const int parent = tree.nodes[idx].parent;
        if (parent >= 0 && changed.count(tree.nodes[parent].instanceId)) continue;
        out.push_back(id);
    }
    return out;
}

// A wireless controller's physical device: its index in pad.ancestors (Bluetooth, or a USB device
// under another USB device that is not a hub, e.g. behind an Xbox Wireless Adapter), -1 = wired.
int WirelessDepth(const DeviceTree& tree, const gamepads::Pad& p)
{
    auto vidPid = [](const std::string& id) { const size_t v = id.find("VID_"); return v == std::string::npos ? std::string() : id.substr(v, 17); };
    auto bluetooth = [](const std::string& id) { return StartsWith(id, "BTHLE") || StartsWith(id, "BTHENUM\\"); };
    for (size_t k = 0; k < p.ancestors.size(); ++k) {
        const std::string& a = p.ancestors[k];
        if (bluetooth(a)) { // up to the outermost Bluetooth device (BTHLEDEVICE\... under BTHLE\DEV_...), not the radio
            while (k + 1 < p.ancestors.size() && bluetooth(p.ancestors[k + 1])) ++k;
            return (int)k;
        }
        if (StartsWith(a, "USB\\VID_") && k + 1 < p.ancestors.size()) {
            const std::string& parent = p.ancestors[k + 1];
            const int pi = tree.Find(parent);
            const bool hub = pi >= 0 && (tree.nodes[pi].kind == DeviceKind::Hub || tree.nodes[pi].kind == DeviceKind::RootHub);
            return StartsWith(parent, "USB\\VID_") && !hub && vidPid(parent) != vidPid(a) ? (int)k : -1;
        }
    }
    return -1;
}

// Wireless controllers' devices, which are never restarted (that disconnects them).
std::set<std::string> WirelessControllerIds(const DeviceTree& tree, const std::vector<gamepads::Pad>& pads)
{
    std::set<std::string> out;
    for (const gamepads::Pad& pad : pads)
        if (const int w = WirelessDepth(tree, pad); w >= 0) {
            out.insert(pad.hidInstance);
            for (int k = 0; k <= w; ++k) out.insert(pad.ancestors[k]);
        }
    return out;
}

// Bring the attach list to 'want'; restart the devices whose membership changed, except those in
// 'noRestart' (wireless controllers: restarting disconnects them).
void SyncAttachList(const DeviceTree& tree, const std::set<std::string>& want, std::vector<std::string>* notes,
                    const std::set<std::string>& noRestart)
{
    const std::set<std::string> have = ReadAttachList();
    if (have == want) return;
    std::set<std::string> changed;
    for (auto& id : want) if (!have.count(id)) changed.insert(id);
    for (auto& id : have) if (!want.count(id)) changed.insert(id);
    if (!WriteAttachList(want)) { Log("Cannot write the filters' attach list"); return; }
    for (auto& id : RestartRoots(tree, changed)) {
        if (noRestart.count(id)) continue;
        const std::string err = RestartDevice(id);
        const int idx = tree.Find(id);
        const std::string name = idx >= 0 && !tree.nodes[idx].name.empty() ? tree.nodes[idx].name : id;
        Log("Restarted %s (%s)%s%s", name.c_str(), id.c_str(), err.empty() ? "" : ": ", err.c_str());
        if (!err.empty() && notes) notes->push_back(name + ": " + err);
    }
}

} // namespace

PolicyEngine::PolicyEngine(ReportCallback onReportChanged)
    : onReportChanged_(std::move(onReportChanged)),
      wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
      stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
    for (int s = 0; s < kMaxSeats; ++s) {
        inputSession_[s] = -1;
        noSoundSession_[s] = -1;
    }
    steam_ = std::make_unique<SteamGuard>([this] { SetEvent(wake_); }); // report the change now
    audio_ = std::make_unique<SeatAudio>([this] { SetEvent(wake_); });
    net_ = std::make_unique<SeatNetwork>();
    own_ = std::make_unique<SeatCompartment>();
}

PolicyEngine::~PolicyEngine()
{
    Stop();
    steam_.reset();
    audio_.reset();
    net_.reset();
    own_.reset();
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
    poweredOff_.clear(); // the engine thread is not running yet
    padAttach_.clear();
    // A fresh start signs seats in at once: attempts from before (e.g. while the last Stop was
    // signing them out) must not hold them back for a minute.
    for (auto& t : lastStartAttempt_) t = 0;
    retrySoon_ = 0;
    padSession_.clear();
    TakeHotkeys(config);
    steam_->SetEnabled(config.steamPerSeat);
    SetClassFilters(true); // devices built from now on can get the filters (see SetClassFilters)
    ResetEvent(stop_);
    thread_ = std::thread(&PolicyEngine::Run, this);
    hotkeyThread_ = std::thread(&PolicyEngine::HotkeyLoop, this);
}

void PolicyEngine::SetConfig(const Config& config, uint64_t revision)
{
    {
        std::lock_guard<std::mutex> lock(mu_);
        config_ = config;
        revision_ = revision;
    }
    TakeHotkeys(config);
    if (thread_.joinable()) steam_->SetEnabled(config.steamPerSeat);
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
    steam_->SetEnabled(false); // Steam's event as Steam made it
    net_->Stop();              // seat addresses: rules, and the addresses Splitseat added
    bool keep;
    {
        std::lock_guard<std::mutex> lock(mu_);
        keep = config_.keepSignedIn;
    }
    own_->Stop(keep);          // Own network seats: leases released, compartments and adapters gone (kept signed-in seats stay)
    if (hotkeyThread_.joinable()) hotkeyThread_.join();
    bool focusChanged;
    {
        std::lock_guard<std::mutex> lock(focusMu_);
        const std::vector<int> idle = { kFocusAssigned, kFocusAllDesktop };
        focusChanged = focus_ != kFocusAssigned || focusSeats_ != idle || viewsHidden_;
        focus_ = kFocusAssigned;
        viewsHidden_ = false;
        baseRoutes_.clear();
        focusSeats_ = idle;
        for (int& t : deskTurn_) {
            if (t != 0) focusChanged = true;
            t = 0;
        }
        deskInputs_.clear();
        for (auto& c : consoleInputs_) c.clear();
        for (auto& c : allInputs_) c.clear();
        focusInput_.Close(); // see ResetDrivers
    }
    ResetDrivers();
    if (focusChanged && onFocus_) onFocus_();
}

std::vector<int> PolicyEngine::FocusSeats() const
{
    std::lock_guard<std::mutex> lock(focusMu_);
    return focusSeats_;
}

void PolicyEngine::TakeHotkeys(const Config& c)
{
    std::lock_guard<std::mutex> lock(focusMu_);
    ParseHotkey(c.hotkeyNext, hotkeys_[MSIN_HOTKEY_NEXT_SEAT]) || ParseHotkey(kDefaultHotkeyNext, hotkeys_[MSIN_HOTKEY_NEXT_SEAT]);
    ParseHotkey(c.hotkeyViews, hotkeys_[MSIN_HOTKEY_VIEWS]) || ParseHotkey(kDefaultHotkeyViews, hotkeys_[MSIN_HOTKEY_VIEWS]);
    ParseHotkey(c.hotkeyDesk, hotkeys_[MSIN_HOTKEY_DESK]) || ParseHotkey(kDefaultHotkeyDesk, hotkeys_[MSIN_HOTKEY_DESK]);
    hotkeysDirty_ = true;
}

std::map<std::string, std::pair<ULONG, std::string>> PolicyEngine::FullRoutesLocked() const
{
    const int f = focus_;
    if (f == kFocusAllDesktop) return {}; // no routes: every keyboard and mouse types into the Desktop
    if (f <= 0 || f >= kMaxSeats) { // kFocusAssigned: each to its own seat, a shared desk's to the seat whose turn it is
        auto routes = baseRoutes_;
        for (size_t d = 0; d < deskInputs_.size() && d < deskTurn_.size(); ++d) {
            const int t = deskTurn_[d];
            if (t <= 0 || t >= kMaxSeats) continue; // the Desktop's turn: no route
            for (int k = 0; k < 2; ++k)
                for (auto& id : deskInputs_[d][k])
                    routes[id] = focusTarget_[t][k].empty() ? std::make_pair((ULONG)MSIN_MODE_DROP, std::string())
                                                            : std::make_pair((ULONG)MSIN_MODE_REDIRECT, focusTarget_[t][k]);
        }
        return routes;
    }
    // Every keyboard and mouse to seat f, its own and the other seats' too.
    std::map<std::string, std::pair<ULONG, std::string>> routes;
    for (int k = 0; k < 2; ++k)
        for (auto& id : allInputs_[k])
            routes[id] = focusTarget_[f][k].empty() ? std::make_pair((ULONG)MSIN_MODE_DROP, std::string())
                                                    : std::make_pair((ULONG)MSIN_MODE_REDIRECT, focusTarget_[f][k]);
    return routes;
}

PolicyEngine::CopySet PolicyEngine::FullCopiesLocked() const
{
    const int f = focus_;
    if (f == kFocusAllDesktop || (f > 0 && f < kMaxSeats)) return {}; // all to one seat: no Broadcast
    // A shared desk's device is assigned to no seat, so it has no copies to leave out.
    return baseCopies_;
}

// Makes the filter's routes exactly 'want' and its copies exactly 'copies' (devices it is not
// attached to are skipped).
bool PolicyEngine::PushRoutesLocked(InputClient& client, const std::map<std::string, std::pair<ULONG, std::string>>& want,
                                    const CopySet& copies, bool log)
{
    std::unique_ptr<MSIN_STATUS> st = client.Query();
    if (!st) return false;
    std::set<std::string> attached;
    for (ULONG i = 0; i < st->DeviceCount; ++i) attached.insert(WideToUtf8Upper(st->Devices[i].InstanceId));
    std::map<std::string, std::pair<ULONG, std::string>> current;
    CopySet currentCopies;
    for (ULONG i = 0; i < st->RouteCount && i < MSIN_MAX_ROUTES; ++i) {
        const std::string inst = WideToUtf8Upper(st->Routes[i].InstanceId), target = WideToUtf8Upper(st->Routes[i].TargetInstanceId);
        if (st->Routes[i].Mode == MSIN_MODE_COPY) currentCopies.insert({ inst, target });
        else current[inst] = { st->Routes[i].Mode, target };
    }
    for (auto& [inst, r] : want) {
        if (!attached.count(inst)) continue;
        auto c = current.find(inst);
        if (c != current.end() && c->second == r) continue;
        if (client.SetRoute(inst, r.first, r.second) && log)
            Log("Route %s -> %s %s", inst.c_str(), r.first == MSIN_MODE_DROP ? "drop" : "redirect", r.second.c_str());
    }
    for (auto& [inst, r] : current)
        if (!want.count(inst) && client.ClearRoute(inst) && log) Log("Route %s cleared", inst.c_str());
    if (!copies.empty() || !currentCopies.empty()) {
        if (client.Version() < 2) return true; // an older driver: no copies (the device panel says so)
        for (auto& c : copies)
            if (attached.count(c.first) && !currentCopies.count(c) && client.SetCopy(c.first, c.second) && log)
                Log("Route %s -> also %s", c.first.c_str(), c.second.c_str());
        for (auto& c : currentCopies)
            if (!copies.count(c) && client.ClearCopy(c.first, c.second) && log) Log("Route %s: copy to %s cleared", c.first.c_str(), c.second.c_str());
    }
    return true;
}

// A controller works in its own seat whatever the keyboard/mouse focus (the user's choice,
// 2026-12-23: moving controllers with the KVM focus was dropped). Kept as one place to decide.
uint64_t PolicyEngine::PadMaskLocked(const PadAccess& p) const
{
    return p.active;
}

void PolicyEngine::PushPadPoliciesLocked(AccessClient& client)
{
    if (padAccess_.empty() || (!client.IsOpen() && !client.Open())) return;
    for (const auto& [inst, p] : padAccess_) client.SetPolicy(inst, PadMaskLocked(p)); // unchanged ones: the filter ignores them
}

std::string PolicyEngine::SetFocus(int seat)
{
    {
        std::lock_guard<std::mutex> lock(focusMu_);
        if (seat < 0 || seat == kFocusNext) {
            const auto cur = std::find(focusSeats_.begin(), focusSeats_.end(), focus_.load());
            const size_t i = cur == focusSeats_.end() ? 0 : (size_t)(cur - focusSeats_.begin());
            seat = focusSeats_[(i + 1) % focusSeats_.size()];
        }
        if (std::find(focusSeats_.begin(), focusSeats_.end(), seat) == focusSeats_.end())
            return SeatLabel(seat) + " cannot take the keyboards and mice: it has no session started by Splitseat";
        if (seat == focus_) return {};
        focus_ = seat;
        // While the screens are hidden everything stays with the Desktop; the focus applies when
        // they are shown again.
        if (!viewsHidden_) {
            if (!focusInput_.IsOpen() && !focusInput_.Open()) return "input filter: " + focusInput_.LastError();
            PushRoutesLocked(focusInput_, FullRoutesLocked(), FullCopiesLocked(), false);
        }
    }
    Log("Keyboards and mice: %s", seat == kFocusAssigned    ? "each to the seat it is assigned to"
                                  : seat == kFocusAllDesktop ? "all to the Desktop"
                                                             : ("all to " + SeatLabel(seat)).c_str());
    SetEvent(wake_); // a shared desk's sound device follows the focus too (DeskTurns, the next pass)
    if (onFocus_) onFocus_();
    return {};
}

int PolicyEngine::NextDeskSeatLocked(int desk) const
{
    // The next of the desk's seats after the current one that can take input (the Desktop always can).
    const uint64_t seats = deskSeats_[desk];
    const int cur = desk < (int)deskTurn_.size() ? deskTurn_[desk] : 0;
    for (int k = 1; k <= kMaxSeats; ++k) {
        const int s = (cur + k) % kMaxSeats;
        if (!((seats >> s) & 1)) continue;
        if (s == 0 || std::find(focusSeats_.begin(), focusSeats_.end(), s) != focusSeats_.end()) return s;
    }
    return -1;
}

std::string PolicyEngine::SetDeskSeat(int desk, int seat)
{
    {
        std::lock_guard<std::mutex> lock(focusMu_);
        if (desk < 0 || desk >= (int)deskSeats_.size()) return "no such shared desk";
        if (seat < 0) {
            seat = NextDeskSeatLocked(desk);
            if (seat < 0) return "none of this desk's seats can take it now";
        }
        if (seat >= kMaxSeats || !((deskSeats_[desk] >> seat) & 1)) return SeatLabel(seat) + " is not one of this desk's seats";
        if (seat != 0 && std::find(focusSeats_.begin(), focusSeats_.end(), seat) == focusSeats_.end())
            return SeatLabel(seat) + " cannot take the desk: it has no session started by Splitseat";
        if ((int)deskTurn_.size() <= desk) deskTurn_.resize(desk + 1, 0);
        if (deskTurn_[desk] == seat) return {};
        deskTurn_[desk] = seat;
        if (!viewsHidden_) {
            if (!focusInput_.IsOpen() && !focusInput_.Open()) return "input filter: " + focusInput_.LastError();
            PushRoutesLocked(focusInput_, FullRoutesLocked(), FullCopiesLocked(), false);
        }
    }
    Log("Shared desk %d: %s's turn", desk + 1, SeatLabel(seat).c_str());
    SetEvent(wake_); // its sound device follows (the next pass)
    if (onFocus_) onFocus_();
    return {};
}

std::vector<int> PolicyEngine::DeskTurns() const
{
    // While every keyboard and mouse goes to one seat (Ctrl+Alt+PageDown), a desk that seat (or the
    // Desktop) takes turns at shows it, plays its sound and types into it too (its devices follow
    // the focus like every other); back to "each to its own seat", the desk's own turn is back.
    std::lock_guard<std::mutex> lock(focusMu_);
    std::vector<int> turns = deskTurn_;
    const int cur = focus_, f = cur == kFocusAllDesktop ? 0 : cur > 0 && cur < kMaxSeats ? cur : -1;
    if (f >= 0 && !viewsHidden_)
        for (size_t d = 0; d < turns.size() && d < deskSeats_.size(); ++d)
            if ((deskSeats_[d] >> f) & 1) turns[d] = f;
    return turns;
}

void PolicyEngine::SetViewsHidden(int hidden)
{
    {
        std::lock_guard<std::mutex> lock(focusMu_);
        const bool want = hidden < 0 ? !viewsHidden_ : hidden != 0;
        if (want == viewsHidden_) return;
        viewsHidden_ = want;
        if (!want) focus_ = kFocusAssigned; // screens back: each keyboard and mouse to its own seat again
        if (focusInput_.IsOpen() || focusInput_.Open()) {
            if (want) focusInput_.ClearRoute(""); // every keyboard and mouse: the Desktop
            else PushRoutesLocked(focusInput_, FullRoutesLocked(), FullCopiesLocked(), false);
        }
    }
    Log("Seat screens %s", viewsHidden_ ? "hidden: every keyboard and mouse types into the Desktop" : "shown again");
    if (onFocus_) onFocus_();
}

// Polls the input filter's hotkey counters (see input_ioctl.h) and gives it the configured
// shortcuts.
void PolicyEngine::HotkeyLoop()
{
    constexpr int kSlots = 3;
    ULONG last[kSlots] = {};
    bool baseline = false;
    ULONGLONG nextOpen = 0;
    while (WaitForSingleObject(stop_, 15) == WAIT_TIMEOUT) { // a shortcut takes effect within ~15 ms
        std::string id[kSlots];
        std::string name[kSlots];
        bool fired[kSlots] = {};
        {
            std::lock_guard<std::mutex> lock(focusMu_);
            if (!focusInput_.IsOpen()) {
                if (GetTickCount64() < nextOpen) continue;
                nextOpen = GetTickCount64() + 1000;
                if (!focusInput_.Open()) continue;
                baseline = false;
                hotkeysDirty_ = true;
            }
            if (hotkeysDirty_) {
                for (ULONG slot = 0; slot < kSlots; ++slot) {
                    const Hotkey& h = hotkeys_[slot];
                    if (h.Valid() && !focusInput_.SetHotkey(slot, h.key->scan, h.mods, true))
                        Log("Shortcut %s not accepted by the input filter: %s", FormatHotkey(h).c_str(), focusInput_.LastError().c_str());
                }
                hotkeysDirty_ = false;
            }
            MSIN_HOTKEY_STATUS st{};
            if (!focusInput_.HotkeyStatus(st)) { focusInput_.Close(); baseline = false; continue; }
            for (int slot = 0; slot < kSlots; ++slot) {
                if (baseline && st.Count[slot] != last[slot]) {
                    fired[slot] = true;
                    st.LastInstanceId[slot][MSIN_MAX_ID - 1] = 0;
                    id[slot] = WideToUtf8Upper(st.LastInstanceId[slot]);
                    name[slot] = FormatHotkey(hotkeys_[slot]);
                }
                last[slot] = st.Count[slot];
            }
            baseline = true;
        }
        // Show/hide the screens: from any keyboard (a seat's player can get to the Desktop too).
        if (fired[MSIN_HOTKEY_VIEWS]) SetViewsHidden(-1);
        if (fired[MSIN_HOTKEY_NEXT_SEAT]) {
            // From any keyboard: the fallback for a seat that lost its own keyboard or mouse, and
            // for a Desktop with none. While the screens are hidden it shows them first (each to
            // its own seat, which the screens' notice says); the next press moves on.
            std::string err;
            if (viewsHidden_) SetViewsHidden(0);
            else err = SetFocus(kFocusNext);
            if (!err.empty()) {
                Log("%s: %s", name[0].c_str(), err.c_str());
                if (onHotkeyError_) onHotkeyError_(name[0] + ": " + err);
            }
        }
        if (fired[MSIN_HOTKEY_DESK]) {
            // A shared desk's own shortcut, on its keyboard: that desk to its next seat. Only while
            // each keyboard and mouse goes to its own seat (the desk's routes apply only then);
            // pressed on any other keyboard it does nothing.
            const std::string& who = name[MSIN_HOTKEY_DESK];
            int desk = -1;
            std::string back; // the shortcut that gets back to "each to its own seat"
            {
                std::lock_guard<std::mutex> lock(focusMu_);
                for (size_t d = 0; d < deskInputs_.size() && desk < 0; ++d)
                    if (deskInputs_[d][0].count(id[MSIN_HOTKEY_DESK])) desk = (int)d;
                back = FormatHotkey(hotkeys_[viewsHidden_ ? MSIN_HOTKEY_VIEWS : MSIN_HOTKEY_NEXT_SEAT]);
            }
            std::string err;
            if (desk < 0) Log("%s pressed on a keyboard that is in no shared desk: ignored", who.c_str());
            else if (viewsHidden_ || focus_ != kFocusAssigned)
                err = "a shared desk switches only while each keyboard and mouse goes to its own seat (" + back + " gets back there)";
            else err = SetDeskSeat(desk, -1);
            if (!err.empty()) {
                Log("%s: %s", who.c_str(), err.c_str());
                if (onHotkeyError_) onHotkeyError_(who + ": " + err);
            }
        }
    }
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

// Runs on the caller's thread, not the engine's: termsrv is blocked in the provider's
// NotifySessionId while this runs, and the engine's pass calls WTS APIs, which wait for
// termsrv. So: own driver handles, no WTS calls, one request at a time.
void PolicyEngine::PrepareSeatNetwork(int seat, uint32_t session)
{
    bool own = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        own = seat > 0 && seat < config_.seatCount && seat < kMaxSeats && config_.ownNetwork && config_.seats[seat].enabled &&
              config_.seats[seat].netMode == NetMode::Own && (config_.ownNetworkNat || !config_.ownNetworkAdapter.empty()) &&
              SeatCompartment::AdapterAllowed(config_);
    }
    if (own && own_ && thread_.joinable() && CheckOwnNetworkSupport().available) own_->AttachBeforeSignIn(seat, session, 20000);
    else SeatCompartment::EnsureDefaultCompartment(seat, session);
}

SeatInputResult PolicyEngine::PrepareSeatInput(int seat, uint32_t session, DWORD targetPid)
{
    std::lock_guard<std::mutex> jobLock(jobMu_);
    SeatInputResult res = DoSeatInput(seat, session, targetPid);
    SetEvent(wake_); // routes and policies for the recreated devices
    return res;
}

SeatInputResult PolicyEngine::DoSeatInput(int seat, uint32_t session, DWORD pid)
{
    SeatInputResult res;
    AccessClient access; // this thread's own driver handle
    Config cfg;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cfg = config_;
    }
    if (seat <= 0 || seat >= cfg.seatCount || !cfg.seats[seat].enabled) { res.error = seat == 0 ? "the Desktop is this PC's own desktop" : "seat is not enabled"; return res; }
    if (!access.Open()) { res.error = "access filter: " + access.LastError(); return res; }
    const ULONG index = kSeatDeviceIndexBase + seat;
    const DeviceKind kinds[2] = { DeviceKind::Keyboard, DeviceKind::Mouse };
    const char* tags[2] = { "KBD", "MOU" };

    // The HID collection under VHF\...&KBD9n / &MOU9n (instance IDs are stable across recreation).
    auto findCollection = [&](const DeviceTree& tree, int k) -> std::string {
        char tag[8];
        snprintf(tag, sizeof(tag), "%s%02lu", tags[k], index);
        for (size_t i = 0; i < tree.nodes.size(); ++i)
            if (VirtualTag(tree.nodes[i].instanceId) == tag) {
                const int c = FindCollection(tree, (int)i, kinds[k]);
                return c >= 0 ? tree.nodes[c].instanceId : std::string();
            }
        return {};
    };
    std::string inst[2];
    {
        const DeviceTree tree = EnumerateDevices();
        for (int k = 0; k < 2; ++k) inst[k] = findCollection(tree, k);
    }
    if (inst[0].empty() || inst[1].empty()) { res.error = "the seat's virtual keyboard/mouse are not present"; return res; }

    // Tag the seat's devices for the new session and recreate them: the session a device belongs
    // to is fixed when its stack is added (the access filter sets DEVPKEY_Device_SessionId then).
    // Between connections the engine keeps them tagged 0, so the console never claims them.
    Log("%s input for session %lu: tagging and recreating its devices", SeatLabel(seat).c_str(), (unsigned long)session);
    for (int k = 0; k < 2; ++k)
        if (!access.SetSessionTag(inst[k], session)) { res.error = "session tag: " + access.LastError(); return res; }
    {
        VInputClient vinput;
        if (vinput.Open() != VInputState::Ready) { res.error = "virtual input: " + vinput.LastError(); return res; }
        const ULONG vkinds[2] = { MSVI_KIND_KEYBOARD, MSVI_KIND_MOUSE };
        auto present = [&](ULONG kind) {
            std::vector<MSVI_DEVICE_INFO> now;
            vinput.List(now);
            for (auto& d : now)
                if (d.Index == index && d.Kind == kind) return true;
            return false;
        };
        std::vector<MSVI_DEVICE_INFO> vdevs;
        vinput.List(vdevs);
        for (auto& d : vdevs)
            if (d.Index == index) vinput.Destroy(d.Id);
        // Wait until the old stacks are really gone (devnodes no longer present), or the open below
        // could still reach a dying stack with the same instance ID.
        auto devnodePresent = [](const std::string& id) {
            DEVINST dev = 0;
            const std::wstring w = Wide(id);
            return CM_Locate_DevNodeW(&dev, const_cast<DEVINSTID_W>(w.c_str()), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
        };
        for (ULONGLONG until = GetTickCount64() + 5000;
             (present(vkinds[0]) || present(vkinds[1]) || devnodePresent(inst[0]) || devnodePresent(inst[1])) && GetTickCount64() < until;)
            Sleep(50);
        for (int k = 0; k < 2; ++k) {
            bool ok = false;
            for (int attempt = 0; attempt < 20 && !ok; ++attempt) {
                ok = vinput.Create(vkinds[k], index) || present(vkinds[k]); // the engine's pass may have recreated it
                if (!ok) Sleep(100);
            }
            if (!ok) { res.error = std::string("recreating the seat's devices: ") + vinput.LastError(); return res; }
        }
    }
    Log("%s input: recreated, opening", SeatLabel(seat).c_str());
    // 2. Open them from kernel mode once their stacks are up (retry while PnP starts them).
    HANDLE mine[2] = { nullptr, nullptr };
    const ULONGLONG deadline = GetTickCount64() + 10000;
    while ((!mine[0] || !mine[1]) && GetTickCount64() < deadline) {
        for (int k = 0; k < 2; ++k)
            if (!mine[k]) {
                mine[k] = access.OpenDevice(inst[k]);
                if (mine[k]) Log("%s input: %s opened", SeatLabel(seat).c_str(), k ? "mouse" : "keyboard");
            }
        if (!mine[0] || !mine[1]) Sleep(200);
    }
    if (!mine[0] || !mine[1]) {
        for (HANDLE h : mine) if (h) CloseHandle(h);
        res.error = "opening the seat's devices: " + access.LastError();
        return res;
    }

    // 3. Into the target process; it owns them from now on.
    HANDLE target = OpenProcess(PROCESS_DUP_HANDLE, FALSE, pid);
    HANDLE dup[2] = { nullptr, nullptr };
    bool ok = target != nullptr;
    for (int k = 0; k < 2; ++k)
        ok = ok && DuplicateHandle(GetCurrentProcess(), mine[k], target, &dup[k], 0, FALSE, DUPLICATE_SAME_ACCESS);
    const DWORD e = GetLastError();
    for (HANDLE h : mine) CloseHandle(h);
    if (target) CloseHandle(target);
    if (!ok) { res.error = "handing the handles to termsrv failed (error " + std::to_string(e) + ")"; return res; }

    inputSession_[seat] = (int)session;
    res.ok = true;
    res.keyboard = (uint64_t)(ULONG_PTR)dup[0];
    res.mouse = (uint64_t)(ULONG_PTR)dup[1];
    Log("%s input prepared for session %lu: keyboard %s, mouse %s", SeatLabel(seat).c_str(), (unsigned long)session, inst[0].c_str(), inst[1].c_str());
    return res;
}

// The filters let go of every physical device (empty attach list, devices restarted).
void PolicyEngine::ReleasePhysicalDevices()
{
    SetClassFilters(false);
    if (ReadAttachList().empty()) return;
    // Wireless controllers keep the (now policy-less, pass-through) filter until they reconnect.
    const DeviceTree tree = EnumerateDevices();
    SyncAttachList(tree, {}, nullptr, WirelessControllerIds(tree, gamepads::Enumerate()));
    Log("Physical devices released by the filters");
}

// Clean disable: everything back to pass-through, seat virtual devices removed.
void PolicyEngine::ResetDrivers()
{
    if (input_.Open()) input_.ClearRoute("");
    {
        std::lock_guard<std::mutex> lock(focusMu_);
        padAccess_.clear(); // controllers: free for every session again (the filter re-announces them)
        focusAccess_.Close();
    }
    if (access_.Open()) access_.ClearPolicy("");
    // Let go of the filters' control devices: a filter deletes its control device when its last
    // device goes away, and an open handle would keep the name taken, so the next On could not
    // reach it.
    input_.Close();
    access_.Close();
    ReleasePhysicalDevices();
    // Seat devices feeding a running seat session (tagged for it) stay: that session holds them
    // as its keyboard/mouse and would lose input. The next service start picks them up again.
    std::set<ULONG> keep; // vinput indices
    {
        const DeviceTree tree = EnumerateDevices();
        std::set<int> live;
        for (auto& si : EnumerateSessions()) live.insert((int)si.id);
        for (size_t i = 0; i < tree.nodes.size(); ++i) {
            const std::string tag = VirtualTag(tree.nodes[i].instanceId);
            if (!IsSeatVirtualTag(tag)) continue;
            const int coll = FindCollection(tree, (int)i, StartsWith(tag, "KBD") ? DeviceKind::Keyboard : DeviceKind::Mouse);
            const int session = coll >= 0 ? SessionTagOf(tree.nodes[coll].instanceId) : -1;
            if (session > 0 && live.count(session)) keep.insert((ULONG)atoi(tag.c_str() + 3));
        }
    }
    if (vinput_.IsOpen() || vinput_.Open() == VInputState::Ready) {
        std::vector<MSVI_DEVICE_INFO> devices;
        if (vinput_.List(devices))
            for (auto& d : devices)
                if (d.Index >= kSeatDeviceIndexBase && d.Index < kSeatDeviceIndexBase + kMaxSeats && !keep.count(d.Index)) vinput_.Destroy(d.Id);
    }
    Log("Policy engine stopped: routes and policies cleared, seat virtual devices removed%s",
        keep.empty() ? "" : " (except those of running seat sessions)");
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
    // Seats with virtual devices and a session of their own: Seat 1-3 (index 1-3). The Desktop
    // (index 0) is this PC's own desktop (the console): its devices are left as Windows has them.
    auto extraSeat = [&](int s) { return s > 0 && seatEnabled(s); };
    bool changedDevices[kMaxSeats] = {}; // created or recreated this pass: not ready for a sign-in yet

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
                if (extraSeat(s) && !existing) {
                    if (vinput_.Create(kind, index)) {
                        created = true;
                        changedDevices[s] = true;
                        Log("Created %s virtual %s", SeatLabel(s).c_str(), kind == MSVI_KIND_KEYBOARD ? "keyboard" : "mouse");
                    } else {
                        rep.notes.push_back(SeatLabel(s) + ": cannot create its virtual device: " + vinput_.LastError());
                    }
                } else if (!extraSeat(s) && existing) {
                    vinput_.Destroy(existing->Id);
                    Log("Removed %s virtual %s", SeatLabel(s).c_str(), kind == MSVI_KIND_KEYBOARD ? "keyboard" : "mouse");
                }
            }
        }
        if (created) Sleep(1500); // let PnP start the new HID devices (and the filters attach)
    }

    // ------------------------------------------------ 2. what is present, who is signed in
    const DeviceTree tree = EnumerateDevices();
    const std::vector<SessionInfo> sessions = EnumerateSessions();
    int seatSession[kMaxSeats];
    bool seatDisconnected[kMaxSeats] = {}; // its session exists but has no connection (see the starter below)
    for (int s = 0; s < kMaxSeats; ++s) {
        seatSession[s] = -1;
        // The Desktop is this PC's own desktop: the console session, whoever is signed in there.
        if (s == 0) { seatSession[s] = (int)WTSGetActiveConsoleSessionId(); continue; }
        const std::string& account = cfg.seats[s].account;
        if (!seatEnabled(s) || account.empty()) continue;
        for (auto& si : sessions)
            if (!si.user.empty() && (EqualsI(si.user, account) || EndsWithI(si.user, "\\" + account))) {
                seatSession[s] = (int)si.id;
                seatDisconnected[s] = si.state == "Disconnected";
            }
    }
    // Session 0 is where Windows services run (e.g. ShellHWDetection opens HID
    // devices); it is never a seat, so it is always allowed. Isolation is between
    // seats' interactive sessions.
    // The access filter learns which session is which seat's; policies then carry seat bits
    // (MSAC_SEAT_BIT), whatever the session IDs (they grow with every sign-in; session bits stopped
    // at 62). An older driver still loaded (until its devices restart) does not know the map: then
    // session bits, as before.
    if (access_.Open()) {
        std::vector<std::pair<unsigned long, unsigned long>> map;
        for (int s = 0; s < kMaxSeats && s < MSAC_MAX_SEATS; ++s)
            if (seatSession[s] > 0) map.emplace_back((unsigned long)seatSession[s], (unsigned long)s);
        bool unsupported = false;
        if (access_.SetSessionMap(map, &unsupported)) {
            if (!seatBits_) Log("Access filter: device policies by seat (session map of %zu)", map.size());
            seatBits_ = true;
        } else if (unsupported) {
            if (seatBits_ || !legacyLogged_) Log("Access filter: an older driver is loaded; device policies by session ID until it restarts");
            seatBits_ = false;
            legacyLogged_ = true;
        }
    }
    auto seatMask = [&](int s) -> uint64_t {
        if (seatBits_) return 1ull | (seatSession[s] > 0 && s < MSAC_MAX_SEATS ? MSAC_SEAT_BIT(s) : 0);
        return 1ull | (seatSession[s] > 0 && seatSession[s] < 62 ? 1ull << seatSession[s] : 0);
    };
    rep.accessSeatBits = seatBits_;

    // Desired driver state.
    std::map<std::string, std::pair<ULONG, std::string>> routes; // collection -> (mode, target)
    CopySet copies;                                              // Broadcast: (collection, also into)
    std::map<std::string, uint64_t> policies;                    // instance -> allowed sessions
    std::map<std::string, std::pair<std::string, int>> owners;   // instance -> (config key, seat)
    std::map<std::string, std::string> labels;
    std::set<std::string> seatVirtual;

    int seatCollection[kMaxSeats][2]; // [seat][0 keyboard, 1 mouse] -> node
    for (int s = 0; s < kMaxSeats; ++s) {
        seatCollection[s][0] = seatCollection[s][1] = -1;
        if (!extraSeat(s)) continue;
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
            // Session tag (DEVPKEY_Device_SessionId, applied by the access filter when the stack is
            // added): a seat not on the console keeps its devices tagged (0 until a provider session
            // takes them, see PrepareSeatInput) so the console's win32k never claims them; a seat on
            // the console needs them untagged. A wrong tag means recreating the device, which the
            // next pass does; never during a provider connection (PnP waits for termsrv then).
            if (coll >= 0 && access_.Open()) {
                const std::string& ci = tree.nodes[coll].instanceId;
                const int current = SessionTagOf(ci);
                // After a service restart: devices still tagged for the seat's running session are
                // that session's input (PrepareSeatInput did it before the restart).
                if (inputSession_[s] < 0 && seatSession[s] > 0 && current == seatSession[s]) {
                    inputSession_[s] = seatSession[s];
                    Log("%s: its devices still feed session %d; resuming", SeatLabel(s).c_str(), seatSession[s]);
                }
                // Tag when nobody is signed in to the seat or its session is fed by the provider;
                // untag when it is on the console; leave a (briefly) disconnected session alone.
                const bool onConsole = seatSession[s] >= 0 && (DWORD)seatSession[s] == WTSGetActiveConsoleSessionId();
                const bool wantTag = seatSession[s] < 0 || inputSession_[s] == seatSession[s];
                const bool wrong = onConsole ? current >= 0 : (wantTag && current < 0);
                if (wrong && access_.SetSessionTag(ci, onConsole ? MSAC_NO_SESSION_TAG : 0)) {
                    for (auto& d : vdevs)
                        if (d.Index == kSeatDeviceIndexBase + (ULONG)s && d.Kind == (ULONG)(keyboard ? MSVI_KIND_KEYBOARD : MSVI_KIND_MOUSE))
                            vinput_.Destroy(d.Id);
                    inputSession_[s] = -1;
                    changedDevices[s] = true;
                    Log("%s virtual %s: %s; recreating it", SeatLabel(s).c_str(), keyboard ? "keyboard" : "mouse",
                        onConsole ? "seat is on the console, removing its session tag" : "tagging it so the console leaves it alone");
                }
            }
            std::vector<int> nodes;
            Subtree(tree, (int)i, nodes);
            for (int n : nodes) {
                const std::string& id = tree.nodes[n].instanceId;
                policies[id] = seatMask(s) | MSAC_POLICY_INCLUDE_KERNEL; // the console's win32k must not claim it
                owners[id] = { "", s };
                labels[id] = SeatLabel(s) + " virtual " + (keyboard ? "keyboard" : "mouse");
                seatVirtual.insert(id);
            }
        }
        if (sv.keyboardInstance.empty() || sv.mouseInstance.empty())
            rep.notes.push_back(SeatLabel(s) + ": virtual keyboard/mouse not present yet");
        if (seatSession[s] < 0)
            rep.notes.push_back(SeatLabel(s) + ": nobody is signed in as '" + cfg.seats[s].account +
                                "', so no user session can open its devices");
        rep.seats.push_back(sv);
    }

    // Seats with an account nobody is signed in to, or whose session is disconnected (another
    // seat's sign-in disconnects it for a moment; the server puts it back): ask the server to
    // start or reconnect their session (it checks for stored credentials and the protocol
    // provider). Once a minute at most (every 15 s for a disconnected one, a few seconds after a
    // "busy" refusal), and only once the seat's virtual keyboard and mouse are present and
    // settled: Windows asks for them while the seat signs in, and a seat that signs in without
    // them has no input.
    {
        uint32_t ready = 0;
        for (int s = 1; s < kMaxSeats; ++s)
            if (extraSeat(s) && !cfg.seats[s].account.empty() && !changedDevices[s] && seatCollection[s][0] >= 0 && seatCollection[s][1] >= 0)
                ready |= 1u << s;
        seatReady_ = ready;
    }
    if (seatStarter_)
        for (int s = 1; s < kMaxSeats; ++s) {
            const bool soon = s < 32 && (retrySoon_ & (1u << s));
            const ULONGLONG wait = soon ? 3000 : seatDisconnected[s] ? 15000 : 60000;
            if (extraSeat(s) && !cfg.seats[s].account.empty() && (seatSession[s] < 0 || seatDisconnected[s]) && !changedDevices[s] &&
                seatCollection[s][0] >= 0 && seatCollection[s][1] >= 0 && GetTickCount64() - lastStartAttempt_[s] > wait) {
                lastStartAttempt_[s] = GetTickCount64();
                if (soon) retrySoon_ &= ~(1u << s);
                seatStarter_(s);
            }
        }

    // ------------------------------------------------ 3. assigned devices
    const DWORD consoleSession = WTSGetActiveConsoleSessionId();
    std::set<int> heldBack; // seats whose input is dropped because they are not on the console
    // Outer devices first, so a device's own assignment overrides the one of what it is plugged
    // into (a controller assigned to Seat 2 behind a wireless adapter assigned to Seat 1).
    std::vector<std::pair<int, std::pair<std::string, int>>> ordered;
    for (auto& [id, seat] : cfg.assigned) {
        int depth = 0;
        for (int n = tree.Find(id); n >= 0; n = tree.nodes[n].parent) ++depth;
        ordered.push_back({ depth, { id, seat } });
    }
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& [depth, entry] : ordered) {
        const std::string& id = entry.first;
        const int seat = entry.second;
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
        if (mode != SharingMode::Exclusive && mode != SharingMode::Passthrough && mode != SharingMode::Mix && mode != SharingMode::Broadcast)
            rep.notes.push_back(name + ": " + kModeNames[(int)mode] + " is not implemented yet; treated as Exclusive");
        const uint64_t shared = pol != cfg.policy.end() ? pol->second.sharedSeats : 0;
        // Broadcast: where a copy of a keyboard/mouse collection goes for seat s ("" = nowhere: off,
        // not signed in, or its virtual devices still feed the console). The Desktop: the device's own stream.
        auto copyTarget = [&](int s, const DeviceNode& node, int k) -> std::string {
            if (s == 0) return node.instanceId;
            if (!seatEnabled(s) || seatSession[s] < 0 || ((DWORD)seatSession[s] != consoleSession && inputSession_[s] != seatSession[s]))
                return {};
            return seatCollection[s][k] >= 0 ? tree.nodes[seatCollection[s][k]].instanceId : std::string();
        };
        std::vector<int> nodes;
        Subtree(tree, idx, nodes);
        for (int n : nodes) {
            const DeviceNode& node = tree.nodes[n];
            owners[node.instanceId] = { id, seat };
            labels[node.instanceId] = name;
            const bool keyboard = node.kind == DeviceKind::Keyboard, mouse = node.kind == DeviceKind::Mouse;
            if (mode == SharingMode::Broadcast && (keyboard || mouse) && (seat == 0 || enabled))
                for (int s = 0; s < cfg.seatCount && s < kMaxSeats; ++s) {
                    if (s == seat || !((shared >> s) & 1)) continue;
                    const std::string t = copyTarget(s, node, keyboard ? 0 : 1);
                    if (!t.empty()) copies.insert({ node.instanceId, t });
                }
            // The Desktop: its keyboards and mice type into it (no route), and only the Desktop's
            // session may open its devices (an unassigned gamepad, say, is usable from every seat;
            // one assigned to the Desktop only there).
            if (seat == 0) { policies[node.instanceId] = seatMask(0); continue; }
            policies[node.instanceId] = enabled ? seatMask(seat) : 1ull; // disabled seat: services only
            if (!keyboard && !mouse) continue;
            if (!enabled) {
                routes[node.instanceId] = { MSIN_MODE_DROP, "" }; // assigned to a disabled seat: nobody gets it
            } else if (seatSession[seat] < 0 ||
                       ((DWORD)seatSession[seat] != consoleSession && inputSession_[seat] != seatSession[seat])) {
                // The seat's virtual keyboard/mouse feed the console session, unless they were made the
                // input of the seat's own session (PrepareSeatInput, through the protocol provider).
                // Otherwise routing would hand this seat's input to whoever is on the console: fail closed.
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

    // ------------------------------------------------ 3a. game controllers (gamepads.h)
    // A controller that starts belonging to a seat's session gets its player light cleared, so the
    // first game in that seat numbers it from player 1 instead of keeping a number another program
    // gave it. Reported with its live player number either way.
    // Wireless controllers (Bluetooth, or behind a wireless adapter: a USB device under another USB
    // device that is not a hub) are never restarted: that disconnects them. Their devices are kept
    // in the filters' attach list while they are assigned, also while switched off, so the filter
    // attaches when they connect again (through their parent, see drivers/access), and one that
    // was already connected when Multiseat turned on is switched off once (see the end of Pass).
    const std::vector<gamepads::Pad> pads = gamepads::Enumerate();
    const std::set<std::string> noRestart = WirelessControllerIds(tree, pads);
    std::map<std::string, std::string> wirelessPads; // HID instance -> assigned device (config key)
    // USB\VID_045E&PID_0B12&IG_00\01&00&<id> -> USB\VID_045E&PID_0B12&IG_00\*&00&<id> (the pairing slot changes).
    auto anySlot = [](const std::string& id) -> std::string {
        if (id.find("&IG_") == std::string::npos) return {};
        const size_t slash = id.find('\\', 4), amp = slash == std::string::npos ? slash : id.find('&', slash + 1);
        return amp == std::string::npos ? std::string() : id.substr(0, slash + 1) + "*" + id.substr(amp);
    };
    {
        std::set<std::string> present;
        for (const gamepads::Pad& pad : pads) {
            present.insert(pad.hidInstance);
            DriverReport::Gamepad g;
            const std::pair<std::string, int>* owner = nullptr;
            auto it = owners.find(pad.hidInstance);
            if (it != owners.end()) owner = &it->second;
            for (size_t k = 0; !owner && k < pad.ancestors.size(); ++k)
                if (auto a = owners.find(pad.ancestors[k]); a != owners.end()) owner = &a->second;
            // The physical controller: its nearest USB / Bluetooth device (each controller of a
            // wireless adapter is one), whatever was assigned (the controller or the whole adapter).
            g.instanceId = pad.hidInstance;
            for (const std::string& a : pad.ancestors)
                if (StartsWith(a, "USB\\") || StartsWith(a, "BTHLE") || StartsWith(a, "BTHENUM\\")) { g.instanceId = a; break; }
            g.seat = owner ? (int8_t)owner->second : -1;
            // Its seat only: session 0 counts only for the Multiseat service, not for Windows'
            // GameInput service, which would hand its input to the focused app in any session.
            if (owner) {
                auto mark = [&](const std::string& id) {
                    auto pol = policies.find(id);
                    auto own = owners.find(id);
                    if (pol != policies.end() && own != owners.end() && own->second.first == owner->first) pol->second |= MSAC_POLICY_SESSION0_SERVICE_ONLY;
                };
                mark(pad.hidInstance);
                for (const std::string& a : pad.ancestors) mark(a);
            }
            if (WirelessDepth(tree, pad) >= 0 && !pad.ancestors.empty()) {
                // Every wireless controller, assigned or not (an unassigned one is the Desktop's).
                wirelessPads[pad.hidInstance] = owner ? owner->first : pad.hidInstance;
                if (owner) {
                    auto& remember = padAttach_[owner->first];
                    remember.insert(pad.ancestors[0]); // the HID collection's parent
                    if (const std::string any = anySlot(pad.ancestors[0]); !any.empty()) remember.insert(any);
                }
            }
            int session = -1;
            if (owner && seatEnabled(owner->second))
                session = owner->second == 0 ? (int)consoleSession : seatSession[owner->second];
            std::string err;
            if (session > 0 && padSession_[pad.hidInstance] != session) {
                if (gamepads::ClearPlayer(pad.path, &err)) {
                    Log("%s: controller %s is now %s's; its player light is cleared, so that seat numbers it from player 1",
                        SeatLabel(owner->second).c_str(), g.instanceId.c_str(), SeatLabel(owner->second).c_str());
                    padSession_[pad.hidInstance] = session;
                }
            } else if (session <= 0) {
                padSession_.erase(pad.hidInstance); // cleared again when it next belongs to a seat
            }
            const int player = gamepads::ReadPlayer(pad.path, err.empty() ? &err : nullptr);
            g.player = player > 0 ? (uint8_t)player : 0;
            g.error = err;
            rep.gamepads.push_back(std::move(g));
        }
        for (auto it = padSession_.begin(); it != padSession_.end();)
            it = present.count(it->first) ? std::next(it) : padSession_.erase(it);
    }

    // ------------------------------------------------ 3a'. every controller's access
    // Every game controller collection (XInput ones and plain HID game pads alike) gets a policy:
    // a controller nobody has assigned is the Desktop's, like one assigned to it, and works only
    // there; a seat's works only in that seat (PadMaskLocked).
    // Kernel opens count too: win32k's raw input in another seat's session must not read it.
    // Session 0: Windows' GameInput service may read the Desktop's controllers (it serves the
    // Desktop), not a seat's (it would hand their input to whatever has the focus).
    std::map<std::string, PadAccess> padAccess;
    {
        std::set<std::string> collections;
        for (const gamepads::Pad& pad : pads) collections.insert(pad.hidInstance);
        for (const DeviceNode& node : tree.nodes)
            if (node.kind == DeviceKind::Gamepad && StartsWith(node.instanceId, "HID\\")) collections.insert(node.instanceId);
        const uint64_t seatOnly = MSAC_POLICY_SESSION0_SERVICE_ONLY | MSAC_POLICY_INCLUDE_KERNEL;
        for (const std::string& inst : collections) {
            PadAccess p;
            uint64_t broadcast = 0; // Broadcast: the other seats it also feeds
            for (int n = tree.Find(inst); n >= 0; n = tree.nodes[n].parent)
                if (auto o = owners.find(tree.nodes[n].instanceId); o != owners.end() && !o->second.first.empty()) {
                    p.seat = o->second.second;
                    if (auto pol = cfg.policy.find(o->second.first); pol != cfg.policy.end() && pol->second.mode == SharingMode::Broadcast)
                        broadcast = pol->second.sharedSeats & ~(1ull << p.seat);
                    break;
                }
            // Broadcast: each seat it also feeds may open it as well, so every one of them reads
            // the same controller at the same time (each seat's games see it as their own pad).
            uint64_t also = 0;
            for (int s = 0; s < cfg.seatCount && s < kMaxSeats; ++s)
                if (((broadcast >> s) & 1) && (s == 0 || seatEnabled(s))) also |= seatMask(s);
            if (p.seat == 0) {
                p.active = p.inactive = seatMask(0) | also | MSAC_POLICY_INCLUDE_KERNEL;
            } else {
                p.inactive = 1ull | seatOnly; // nobody but the Multiseat service
                p.active = seatEnabled(p.seat) ? seatMask(p.seat) | also | seatOnly : p.inactive;
            }
            padAccess[inst] = p;
        }
    }

    std::set<std::string> consoleIn[2]; // the Desktop's keyboard/mouse collections: unassigned or assigned to it
    // Shared desks: their keyboard/mouse collections (devices below a desk device, assigned to no seat).
    std::vector<std::array<std::set<std::string>, 2>> deskIn(std::min<size_t>(cfg.desks.size(), kMaxDesks));
    std::unordered_map<std::string, int> deskOfUpper;
    for (auto& [id, d] : cfg.deskDevices) deskOfUpper[ToUpper(id)] = d;
    std::set<std::string> allIn[2];     // every keyboard/mouse collection but the seats' own (KVM "all to")

    // ------------------------------------------------ 3b. physical devices the filters attach to
    // The filters take over devices assigned to a seat (attach_list.h), and while another seat is
    // enabled the Desktop's too (for the shortcuts and the KVM). A seat may take every keyboard
    // and mouse, leaving the Desktop none: the shortcuts work on every filtered keyboard, so the
    // show/hide shortcut (everything to the Desktop) or the KVM one gets it back.
    {
        auto isVirtual = [&](int n) {
            for (; n >= 0; n = tree.nodes[n].parent) {
                const std::string& id = tree.nodes[n].instanceId;
                if (StartsWith(id, "VHF\\") || id.find("VID_1209") != std::string::npos || StartsWith(id, "TERMINPUT_BUS\\")) return true;
            }
            return false;
        };
        auto underTerminal = [&](int n) {
            for (; n >= 0; n = tree.nodes[n].parent)
                if (StartsWith(tree.nodes[n].instanceId, "TERMINPUT_BUS\\")) return true;
            return false;
        };
        // KVM: the PC's own keyboards and mice (assigned to no seat) are filtered too while some
        // other seat is enabled, so Ctrl+Alt+PageDown can move them to a seat and back.
        bool otherSeats = false;
        for (int s = 1; s < kMaxSeats; ++s) otherSeats |= seatEnabled(s);
        std::set<std::string> want;
        for (size_t n = 0; n < tree.nodes.size(); ++n) {
            const DeviceNode& node = tree.nodes[n];
            const int k = node.kind == DeviceKind::Keyboard ? 0 : node.kind == DeviceKind::Mouse ? 1 : -1;
            if (k < 0 || underTerminal((int)n)) continue;
            const auto own = owners.find(node.instanceId);
            if (own != owners.end() && own->second.first.empty()) continue; // a seat's own virtual device
            allIn[k].insert(node.instanceId);
            if (own == owners.end())
                for (int a = (int)n; a >= 0; a = tree.nodes[a].parent)
                    if (auto d = deskOfUpper.find(ToUpper(tree.nodes[a].instanceId)); d != deskOfUpper.end()) {
                        if (d->second < (int)deskIn.size()) deskIn[d->second][k].insert(node.instanceId);
                        break;
                    }
            // Unassigned, or assigned to the Desktop: the Desktop's.
            if (own == owners.end() || own->second.second == 0) {
                consoleIn[k].insert(node.instanceId);
                if (otherSeats && !isVirtual((int)n)) want.insert(node.instanceId);
            }
        }
        // Only devices with something the filters sit on (Keyboard, Mouse and HIDClass stacks) at or
        // below them: a sound device or a monitor needs no filter, and restarting it achieves
        // nothing (it often cannot be restarted while in use).
        std::function<bool(int)> hasFilteredBelow = [&](int n) {
            const std::string& c = tree.nodes[n].className;
            if (EqualsI(c, "Keyboard") || EqualsI(c, "Mouse") || EqualsI(c, "HIDClass")) return true;
            for (int child : tree.nodes[n].children)
                if (hasFilteredBelow(child)) return true;
            return false;
        };
        // Controllers need no listing: the access filter takes every game controller collection
        // built while on, and their access follows the policy without a restart. Listing them
        // (or the USB device they hang off) would restart them on every assignment. Unless a
        // keyboard or mouse is below the same device: that one does need the filters.
        std::set<std::string> padRelated;
        for (const auto& [inst, p] : padAccess)
            for (int n = tree.Find(inst); n >= 0; n = tree.nodes[n].parent) padRelated.insert(tree.nodes[n].instanceId);
        std::function<bool(int)> hasKeyboardOrMouseBelow = [&](int n) {
            if (tree.nodes[n].kind == DeviceKind::Keyboard || tree.nodes[n].kind == DeviceKind::Mouse) return true;
            for (int child : tree.nodes[n].children)
                if (hasKeyboardOrMouseBelow(child)) return true;
            return false;
        };
        // Only the stacks the filters sit on themselves, the innermost ones (a keyboard's or a
        // controller's HID collection), never the USB or Bluetooth device above them. Restarting a
        // keyboard's whole USB composite device restarts every part of it, and any program holding
        // one part open can refuse that (TeamSpeak, for its push-to-talk keys): Windows then leaves
        // the keyboard stopped until it is plugged in again. A refused restart of one collection
        // leaves that collection running as it was.
        auto filteredClass = [&](int n) {
            const std::string& c = tree.nodes[n].className;
            return EqualsI(c, "Keyboard") || EqualsI(c, "Mouse") || EqualsI(c, "HIDClass");
        };
        // A HID transport (class HIDClass but not a HID\ collection: "USB Input Device",
        // "Bluetooth HID Device", an I2C HID device) is never one: its collections are. With
        // none below it right now (a Bluetooth keyboard asleep, or its collections being rebuilt)
        // it would look like one, and listing it restarts it, which removes its collections, which
        // makes it look like one again: a Bluetooth keyboard restarted every few seconds.
        auto hidTransport = [&](int n) {
            return EqualsI(tree.nodes[n].className, "HIDClass") && !StartsWith(tree.nodes[n].instanceId, "HID\\");
        };
        auto filteredLeaf = [&](int n) {
            if (!filteredClass(n) || hidTransport(n)) return false;
            for (int child : tree.nodes[n].children)
                if (hasFilteredBelow(child)) return false;
            return true;
        };
        for (auto& [inst, owner] : owners) {
            if (owner.first.empty()) continue;
            if (const int at = tree.Find(inst); at < 0 || !filteredLeaf(at)) continue;
            if (padRelated.count(inst) && !hasKeyboardOrMouseBelow(tree.Find(inst))) continue;
            // Assigned virtual devices too (the frontend's test keyboards/mice, VID_1209): the
            // filters always attach to them, but only to a stack started while they were listed in
            // UpperFilters (Multiseat on). Listing them here restarts one made while it was off,
            // otherwise its input would reach the console instead of its seat. Not the terminal
            // input of RDP sessions.
            const int idx = tree.Find(inst);
            if (idx >= 0 && !underTerminal(idx)) want.insert(inst);
        }
        // Assigned wireless controllers, also while switched off (their parent devices).
        for (auto it = padAttach_.begin(); it != padAttach_.end();) {
            if (!cfg.assigned.count(it->first)) { it = padAttach_.erase(it); continue; }
            want.insert(it->second.begin(), it->second.end());
            ++it;
        }
        // Listed devices that are gone for now stay listed (until Off): a collection being rebuilt,
        // or a Bluetooth keyboard's while it sleeps. Dropping one and listing it again when it is
        // back would restart it every time (and a pass that runs while it restarts drops it again).
        for (const std::string& id : ReadAttachList())
            if (tree.Find(id) < 0) want.insert(id);
        SyncAttachList(tree, want, &rep.notes, noRestart);
    }

    for (int s : heldBack)
        rep.notes.push_back(SeatLabel(s) + " is not the console session (" + std::to_string(consoleSession) +
                            "), and its session was not created by the Splitseat protocol provider: its keyboard/mouse "
                            "input is held back, since Windows would deliver it to the console.");

    // ------------------------------------------------ 4. push differences to the filters
    // The KVM cycle: each to its own seat, then all to each seat that can take input (a session
    // whose input Multiseat set up, PrepareSeatInput, and both virtual devices), then all to the
    // Desktop.
    // A seat nobody is signed in to yet counts too while its sign-in screen (the provider's session,
    // fed by the seat's devices) is up: no stored password, a failed sign-in, or one under way.
    // Then the KVM shortcut can bring every keyboard to it to type the password.
    std::vector<int> focusSeats = { kFocusAssigned };
    for (int s = 1; s < kMaxSeats; ++s) {
        if (!seatEnabled(s) || seatCollection[s][0] < 0 || seatCollection[s][1] < 0) continue;
        const bool signedIn = seatSession[s] > 0 && inputSession_[s] == seatSession[s];
        const bool signInScreen = seatSession[s] < 0 && inputSession_[s] > 0 &&
                                  std::any_of(sessions.begin(), sessions.end(), [&](const SessionInfo& si) {
                                      return (int)si.id == inputSession_[s] && si.state != "Disconnected";
                                  });
        if (signedIn || signInScreen) focusSeats.push_back(s);
    }
    focusSeats.push_back(kFocusAllDesktop);
    std::unique_lock<std::mutex> focusLock(focusMu_);
    bool focusChanged = focusSeats != focusSeats_;
    focusSeats_ = focusSeats;
    for (int k = 0; k < 2; ++k) { consoleInputs_[k] = consoleIn[k]; allInputs_[k] = allIn[k]; }
    deskInputs_ = deskIn;
    deskSeats_.assign(deskIn.size(), 0);
    deskTurn_.resize(deskIn.size(), 0);
    for (size_t d = 0; d < deskIn.size(); ++d) {
        deskSeats_[d] = cfg.desks[d].seats | 1ull; // the Desktop's turn is always there: off, everything is the Desktop's
        const int t = deskTurn_[d];
        if (t != 0 && (!((deskSeats_[d] >> t) & 1) || std::find(focusSeats.begin(), focusSeats.end(), t) == focusSeats.end())) {
            Log("Shared desk %zu: %s can no longer take it; back to the Desktop", d + 1, SeatLabel(t).c_str());
            deskTurn_[d] = 0;
            focusChanged = true;
        }
    }
    for (int s = 0; s < kMaxSeats; ++s)
        for (int k = 0; k < 2; ++k) focusTarget_[s][k] = seatCollection[s][k] >= 0 ? tree.nodes[seatCollection[s][k]].instanceId : "";
    if (std::find(focusSeats.begin(), focusSeats.end(), focus_.load()) == focusSeats.end()) {
        Log("%s can no longer take the keyboards and mice; back to each its own seat", SeatLabel(focus_.load()).c_str());
        focus_ = kFocusAssigned;
        focusChanged = true;
    }
    baseRoutes_ = routes;
    baseCopies_ = copies;
    padAccess_ = padAccess;
    routes = FullRoutesLocked();
    copies = FullCopiesLocked();
    if (viewsHidden_) { routes.clear(); copies.clear(); } // screens hidden: everything types into the Desktop
    rep.inputOk = input_.Open();
    std::unique_ptr<MSIN_STATUS> in = rep.inputOk ? input_.Query() : nullptr;
    if (rep.inputOk && !in) { rep.inputOk = false; input_.Close(); } // stale handle: reopen next time
    if (!rep.inputOk) rep.inputError = input_.LastError();
    rep.inputVersion = (uint8_t)std::min<ULONG>(input_.Version(), 255);
    if (in && rep.inputVersion < 2 && !baseCopies_.empty())
        rep.notes.push_back("Broadcast needs the updated input driver (python scripts/setup.py install); until then only each device's own seat gets its input");
    if (in) {
        PushRoutesLocked(input_, routes, copies, true);
        in = input_.Query(); // counters after the changes
    }
    focusLock.unlock();
    if (focusChanged && onFocus_) onFocus_();

    // Controllers by the focus now; under focusMu_ so a focus switch (PushPadPoliciesLocked) and
    // this pass never undo each other.
    std::unique_lock<std::mutex> padLock(focusMu_);
    for (const auto& [inst, p] : padAccess_) policies[inst] = PadMaskLocked(p);
    rep.accessOk = access_.Open();
    std::unique_ptr<MSAC_STATUS> ac = rep.accessOk ? access_.Query() : nullptr;
    if (rep.accessOk && !ac) { rep.accessOk = false; access_.Close(); }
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
            if (access_.SetPolicy(inst, mask)) Log("Policy %s -> %s mask 0x%llx", inst.c_str(), seatBits_ ? "seats" : "sessions", (unsigned long long)mask);
        }
        for (auto& [inst, mask] : current)
            if (!policies.count(inst) && access_.ClearPolicy(inst)) Log("Policy %s cleared", inst.c_str());
        ac = access_.Query();
    }
    padLock.unlock();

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

    // Controllers connected before Splitseat turned on have no filter yet (it only sits on stacks
    // built while on), so their policy would do nothing: every seat could read them. Rebuild each
    // one's HID collection once per On; only that stack, not the USB or Bluetooth device above it
    // (restarting those disconnects a wireless controller).
    std::set<std::string> restartFailed;
    for (const auto& [inst, p] : padAccess) {
        auto d = devices.find(inst);
        if (d != devices.end() && d->second.accessFiltered) continue;
        if (!poweredOff_.insert("restart:" + inst).second) continue;
        const std::string err = RestartDevice(inst);
        const int idx = tree.Find(inst);
        const std::string name = idx >= 0 && !tree.nodes[idx].name.empty() ? tree.nodes[idx].name : inst;
        Log("Controller %s (%s) restarted so the filter is on it%s%s", name.c_str(), inst.c_str(), err.empty() ? "" : ": ", err.c_str());
        if (!err.empty()) {
            restartFailed.insert(inst);
            // Some program has it open and refused (Chrome, Game Bar, TeamSpeak...: Windows' event
            // log, Kernel-PnP event 225, names it). Until it reconnects, every seat can read it.
            if (!wirelessPads.count(inst))
                rep.notes.push_back(name + ": a program has it open, so Splitseat cannot give it to one seat yet; "
                                           "unplug it and plug it back in");
        }
    }

    // Wireless controllers whose collection could not be restarted: switch each off once (per On),
    // so it gets the filters when it connects again; where a controller cannot be switched off
    // from here, its seat card asks for it.
    for (size_t i = 0; i < pads.size(); ++i) {
        const gamepads::Pad& pad = pads[i];
        auto w = wirelessPads.find(pad.hidInstance);
        if (w == wirelessPads.end() || !restartFailed.count(pad.hidInstance)) continue;
        auto d = devices.find(pad.hidInstance);
        if (d != devices.end() && d->second.accessFiltered) continue;
        if (i < rep.gamepads.size()) rep.gamepads[i].needsReconnect = true;
        const std::string key = anySlot(pad.ancestors[0]).empty() ? pad.ancestors[0] : anySlot(pad.ancestors[0]);
        if (!poweredOff_.insert(key).second) continue;
        std::string err;
        const int idx = tree.Find(w->second);
        const std::string name = idx >= 0 && !tree.nodes[idx].name.empty() ? tree.nodes[idx].name : w->second;
        if (gamepads::PowerOff(pad.path, &err)) {
            Log("Controller %s (%s) switched off so it reconnects with its seat's filters", name.c_str(), pad.hidInstance.c_str());
            rep.notes.push_back(name + ": switched off so Splitseat can give it to its seat. Switch it on again (Xbox button).");
        } else {
            Log("Controller %s: %s", name.c_str(), err.c_str());
            rep.notes.push_back(name + ": " + err + ". Switch it off and on again so it reaches its seat.");
        }
    }

    steam_->Status(rep);
    net_->Apply(cfg, rep);
    own_->Apply(cfg, rep);
    // Seat audio: each seat's output is the playback endpoint of a sound device assigned to it
    // (in the device tree, endpoints are children of their sound device).
    {
        // The nearest assigned node decides, so one output of a graphics card's sound device (a
        // monitor's HDMI/DisplayPort audio) can go to another seat than the card's other outputs.
        // Speakers set to Mix also play the sound of each seat they also feed (after that seat's
        // own outputs), every seat at its own volume and balance; Windows mixes the streams.
        std::array<std::vector<SeatAudio::Endpoint>, kMaxSeats> outputs, shared, atDesk;
        // A shared desk's sound device plays the sound of the seat whose turn it is, before the
        // seat's own outputs (the person at the desk is using that seat now).
        const std::vector<int> turns = DeskTurns();
        std::unordered_map<std::string, int> deskOf;
        for (auto& [id, d] : cfg.deskDevices) deskOf[ToUpper(id)] = d;
        std::unordered_map<std::string, int> assignedUpper;
        std::unordered_map<std::string, const DevicePolicy*> policyUpper;
        for (auto& [id, seat] : cfg.assigned) assignedUpper[ToUpper(id)] = seat;
        for (auto& [id, pol] : cfg.policy) policyUpper[ToUpper(id)] = &pol;
        auto gain = [&](int seat, SeatAudio::Endpoint e) {
            const float v = std::clamp(cfg.seats[seat].mixVolume, 0, 100) / 100.0f, pan = std::clamp(cfg.seats[seat].mixPan, -100, 100) / 100.0f;
            e.left = v * std::min(1.0f, 1.0f - pan);
            e.right = v * std::min(1.0f, 1.0f + pan);
            return e;
        };
        for (size_t n = 0; n < tree.nodes.size(); ++n) {
            const std::string& inst = tree.nodes[n].instanceId;
            if (!StartsWith(ToUpper(inst), R"(SWD\MMDEVAPI\{0.0.0.)")) continue;
            for (int a = (int)n; a >= 0; a = tree.nodes[a].parent) {
                const std::string upper = ToUpper(tree.nodes[a].instanceId);
                auto it = assignedUpper.find(upper);
                if (it == assignedUpper.end()) {
                    if (auto d = deskOf.find(upper); d != deskOf.end()) {
                        const int t = d->second < (int)turns.size() ? turns[d->second] : 0;
                        if (t > 0 && t < kMaxSeats) atDesk[t].push_back({ inst.substr(13), tree.nodes[n].name });
                        break; // the Desktop's turn: it plays on Windows' default output as always
                    }
                    continue;
                }
                const int owner = it->second;
                if (owner < 0 || owner >= kMaxSeats) break;
                const SeatAudio::Endpoint e{ inst.substr(13), tree.nodes[n].name };
                const auto pol = policyUpper.find(upper);
                const uint64_t extra = pol != policyUpper.end() && pol->second->mode == SharingMode::Mix
                                           ? pol->second->sharedSeats & ~(1ull << owner) & ((1ull << kMaxSeats) - 1) : 0;
                outputs[owner].push_back(extra ? gain(owner, e) : e);
                for (int s = 1; s < kMaxSeats; ++s)
                    if ((extra >> s) & 1) shared[s].push_back(gain(s, e));
                break;
            }
        }
        // The first plugged-in one is played on: the seat's chosen output first, then headphones,
        // speakers, and the others last (a monitor's HDMI/DisplayPort audio, digital outputs).
        for (int s = 0; s < kMaxSeats; ++s) {
            const std::string chosen = ToUpper(cfg.seats[s].audioOutput);
            auto rank = [&](const SeatAudio::Endpoint& e) {
                const std::string name = ToUpper(e.name);
                if (!chosen.empty() && chosen == ToUpper(R"(SWD\MMDEVAPI\)" + e.id)) return 0;
                if (name.find("HEADPHONE") != std::string::npos || name.find("HEADSET") != std::string::npos) return 1;
                if (name.find("SPEAKER") != std::string::npos) return 2;
                return 3;
            };
            std::stable_sort(outputs[s].begin(), outputs[s].end(), [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
            // Shared speakers after the seat's own outputs, unless it chose one of them.
            std::stable_sort(shared[s].begin(), shared[s].end(), [&](const auto& a, const auto& b) { return rank(a) < rank(b); });
            const bool choseShared = !shared[s].empty() && rank(shared[s][0]) == 0;
            outputs[s].insert(choseShared ? outputs[s].begin() : outputs[s].end(), shared[s].begin(), shared[s].end());
            outputs[s].insert(outputs[s].begin(), atDesk[s].begin(), atDesk[s].end());
        }
        audio_->SetOutputs(outputs);
        audio_->SetLatencyMs((uint32_t)cfg.audioLatencyMs);
        audio_->Status(rep);

        // Seats Multiseat signed in that still have no sound channel after 10 s: tell the frontend,
        // and look (in the background, once a minute) for services that do not answer their
        // control handler and so hold up the session-change notifications the redirector needs.
        DWORD seatAudioKnob = 1, size = sizeof(seatAudioKnob);
        RegGetValueW(HKEY_LOCAL_MACHINE, LR"(SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\Multiseat)", L"SeatAudio", RRF_RT_DWORD,
                     nullptr, &seatAudioKnob, &size);
        const ULONGLONG now = GetTickCount64();
        for (int s = 1; s < kMaxSeats; ++s) {
            const bool provided = seatSession[s] > 0 && inputSession_[s] == seatSession[s];
            bool hasChannel = false;
            for (auto& a : rep.seatAudio) hasChannel |= a.seat == s;
            if (!seatAudioKnob || !provided || hasChannel) { noSoundSession_[s] = -1; continue; }
            if (noSoundSession_[s] != seatSession[s]) { noSoundSession_[s] = seatSession[s]; noSoundSince_[s] = now; }
            if (now - noSoundSince_[s] > 10000) rep.seatsWithoutSound.push_back((uint8_t)s);
        }
        if (!rep.seatsWithoutSound.empty() && now >= nextBlockerCheck_) {
            nextBlockerCheck_ = now + 60000;
            std::thread([state = blockers_] { // the next engine pass (3 s) reports the result
                auto hung = HungSessionChangeServices(5000);
                for (auto& h : hung) Log("Seat audio: service %s accepts session-change notifications but does not answer", h.c_str());
                std::lock_guard<std::mutex> lock(state->mu);
                state->list = std::move(hung);
            }).detach();
        }
        if (rep.seatsWithoutSound.empty()) nextBlockerCheck_ = 0; // check at once the next time
        {
            std::lock_guard<std::mutex> lock(blockers_->mu);
            if (rep.seatsWithoutSound.empty()) blockers_->list.clear();
            else rep.audioBlockers = blockers_->list;
        }
    }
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
