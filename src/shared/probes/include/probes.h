// Probes of the machine: device tree, sessions, network, monitors, named
// objects. Shared by the frontend (machine-wide views) and the seat agent
// (ground truth from inside a seat's session).
#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <multiseat/strings.h>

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
    std::vector<int> prefix;    // ipv4[i]'s subnet prefix length
    std::string gateway;        // first IPv4 default gateway ("" = none)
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
    int refreshHz = 60;      // current refresh rate
};
// The refresh rate of the monitor containing a desktop point (the nearest one), 60 if unknown.
int MonitorRefreshAt(const std::vector<MonitorInfo>& monitors, POINT pt);
std::vector<MonitorInfo> EnumerateMonitors();
std::vector<SocketEntry> EnumerateListeningSockets();

// ----------------------------------------------------------- named objects
struct NamedObject { std::string name, type; };
// Lists an object-manager directory, e.g. L"\\BaseNamedObjects".
// Returns false (and sets err) if the directory could not be opened.
bool EnumerateObjectDirectory(const std::wstring& dir, std::vector<NamedObject>& out, std::string& err);
