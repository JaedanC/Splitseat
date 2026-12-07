#pragma once
#include "probes.h"
#include "service_client.h"
#include <multiseat/protocol.h>

#include <imgui.h>
#include <array>
#include <string>
#include <unordered_map>
#include <vector>

enum class NetMode : uint8_t {
    Shared, // the PC's normal address; servers on the same port clash between seats
    Dhcp,   // own vNIC (own MAC) gets its own lease from the router
    Static, // one of the PC's addresses, bound by the WFP redirect
};

struct Seat {
    std::string name;
    std::string account;      // e.g. "seat1"
    ImVec4 color;
    NetMode netMode = NetMode::Shared;
    std::string staticIp;     // NetMode::Static
    std::string dhcpAdapter;  // NetMode::Dhcp: existing vEthernet name; empty = create "vEthernet (<seat>)"
    uint64_t affinity = 0;    // logical processor mask, 0 = all
    bool enabled = true;
};

struct DevicePolicy {
    multiseat::SharingMode mode = multiseat::SharingMode::Exclusive;
    multiseat::IdentityPolicy identity = multiseat::IdentityPolicy::FollowDevice;
    uint8_t sharedSeats = 0; // bitmask of extra seats for shared modes
    bool IsDefault() const { return mode == multiseat::SharingMode::Exclusive && identity == multiseat::IdentityPolicy::FollowDevice && !sharedSeats; }
};

// What we remember about an assigned device so it can still be shown, and
// re-matched, while it is unplugged. Saved in the config.
struct DeviceRecord {
    std::string name;         // human-readable (USB product string when available)
    std::string kind;
    std::string location;     // USB location path when last seen
    std::string hardwareKey;  // USB\VID_xxxx&PID_yyyy
    bool hasSerial = false;
};

// Which seats a device actually feeds, after hub inheritance and sharing mode.
struct Feed {
    int owner = -1;            // seat that owns the device (-1 = unassigned)
    bool inherited = false;    // ownership comes from a parent/hub
    std::string fromId;        // the assigned node that decides (device itself or its hub)
    multiseat::SharingMode mode = multiseat::SharingMode::Exclusive;
    uint8_t seats = 0;         // bitmask of every seat fed, owner included
    bool Feeds(int seat) const { return (seats >> seat) & 1; }
};

class App {
public:
    void Init(HWND hwnd);
    void Frame();
    void OnDevicesChanged();  // WM_DEVICECHANGE: re-enumerate shortly
    bool ConfirmClose();      // false = user cancelled closing

private:
    // ---- views (app.cpp)
    void DrawMenuBar();
    void DrawSeats();
    void DrawSeatNetwork(Seat& seat, int s);
    void DrawInspector();
    void DrawAssignedVsSeen();
    void DrawInputMonitor();
    void DrawSessions();
    void DrawObjects();
    void DrawCompositor();
    void BuildDefaultLayout(ImGuiID dockspace);
    void UpdatePairing();
    void RefreshSystem();

    // ---- devices (app_devices.cpp)
    void RefreshDevices();
    void RebuildPhysicalModel();
    void DrawDeviceTree();
    void DrawPhysicalView();
    void DrawPhysicalNode(int idx, int depth);
    void DrawPnpNode(int idx);
    void DrawOfflineDevices();
    void DeviceItemInteractions(int idx); // drag source, context menu, tooltip, selection for the last item
    int EffectiveSeat(int idx, bool* inherited = nullptr) const;
    Feed FeedFor(const std::string& assignedId) const; // for an assigned node, connected or not
    Feed EffectiveFeed(int idx) const;                 // for any tree node, following hub inheritance
    uint32_t DeviceKinds(int idx) const;               // KindBit mask used to filter sharing modes
    void DrawFeedBadges(int idx);                      // owner badge + chips for shared seats
    std::vector<int> RenderEndpoints(int idx) const;   // speaker endpoints at or below a node
    const MonitorInfo* MonitorFor(const std::string& instanceId) const;
    void IdentifyMonitors(const std::string& onlyInstanceId = {}); // show big numbers for a few seconds
    void DrawMonitorIdentify();
    void DrawIdentifyControls(int idx);                // test-sound / show-number buttons for the Inspector
    int PhysicalRoot(int idx) const;
    void Assign(const std::string& instanceId, int seat);
    void DeviceDropTarget(int seat);
    std::string DisplayName(int idx) const;
    std::string DeviceLabel(const std::string& instanceId) const; // works for offline devices too
    std::string FunctionsText(int idx) const;
    std::string PortText(int idx) const;
    int FindRelinkCandidate(const std::string& instanceId) const;
    void Relink(const std::string& oldId, const std::string& newId);
    void RememberDevice(const std::string& instanceId);

    // ---- network (app_network.cpp)
    void DrawNetwork();

    // ---- config (app_config.cpp)
    void RegisterSettingsHandler();
    std::string SerializeConfig() const;
    bool ParseConfig(const std::string& text, std::string& err);
    bool LoadConfig(const std::string& path);
    bool SaveConfig(const std::string& path);
    void NewConfig();
    void SaveAs();
    void OpenDialog();
    std::string DefaultConfigPath() const;
    void UpdateTitle();
    void DrawConfigReport();
    void ResetSeats();
    void StartupLoad();

    HWND hwnd_ = nullptr;
    ServiceClient service_;
    std::array<Seat, multiseat::kMaxSeats> seats_;
    int seatCount_ = 2;
    int localSeat_ = 0; // which seat this session's local probe stands in for

    // devices
    DeviceTree tree_;
    std::unordered_map<std::string, int> assigned_;           // instance ID -> seat (may name offline devices)
    std::unordered_map<std::string, DevicePolicy> policy_;
    std::unordered_map<std::string, DeviceRecord> records_;   // for every assigned device
    std::unordered_map<int, uint32_t> functions_;             // physical device node -> bitmask of DeviceKind
    std::unordered_map<int, std::vector<int>> viewChildren_;  // controller/hub node -> hubs and physical devices below it
    std::vector<int> usbControllers_, otherPhysical_, virtualPhysical_; // virtual = software devices (SWD/ROOT enumerated)
    std::string selected_;
    int deviceView_ = 0;      // 0 = physical devices, 1 = full PnP tree
    bool relevantOnly_ = true;
    char deviceFilter_[128] = {};
    std::vector<MonitorInfo> monitors_;
    double identifyUntil_ = 0;
    std::string identifyOnly_; // empty = every monitor
    bool devicesChanged_ = false;
    double devicesChangedAt_ = 0;

    int pairingSeat_ = -1;
    double pairingStart_ = 0;
    std::string pairingResult_;

    // system probes
    std::vector<SessionInfo> sessions_;
    std::vector<AdapterAddr> ips_;
    std::vector<NetAdapter> adapters_;
    HyperVStatus hyperV_;
    std::vector<SocketEntry> sockets_;
    std::vector<NamedObject> globalObjects_, sessionObjects_;
    std::string globalObjectsErr_, sessionObjectsErr_;
    char objectFilter_[128] = {};
    int objectTypeFilter_ = 0;
    char socketFilter_[64] = {};

    // config
    std::string configPath_;  // empty = untitled
    std::string savedText_;   // serialized state at last load/save, for dirty tracking
    bool dirty_ = false;
    bool autoLoad_ = true;
    std::string lastConfigPref_; // from imgui ini: config to auto-load
    bool startupDone_ = false;
    double nextDirtyCheck_ = 0;
    struct LoadReport {
        std::string path, error;
        int restored = 0;
        std::vector<std::string> offline;  // instance IDs kept but not connected
        std::vector<std::string> remapped; // human-readable lines
    } report_;
    bool openReport_ = false;

    int compositorLayout_ = 0;
    bool showDemo_ = false;
    bool resetLayout_ = false;
    double nextSystemRefresh_ = 0;
};
