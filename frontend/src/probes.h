// Local probes of the machine. In the final design these run inside the
// service / seat agents and arrive over IPC; for the first pass the frontend
// queries them directly so the views show real data.
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

std::string Utf8(const std::wstring& w);
std::string Utf8(const wchar_t* w, size_t len);
std::string ToUpper(std::string s);

// ---------------------------------------------------------------- devices
enum class DeviceKind { Other, Controller, RootHub, Hub, UsbDevice, Keyboard, Mouse, Hid, Gamepad, Audio, Monitor, Display };
const char* DeviceKindName(DeviceKind k);

struct DeviceNode {
    std::string instanceId;    // upper-cased PnP instance ID
    std::string name;          // friendly name or description
    std::string product;       // USB product string (DEVPKEY_Device_BusReportedDeviceDesc), often far more useful
    std::string vidPid;        // "046D:C08B" for USB/HID devices
    std::string hardwareKey;   // "USB\VID_046D&PID_C08B": same model on any port
    int port = 0;              // last USB(n) of the location path, 0 = unknown
    std::string className;     // setup class, e.g. "Keyboard"
    std::string service;       // driver service, e.g. "kbdhid"
    std::string locationPath;  // first DEVPKEY_Device_LocationPaths entry
    std::string containerId;
    DeviceKind kind = DeviceKind::Other;
    bool hasSerial = false;    // instance ID last segment is a real serial
    bool relevant = false;     // relevant class or ancestor of one
    int parent = -1;
    std::vector<int> children;
};

struct DeviceTree {
    std::vector<DeviceNode> nodes;
    std::vector<int> roots;
    std::unordered_map<std::string, int> byId;
    int Find(const std::string& instanceId) const;
};

DeviceTree EnumerateDevices();
// "\\?\HID#VID_..#7&..#{guid}" -> "HID\VID_..\7&.." (upper-cased)
std::string InterfacePathToInstanceId(const std::wstring& path);

// --------------------------------------------------------------- raw input
struct RawDeviceStats {
    std::string instanceId;
    std::string type;          // Keyboard / Mouse / HID
    uint64_t events = 0;
    double lastEventTime = 0;  // ImGui time
    std::string last;          // human-readable last event
};

struct RawInputMonitor {
    std::unordered_map<HANDLE, RawDeviceStats> devices;
    std::vector<std::string> log; // recent events, newest last
    // Set when a key-down / button-down arrives; consumed by the pairing flow.
    std::string lastPressInstanceId;
    bool pressPending = false;

    bool Register(HWND hwnd);
    void OnInput(HRAWINPUT h, double now);
    void OnDeviceChange(WPARAM arrival, HANDLE h);
};
extern RawInputMonitor g_rawInput;

// ---------------------------------------------------------------- sessions
struct SessionInfo {
    DWORD id = 0;
    std::string station, user, state;
};
std::vector<SessionInfo> EnumerateSessions();
DWORD CurrentSessionId();

// ---------------------------------------------------------------- network
struct AdapterAddr { std::string adapter, ip; };
struct NetAdapter {
    std::string name, description, mac;
    std::vector<std::string> ipv4;
    bool up = false, dhcp = false;
    bool wifi = false, ethernet = false;
    bool hyperVNic = false;     // "Hyper-V Virtual Ethernet Adapter" (a vEthernet on a Hyper-V switch)
    bool defaultSwitch = false; // "vEthernet (Default Switch)": NAT, not reachable from the LAN
};
struct HyperVStatus {
    bool hypervisorRunning = false; // CPUID hypervisor bit (also set by VBS / WSL2 / Docker)
    bool vmmsInstalled = false;     // Hyper-V Virtual Machine Management: the Hyper-V role itself
    bool vmmsRunning = false;
    bool vmswitchInstalled = false; // Hyper-V Extensible Virtual Switch driver
    bool hcsInstalled = false;      // Host Compute Service (Virtual Machine Platform: WSL2/Docker)
};
std::vector<NetAdapter> EnumerateAdapters();
HyperVStatus QueryHyperV();
struct SocketEntry {
    bool tcp = true;
    std::string localIp;
    uint16_t port = 0;
    DWORD pid = 0, session = 0;
    std::string process;
};
std::vector<AdapterAddr> EnumerateIPv4Addresses();

// ---------------------------------------------------------------- monitors
struct MonitorInfo {
    int number = 0;          // Windows display number, from "\\.\DISPLAYn" (matches Settings > Display)
    std::string gdiName;     // "\\.\DISPLAY1"
    std::string instanceId;  // monitor's PnP instance ID, matches DeviceTree ("DISPLAY\...")
    std::string adapter;     // GPU driving it
    RECT rect{};             // desktop coordinates
    bool primary = false;
};
std::vector<MonitorInfo> EnumerateMonitors();
std::vector<SocketEntry> EnumerateListeningSockets();

// ----------------------------------------------------------- named objects
struct NamedObject { std::string name, type; };
// Lists an object-manager directory, e.g. L"\\BaseNamedObjects".
// Returns false (and sets err) if the directory could not be opened.
bool EnumerateObjectDirectory(const std::wstring& dir, std::vector<NamedObject>& out, std::string& err);
