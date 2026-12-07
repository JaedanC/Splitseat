#include "probes.h"

#include <setupapi.h>
#include <cfgmgr32.h>
#include <initguid.h> // instantiate DEVPKEY_* definitions
#include <devpkey.h>
#include <objbase.h>
#include <algorithm>
#include <cstdlib>

std::string Utf8(const wchar_t* w, size_t len)
{
    if (!w || len == 0) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, (int)len, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, (int)len, s.data(), n, nullptr, nullptr);
    return s;
}
std::string Utf8(const std::wstring& w) { return Utf8(w.c_str(), w.size()); }

std::string ToUpper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)toupper(c); });
    return s;
}

const char* DeviceKindName(DeviceKind k)
{
    switch (k) {
    case DeviceKind::Controller: return "Controller";
    case DeviceKind::RootHub:    return "Root hub";
    case DeviceKind::Hub:        return "Hub";
    case DeviceKind::UsbDevice:  return "USB device";
    case DeviceKind::Keyboard:   return "Keyboard";
    case DeviceKind::Mouse:      return "Mouse";
    case DeviceKind::Hid:        return "HID";
    case DeviceKind::Gamepad:    return "Gamepad";
    case DeviceKind::Audio:      return "Audio";
    case DeviceKind::Monitor:    return "Monitor";
    case DeviceKind::Display:    return "Display adapter";
    default:                     return "Device";
    }
}

int DeviceTree::Find(const std::string& instanceId) const
{
    auto it = byId.find(ToUpper(instanceId));
    return it == byId.end() ? -1 : it->second;
}

static std::wstring GetStringProp(HDEVINFO set, SP_DEVINFO_DATA& data, const DEVPROPKEY& key)
{
    DEVPROPTYPE type = 0;
    DWORD size = 0;
    SetupDiGetDevicePropertyW(set, &data, &key, &type, nullptr, 0, &size, 0);
    if (size == 0) return {};
    std::vector<BYTE> buf(size);
    if (!SetupDiGetDevicePropertyW(set, &data, &key, &type, buf.data(), size, nullptr, 0)) return {};
    if (type == DEVPROP_TYPE_STRING || type == DEVPROP_TYPE_STRING_LIST)
        return std::wstring((const wchar_t*)buf.data()); // first entry of a list
    if (type == DEVPROP_TYPE_GUID) {
        wchar_t g[64] = {};
        StringFromGUID2(*(const GUID*)buf.data(), g, 64);
        return g;
    }
    return {};
}

static bool IsRelevantClass(const std::string& cls)
{
    static const char* kClasses[] = { "Keyboard", "Mouse", "HIDClass", "USB", "USBDevice", "AudioEndpoint",
                                      "MEDIA", "Monitor", "Display", "XnaComposite", "XboxComposite", "Bluetooth" };
    for (const char* c : kClasses)
        if (_stricmp(cls.c_str(), c) == 0) return true;
    return false;
}

static DeviceKind Classify(const DeviceNode& n)
{
    const std::string id = n.instanceId;
    const std::string svc = ToUpper(n.service);
    const std::string nameU = ToUpper(n.name);
    if (n.className == "Keyboard") return DeviceKind::Keyboard;
    if (n.className == "Mouse") return DeviceKind::Mouse;
    if (n.className == "XnaComposite" || n.className == "XboxComposite" || nameU.find("GAME CONTROLLER") != std::string::npos ||
        nameU.find("XBOX") != std::string::npos)
        return DeviceKind::Gamepad;
    if (n.className == "AudioEndpoint" || n.className == "MEDIA") return DeviceKind::Audio;
    if (n.className == "Monitor") return DeviceKind::Monitor;
    if (n.className == "Display") return DeviceKind::Display;
    if (id.rfind("USB\\ROOT_HUB", 0) == 0) return DeviceKind::RootHub;
    if (svc == "USBHUB3" || svc == "USBHUB" || svc == "USBHUB20") return DeviceKind::Hub;
    if (svc == "USBXHCI" || svc == "USBEHCI" || svc == "USBOHCI" || svc == "USBUHCI") return DeviceKind::Controller;
    if (n.className == "HIDClass") return DeviceKind::Hid;
    if (id.rfind("USB\\", 0) == 0) return DeviceKind::UsbDevice;
    return DeviceKind::Other;
}

// Windows generates instance IDs containing '&' when a USB device reports no
// usable serial; a real serial lets the device keep its identity on any port.
static bool InstanceHasSerial(const std::string& id)
{
    if (id.rfind("USB\\VID_", 0) != 0) return false;
    size_t slash = id.find_last_of('\\');
    if (slash == std::string::npos) return false;
    const std::string tail = id.substr(slash + 1);
    const std::string mid = id.substr(0, slash);
    return !tail.empty() && tail.find('&') == std::string::npos && mid.find("&MI_") == std::string::npos;
}

// VID/PID, model key and USB port number from the instance ID and location path.
static void ParseIdentity(DeviceNode& n)
{
    const std::string& id = n.instanceId;
    size_t v = id.find("VID_"), p = id.find("PID_");
    if (v != std::string::npos && p != std::string::npos && v + 8 <= id.size() && p + 8 <= id.size())
        n.vidPid = id.substr(v + 4, 4) + ":" + id.substr(p + 4, 4);
    if (id.rfind("USB\\VID_", 0) == 0) {
        size_t slash = id.find('\\', 4);
        n.hardwareKey = id.substr(0, slash);
    }
    size_t u = n.locationPath.rfind("#USB(");
    if (u != std::string::npos) n.port = atoi(n.locationPath.c_str() + u + 5);
}

DeviceTree EnumerateDevices()
{
    DeviceTree tree;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return tree;

    std::vector<std::string> parentIds;
    SP_DEVINFO_DATA data{ sizeof(data) };
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &data); ++i) {
        wchar_t idBuf[MAX_DEVICE_ID_LEN] = {};
        if (!SetupDiGetDeviceInstanceIdW(set, &data, idBuf, MAX_DEVICE_ID_LEN, nullptr)) continue;

        DeviceNode n;
        n.instanceId = ToUpper(Utf8(idBuf));
        std::wstring name = GetStringProp(set, data, DEVPKEY_Device_FriendlyName);
        if (name.empty()) name = GetStringProp(set, data, DEVPKEY_Device_DeviceDesc);
        n.name = Utf8(name);
        n.className = Utf8(GetStringProp(set, data, DEVPKEY_Device_Class));
        n.service = Utf8(GetStringProp(set, data, DEVPKEY_Device_Service));
        n.locationPath = Utf8(GetStringProp(set, data, DEVPKEY_Device_LocationPaths));
        n.containerId = Utf8(GetStringProp(set, data, DEVPKEY_Device_ContainerId));
        n.product = Utf8(GetStringProp(set, data, DEVPKEY_Device_BusReportedDeviceDesc));
        ParseIdentity(n);
        n.kind = Classify(n);
        n.hasSerial = InstanceHasSerial(n.instanceId);
        n.relevant = IsRelevantClass(n.className);

        parentIds.push_back(ToUpper(Utf8(GetStringProp(set, data, DEVPKEY_Device_Parent))));
        tree.byId[n.instanceId] = (int)tree.nodes.size();
        tree.nodes.push_back(std::move(n));
    }
    SetupDiDestroyDeviceInfoList(set);

    for (size_t i = 0; i < tree.nodes.size(); ++i) {
        auto it = tree.byId.find(parentIds[i]);
        if (it != tree.byId.end()) {
            tree.nodes[i].parent = it->second;
            tree.nodes[it->second].children.push_back((int)i);
        }
    }
    // Ancestors of relevant devices are relevant too (controllers, hubs, composites).
    for (size_t i = 0; i < tree.nodes.size(); ++i) {
        if (!tree.nodes[i].relevant) continue;
        for (int p = tree.nodes[i].parent; p >= 0 && !tree.nodes[p].relevant; p = tree.nodes[p].parent)
            tree.nodes[p].relevant = true;
    }
    for (size_t i = 0; i < tree.nodes.size(); ++i)
        if (tree.nodes[i].parent < 0) tree.roots.push_back((int)i);

    auto byName = [&](int a, int b) { return tree.nodes[a].name < tree.nodes[b].name; };
    for (auto& n : tree.nodes) std::sort(n.children.begin(), n.children.end(), byName);
    return tree;
}

std::string InterfacePathToInstanceId(const std::wstring& path)
{
    std::wstring p = path;
    if (p.rfind(L"\\\\?\\", 0) == 0 || p.rfind(L"\\??\\", 0) == 0) p = p.substr(4);
    size_t guid = p.rfind(L"#{");
    if (guid != std::wstring::npos) p = p.substr(0, guid);
    std::replace(p.begin(), p.end(), L'#', L'\\');
    return ToUpper(Utf8(p));
}
