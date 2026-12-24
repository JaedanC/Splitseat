#pragma once
#include "probes.h"
#include "service_client.h"
#include "app_displays.h"
#include "screen_notice.h"
#include "view_notice.h"
#include <multiseat/config.h>
#include <multiseat/protocol.h>

#include <multiseat/vinput_client.h>
#include <multiseat/xusb.h>

#include <imgui.h>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <deque>
#include <set>
#include <unordered_map>
#include <vector>

using multiseat::NetMode;
using multiseat::DevicePolicy;
using multiseat::DeviceRecord;

struct Seat {
    std::string name;
    std::string account;      // e.g. "seat1"
    ImVec4 color;
    NetMode netMode = NetMode::Shared;
    std::string staticIp;     // NetMode::Static
    std::string audioOutput;  // seat audio: chosen playback endpoint instance ID, "" = automatic
    int mixVolume = 100, mixPan = 0; // on speakers shared with other seats (Mix): volume 0-100, balance -100..100
    std::string dhcpAdapter;  // NetMode::Dhcp: existing vEthernet name; empty = create "vEthernet (<seat>)"
    std::string staticAdapter; // NetMode::Static: adapter the address is added to while on (if the PC lacks it)
    bool dualStack = false;   // also move dual-stack IPv6 servers (see multiseat::SeatConfig)
    uint64_t affinity = 0;    // logical processor mask, 0 = all
    bool enabled = true;
};

// Which seats a device actually feeds, after hub inheritance and sharing mode.
struct Feed {
    int owner = -1;            // seat that owns the device (-1 = unassigned)
    bool inherited = false;    // ownership comes from a parent/hub
    std::string fromId;        // the assigned node that decides (device itself or its hub)
    multiseat::SharingMode mode = multiseat::SharingMode::Exclusive;
    uint64_t seats = 0;        // bitmask of every seat fed, owner included
    bool Feeds(int seat) const { return seat >= 0 && seat < 64 && ((seats >> seat) & 1); }
};

class App {
public:
    ~App();
    void Init(HWND hwnd, struct ID3D11Device* device, struct ID3D11DeviceContext* context);
    void Frame();
    void OnDevicesChanged();  // WM_DEVICECHANGE: re-enumerate shortly
    bool ConfirmClose();      // false = user cancelled closing

private:
    // ---- views (app.cpp)
    void DrawMenuBar();
    void DrawInspector();                 // Advanced page: the device panel with every detail
    void DrawSeatDropTargets();           // Advanced page: drop a device from the tree onto a seat
    void DrawInputMonitor();
    void DrawSessions();
    void DrawObjects();
    // ---- displays: compositor layout editor (app_displays.cpp)
    void DrawDisplays();
    void DrawDisplayCanvas();
    void DrawViewMenu(int view);
    void DrawMonitorMenu(const MonitorInfo& m);
    void DrawDisplayToolbar();
    void LayoutChanged();                 // send to the compositor (throttled) and mark dirty
    void PollCompositor();                // connect, read status, send pending layout
    void StartCompositor();
    void StopCompositor();
    void SetKvm(int group, int view);
    void UpdatePreviews();
    struct ID3D11ShaderResourceView* PreviewFor(int seat, int seatMonitor, float* aspect);
    bool ViewPixels(const multiseat::DisplayView& v, int& w, int& h, int& hz) const; // a view's drawable size (native resolution) and its monitor's refresh rate
    std::vector<multiseat::SeatMonitorSpec> SeatSpecs(int seat) const;
    void UpdateSimulatedMonitors();          // restart test patterns when a seat's monitors change
    // ---- shell and Room page (app_room.cpp)
    enum Page { kPageRoom, kPageScreens, kPageNetwork, kPageApps, kPageAdvanced, kPageAbout, kPageCount };
    void DrawAbout(); // app_about.cpp
    int page_ = kPageRoom;
    void DrawShell();                      // top bar, sidebar, the pages' dockspaces
    void BuildPageLayout(int page, ImGuiID id, ImVec2 size);
    void DrawSeatStatusLine();
    int SeatSessionId(int seat) const;     // Windows session the seat is signed in to, -1 = none
    bool SeatPasswordOk(int seat) const;   // the service holds this seat account's password
    void DrawRoom();
    void DrawSeatStepper();                                   // top bar: how many seats besides the Desktop
    float DrawRoomScreens(ImVec2 at, float maxW, float maxH); // the monitors and seat screens; returns its height
    void DrawSeatSound(int s);                                // where the seat's sound goes
    void DrawDeviceWindow();                                  // Room page: the selected device, live
    std::string SeatState(int s, ImVec4& color) const;        // "signed in", "needs its password"...
    void RefreshMonitorsThrottled();
    // Room: a seat dropped on a monitor. The monitor is split evenly between the seats on it (one:
    // whole, two: side by side, three or four: 2x2), and the seat leaves the other monitors.
    void PlaceSeatOnMonitor(int seat, const std::string& monitorId);
    void RemoveSeatFromMonitor(int seat, const std::string& monitorId); // seat -1 = every seat
    void RetileMonitor(const std::string& monitorId);
    void UpdatePairing();
    void RefreshSystem();

    // ---- device tiles and what is in use (app_tiles.cpp)
    // A tile per device on the Room page: a top-level device (not a part of an assigned hub),
    // in the column of the seat it belongs to (-1 = the "Not assigned" tray).
    struct RoomTile {
        std::string id;       // instance ID (the device may be unplugged: idx -1)
        int idx = -1;
        int seat = -1;
        int desk = -1;        // in a shared desk (then seat is -1)
        int partOf = -1;      // shown on its own because it is in another seat than the device it is part of
    };
    std::vector<RoomTile> CollectRoomTiles() const;
    void DrawSeatColumn(int s, float width, const std::vector<RoomTile>& tiles); // a seat: its devices, account, sound, network
    std::vector<int> DeviceParts(int idx) const;       // shown inside a tile: a sound device's outputs and inputs, a hub's devices
    void DrawDeviceTile(const RoomTile& t, float width);
    std::set<std::string> openTiles_;                  // tiles showing their parts
    void DropDevice(const std::string& id, int seat);  // a drop onto a seat (-1 = the tray): assign, or inherit again
    // Shared desks (multiseat::DeskConfig): devices one seat at a time uses, switched by the
    // next-seat shortcut on the desk's keyboard. Their devices are assigned to no seat.
    std::vector<multiseat::DeskConfig> desks_;
    std::map<std::string, int> deskOf_;                // device instance ID -> desk index
    void PutInDesk(const std::string& id, int desk);   // takes it out of any seat
    void RemoveDesk(int desk);
    int DeskOfNode(int idx) const;                     // the desk the nearest assigned-or-desk node above (or at) idx is in, -1
    int DeskTurn(int desk) const;                      // whose turn (0 = the Desktop, also while off)
    void DrawDeskCard(int d, float width, const std::vector<RoomTile>& tiles);
    void SyncDeskViews();                              // a view per seat of each desk with a screen (DisplayView::desk)
    std::vector<int> desksSent_;                       // last desk turns sent to the compositor
    void UpdateActivity(double now);                   // which devices are in use now
    bool DeviceActive(int idx) const { return activeNodes_.count(idx) > 0; }
    std::unordered_map<std::string, double> activeAt_;   // instance ID -> last input or sound (ImGui time)
    std::unordered_map<std::string, uint32_t> packetsSeen_; // filtered stack -> its packet count (driver report)
    std::set<int> activeNodes_;                          // nodes in use now, and their ancestors
    double nextLevelWatch_ = 0, nextLevelSample_ = 0;
    double nextPadPoll_ = 0, nextPadList_ = 0;           // XInput controllers' "in use" (UpdateActivity)
    std::vector<std::pair<std::wstring, std::string>> padPaths_; // XUSB interface path, instance ID
    std::unordered_map<std::wstring, multiseat::xusb::State> padLast_; // last state read (see UpdateActivity)
    std::unordered_map<std::string, std::deque<float>> levelHistory_; // sound endpoint -> recent levels
    bool UsesSerial(int idx) const;                     // recognised by its serial number (not its port)
    // ---- the device panel (app_inspector.cpp)
    void DrawDevicePanel(bool details);
    void DrawLiveView(int idx);
    float mouseZoom_ = 0;                                // the mouse view's zoom (eases to fit the path)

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
    void DeskDropTarget(int desk);
    std::string DisplayName(int idx) const;
    std::string DeviceLabel(const std::string& instanceId) const; // works for offline devices too
    std::string FunctionsText(int idx) const;
    std::string PortText(int idx) const;
    int FindRelinkCandidate(const std::string& instanceId) const;
    void Relink(const std::string& oldId, const std::string& newId);
    static std::string ControllerKey(const std::string& instanceId); // a controller's id without its adapter pairing slot
    void RelinkControllers();                                        // assigned controllers follow a new pairing slot
    // The controller's XInput player number from the service (1-4), 0 = none / not a controller.
    int ControllerPlayer(const std::string& instanceId) const;
    DeviceKind GlyphKind(const std::string& instanceId) const; // which device glyph to draw (offline: from its record)
    void RememberDevice(const std::string& instanceId);

    // ---- network (app_network.cpp)
    void DrawNetwork();
    // A seat's network address picker (seat card: compact; Network tab: with its options).
    void DrawSeatAddress(Seat& seat, int s);       // the Room page's row: one combo with every choice
    void DrawAddressMenuItems(Seat& seat, int s);  // the addresses a seat can take, and New address
    void DrawAdapterPicker(Seat& seat);            // own adapter: which vEthernet
    void OpenNewAddress(int s);
    ImVec4 NetColor(int s) const;                  // green: on its own address now; amber waiting; red error
    const NetAdapter* MainAdapter() const;         // the adapter with the router
    std::string SeatAddressText(int s) const;      // the address a seat is seen with
    float DrawNetworkPicture(float width, int perRow, float colW, float gap); // router - this PC - the seats
    void DrawNetSeatColumn(int s, float width);
    float NetColumnMinWidth() const;               // a seat column with its choices on one row each
    void ChooseUnique(int s);                      // Unique: the seat's last way, else the best available
    void DrawNetworkGuide();                       // Network details: which way to choose
    void DrawNetworkDetails();                     // the right panel: switch, adapters, sockets
    void DrawOwnNetworkSettings();                 // Network details: the Own network switch and adapter
    std::string StandaloneOffReason();               // why Standalone cannot be chosen now (empty when it can)
    bool OwnNetworkUsable();                       // switched on and supported (checks once)
    void DrawSoundBlockers();                      // Apps page: services that keep seats' sound from starting
    std::string ServiceMismatch();                 // "" or why the installed service is not this build's
    std::string serviceMismatch_;
    double nextServiceCheck_ = 0;
    void DrawSeatAddressStatus(int s);   // live state from the service
    void DrawNewAddressPopup();
    void SuggestAddress();               // a free-looking address on newAddrAdapter_'s network
    double nextNetRefresh_ = 0;
    std::array<NetMode, multiseat::kMaxSeats> lastUnique_{}; // each seat's last Unique way (Shared = none yet; not saved)
    int newAddrSeat_ = -1;               // seat the "New address" popup is for
    bool openNewAddr_ = false;
    std::string newAddrAdapter_;
    char newAddrIp_[32] = {};
    // "Is it free?": ARP for the address on a worker thread (shared with it; it may outlive a popup).
    struct ArpCheck {
        std::mutex mu;
        std::string ip;
        int state = 0;                   // 0 idle, 1 asking, 2 nobody answered, 3 a device answered, 4 error
        std::string mac;
    };
    std::shared_ptr<ArpCheck> arp_ = std::make_shared<ArpCheck>();

    // ---- applications that need help to run once per seat, e.g. Steam (app_applications.cpp)
    void DrawApplications();
    void CloseLocalSteam(); // this desktop's Steam: steam.exe -shutdown
    bool steamPerSeat_ = true;
    int audioLatencyMs_ = 250;            // seat sound delay (config audio_latency_ms)
    bool signInTogether_ = true;          // config sign_in_together
    int frameLimit_ = 60;                 // ini FrameLimit: frames a second at most, 0 = match the monitor (vsync)
    bool showLoadReport_ = true;          // ini LoadReport: the "Configuration" popup after loading
    std::string mainAdapterPref_;         // ini MainAdapter: the Network page's "This PC" adapter ("" = automatic)
    bool keepSignedIn_ = false;           // config keep_signed_in
    bool ownNetwork_ = false;             // config own_network: NetMode::Own offered and used
    std::string ownNetworkAdapter_;       // config own_network_adapter: wired adapter seats are bridged onto
    bool ownNetworkNotify_ = true;        // config own_network_watch: notify (true) or poll
    bool ownNetworkNat_ = false;          // config own_network_type: nat (true) or bridge
    bool wifiBridge_ = false;             // config wifi_bridge: seats may be bridged onto the LAN over Wi-Fi (experimental)
    void DrawWifiBridgeOption();          // the wifi_bridge checkbox (Own network and Virtual switch sections)
    multiseat::OwnNetworkSupport ownNetSupport_; // checked when the Network page opens (CheckOwnNetworkSupport)
    bool ownNetChecked_ = false;

    // ---- virtual keyboards and mice (app_vinput.cpp)
    void DrawVirtualInput();
    void RefreshVInput(bool force);
    // Runs 'fn' on a worker thread with its own driver handle, after the countdown.
    void QueueVInputAction(const std::string& what, double delaySeconds, std::function<bool(multiseat::VInputClient&)> fn);
    void StopVInputWorker();
    int FindVirtualDeviceNode(const MSVI_DEVICE_INFO& d) const;
    void DrawVirtualPad(const MSVI_DEVICE_INFO& d); // the drawn controller you press with the mouse
    // A virtual pad's number (its index: XPD01 -> 1) for node idx or the VHF device above it; 0 = not one.
    int VirtualPadNumber(int idx) const;

    // ---- service, agents, ground truth (app_service.cpp)
    void DrawServiceMenu();
    std::string ServiceStatusText() const;
    bool ServiceInSync() const;
    void PushConfigToService();
    // While Multiseat is on, edits (assignments, seats, screens, shortcuts...) reach the service
    // by themselves, once they have stopped changing for a moment.
    void AutoApplyConfig(double now);
    std::string autoPending_, autoPushed_;
    double autoPendingAt_ = 0, nextAutoCheck_ = 0;
    void LoadConfigFromService();
    void LaunchSibling(const wchar_t* exe, const wchar_t* args); // start a tool from the frontend's folder
    int SeatForAgent(const AgentInfo& a) const;
    const AgentInfo* AgentForSeat(int seat) const;
    void DrawAgentsTable();
    void DrawDrivers();

    // ---- config (app_config.cpp)
    void RegisterSettingsHandler();
    multiseat::Config ToConfig() const;          // App state -> core model
    void FromConfig(const multiseat::Config& c); // core model -> App state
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
    std::unordered_map<uint32_t, int> agentSeatOverride_; // agent session -> seat (-1 = none); absent = automatic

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

    // virtual input
    multiseat::VInputClient vinput_;
    multiseat::VInputState vinputState_ = multiseat::VInputState::NotInstalled;
    std::vector<MSVI_DEVICE_INFO> vinputDevices_;
    ULONG vinputSelected_ = 0;
    int vinputNewIndex_ = 1;
    char vinputText_[256] = "Hello from the Splitseat virtual keyboard!";
    char vinputCombo_[64] = "win+r";
    float vinputDelay_ = 3.0f;
    int vinputStep_ = 8;
    multiseat::PadState vinputPad_;        // what the selected pad sends (sent when it changes)
    multiseat::PadState vinputPadSent_;
    ULONG vinputPadId_ = 0;                // the pad vinputPad_ belongs to
    uint16_t vinputPadLatched_ = 0;        // buttons held by a right-click
    bool vinputPadDirty_ = false;
    double vinputNextRefresh_ = 0;
    std::string vinputError_;              // last UI-thread error
    std::thread vinputWorker_;
    std::atomic<bool> vinputBusy_{ false };
    std::atomic<bool> vinputCancel_{ false };
    std::atomic<double> vinputRunAt_{ 0 };  // ImGui time when the pending action fires
    std::mutex vinputStatusMutex_;
    std::string vinputStatus_;             // worker's last result

    struct ID3D11Device* d3dDevice_ = nullptr;
    struct ID3D11DeviceContext* d3dContext_ = nullptr;
    multiseat::DisplayLayout layout_;
    int selectedView_ = -1;
    struct DragState {
        int view = -1;
        int handle = 0;          // 0 = move, else bitmask: 1 left, 2 right, 4 top, 8 bottom
        ImVec2 startMouse;
        multiseat::DisplayView start;
    } drag_;
    std::unique_ptr<struct CompositorLink> compositor_;
    std::unique_ptr<struct PreviewSet> previews_;
    bool livePreview_ = true;
    bool snap_ = true;
    bool layoutSendPending_ = false;
    double layoutSentAt_ = 0;
    double nextMonitorRefresh_ = 0;
    std::vector<HANDLE> testSources_;       // MultiseatTestSource processes we started
    std::vector<multiseat::SeatMonitorSpec> testSpecs_[multiseat::kMaxSeats]; // what they publish
    std::vector<multiseat::SeatMonitorSpec> testWanted_[multiseat::kMaxSeats];
    double testChangedAt_ = 0;
    void StartTestSources();
    void StopTestSources();
    // ---- Multiseat on/off (app_displays.cpp)
public:
    // The most frames a second this window draws (ini FrameLimit); 0 = one per monitor refresh (vsync).
    int FrameLimit() const { return frameLimit_; }
    bool ConfirmExit();                     // closing while on: turn everything off (false = cancelled)
private:
    void DrawPowerSwitch();                 // in the menu bar
    void DrawFocusSwitch();                 // in the menu bar: who has this PC's keyboard and mouse
    int Focus() const;                      // where the keyboards and mice go (multiseat::kFocus*, or a seat)
    int focusSent_ = -1;                    // last focus sent to the compositor
    // Seat screens hidden (the Desktop gets every keyboard and mouse) and the shortcuts.
public:
    void OnHotkey(int id);                  // WM_HOTKEY (fallback for keyboards the input filter is not on)
private:
    bool ViewsHidden() const;
    void ToggleViews();
    void UpdateHotkeys();                   // (re)register the shortcuts on our window
    void DrawScreensSwitch();               // in the menu bar
    void DrawShortcutsPopup();
    void DrawViewsToast();                  // ImGui notice in this window when screens hide/show
    std::string hotkeyViews_ = multiseat::kDefaultHotkeyViews, hotkeyNext_ = multiseat::kDefaultHotkeyNext;
    std::string hotkeyDesk_ = multiseat::kDefaultHotkeyDesk; // filter only (it needs to know the keyboard)
    std::string registeredViews_, registeredNext_;
    bool localHidden_ = false;              // without the service (compositor only)
    int hiddenSent_ = -1;                   // last hidden state sent to the compositor
    int toastHidden_ = -1;                  // last hidden state the ImGui toast saw
    double toastAt_ = -100;
    ScreenNotice notice_;
    std::string defaultOutput_;             // Windows' default playback device (shared by every seat for now)
    double nextOutputCheck_ = 0;
    // Notices on the seat screens (view_notice.h): where the keyboards and mice go after a KVM
    // switch, and the shortcuts when the screens appear.
    void UpdateViewNotices(double now);
    void AddFocusNotices(std::vector<ViewNotices::Item>& items, double now);
    std::string FocusName(int focus) const; // "Each to its own seat", "All to Seat 2", ...
    ViewNotices viewNotices_;
    bool viewHints_ = true;                 // also when Multiseat turns on and the screens are shown again
    int noticeFocus_ = -2, noticeHidden_ = -1; // last seen (-2 = off)
    double noticeFocusAt_ = -10;            // when the focus last changed
    double noticeUntil_ = 0, noticeLength_ = 1;
    // Shared desks: a notice on the seats a desk moved between.
    std::vector<int> noticeDeskTurns_;      // last seen turns (empty = not yet)
    struct DeskNotice { int desk, from, to; double until; };
    std::vector<DeskNotice> deskNotices_;
    bool openShortcuts_ = false;
    int capturing_ = -1;                    // shortcut being recorded: 0 = show/hide, 1 = next seat, 2 = shared desk
    std::string captureError_;
    // Seat accounts and passwords (Seats window)
    void DrawSeatAccount(struct Seat& seat, int s);
    void DrawAccountPopups();
    int passwordSeat_ = -1, newAccountSeat_ = -1;
    bool openPasswordPopup_ = false, openNewAccountPopup_ = false;
    char pwBuf_[128] = {}, pw2Buf_[128] = {}, nameBuf_[32] = {};
    std::string accountPopupError_;
    void TurnOn();
    void TurnOff();
    bool IsOn() const;
    std::string SourceAccount(int seat) const; // what the compositor shows for a seat (test pattern when simulating)
    bool simulate_ = false;                 // test patterns instead of seat sessions (nothing saved)
    bool keepAbove_ = false;                // the editor stays above the compositor's views (View menu; remembered)
    HWND editorSent_ = (HWND)-1;            // last editor window sent to the compositor
    bool localOn_ = false;                  // turned on without a service (compositor/simulation only)
    bool confirmOff_ = false;               // open the "turn off?" popup
    bool showDemo_ = false;
    bool resetLayout_ = false;
    double nextSystemRefresh_ = 0;
};
