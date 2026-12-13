#include "ground_truth.h"

#include <probes.h>
#include <multiseat/strings.h>

#include <setupapi.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <dxgi.h>
#include <xinput.h>
#include <algorithm>
#include <chrono>
#include <cstdio>

using namespace multiseat;

namespace {

// GUID_DEVINTERFACE_HID (hidclass.h), spelled out to avoid pulling in the DDK header.
const GUID kHidInterface = { 0x4D1E55B2, 0xF16F, 0x11CF, { 0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 } };

void RawInputDevices(Snapshot& s)
{
    UINT count = 0;
    GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST));
    std::vector<RAWINPUTDEVICELIST> list(count);
    if (count == 0 || GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST)) == (UINT)-1) return;
    for (UINT i = 0; i < count; ++i) {
        UINT len = 0;
        GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, nullptr, &len);
        std::wstring name(len, L'\0');
        if (len == 0 || GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, name.data(), &len) == (UINT)-1) continue;
        name.resize(wcslen(name.c_str()));
        SeenDevice d;
        d.kind = list[i].dwType == RIM_TYPEKEYBOARD ? SeenKind::RawKeyboard : list[i].dwType == RIM_TYPEMOUSE ? SeenKind::RawMouse : SeenKind::RawHid;
        d.instanceId = InterfacePathToInstanceId(name);
        s.devices.push_back(std::move(d));
    }
}

// Every HID interface present, and whether this session may open it. An open
// with zero access works even for keyboards/mice held by the system, so a
// refusal here is exactly what the device-access filter will produce for
// devices that belong to another seat.
void HidInterfaces(Snapshot& s)
{
    HDEVINFO set = SetupDiGetClassDevsW(&kHidInterface, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return;
    SP_DEVICE_INTERFACE_DATA iface{ sizeof(iface) };
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &kHidInterface, i, &iface); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, nullptr, 0, &need, nullptr);
        if (need == 0) continue;
        std::vector<BYTE> buf(need);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        SP_DEVINFO_DATA dev{ sizeof(dev) };
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, need, nullptr, &dev)) continue;

        SeenDevice d;
        d.kind = SeenKind::HidInterface;
        wchar_t id[MAX_DEVICE_ID_LEN] = {};
        if (SetupDiGetDeviceInstanceIdW(set, &dev, id, MAX_DEVICE_ID_LEN, nullptr)) d.instanceId = ToUpper(Utf8(id));
        wchar_t name[256] = {};
        if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_FRIENDLYNAME, nullptr, (BYTE*)name, sizeof(name), nullptr) ||
            SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_DEVICEDESC, nullptr, (BYTE*)name, sizeof(name), nullptr))
            d.name = Utf8(name);
        HANDLE h = CreateFileW(detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        } else {
            d.openable = false;
            d.openError = GetLastError();
        }
        s.devices.push_back(std::move(d));
    }
    SetupDiDestroyDeviceInfoList(set);
}

void AudioEndpoints(Snapshot& s)
{
    IMMDeviceEnumerator* en = nullptr;
    IMMDeviceCollection* list = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return;
    if (SUCCEEDED(en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &list))) {
        UINT count = 0;
        list->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(list->Item(i, &dev))) continue;
            LPWSTR id = nullptr;
            if (SUCCEEDED(dev->GetId(&id)) && id) {
                SeenDevice d;
                const std::string sid = Utf8(id);
                // Endpoint IDs look like "{0.0.0.00000000}.{guid}"; 0.0.0 = render, 0.0.1 = capture.
                d.kind = sid.rfind("{0.0.1.", 0) == 0 ? SeenKind::AudioCapture : SeenKind::AudioRender;
                d.instanceId = "SWD\\MMDEVAPI\\" + ToUpper(sid);
                IPropertyStore* props = nullptr;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
                    PROPVARIANT v;
                    PropVariantInit(&v);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) d.name = Utf8(v.pwszVal);
                    PropVariantClear(&v);
                    props->Release();
                }
                s.devices.push_back(std::move(d));
                CoTaskMemFree(id);
            }
            dev->Release();
        }
        list->Release();
    }
    en->Release();
}

void Displays(Snapshot& s)
{
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
    // Stop on any failure, not just DXGI_ERROR_NOT_FOUND: without a desktop
    // (e.g. an agent started over SSH or before logon) enumeration fails with
    // other errors and leaves the out-pointer null.
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(a, &adapter)) && adapter; ++a) {
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        IDXGIOutput* out = nullptr;
        for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, &out)) && out; ++o) {
            DXGI_OUTPUT_DESC od{};
            out->GetDesc(&od);
            char line[512];
            snprintf(line, sizeof(line), "%s  %ldx%ld  on %s", Utf8(od.DeviceName).c_str(),
                     od.DesktopCoordinates.right - od.DesktopCoordinates.left,
                     od.DesktopCoordinates.bottom - od.DesktopCoordinates.top, Utf8(ad.Description).c_str());
            s.displays.push_back(line);
            out->Release();
        }
        adapter->Release();
    }
    factory->Release();
}

} // namespace

Snapshot MeasureGroundTruth()
{
    Snapshot s;
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    s.sessionId = session;
    wchar_t user[256] = {}, domain[256] = {};
    DWORD n = 256;
    GetUserNameW(user, &n);
    GetEnvironmentVariableW(L"USERDOMAIN", domain, 256);
    s.user = Utf8(domain) + "\\" + Utf8(user);
    s.agentBuild = kBuildVersion;
    s.timeUnixMs = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();

    RawInputDevices(s);
    HidInterfaces(s);
    AudioEndpoints(s);
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE st{};
        if (XInputGetState(i, &st) == ERROR_SUCCESS) s.xinputMask |= (uint8_t)(1u << i);
    }
    Displays(s);
    for (auto& e : EnumerateListeningSockets())
        if (e.session == session) s.sockets.push_back({ e.tcp, e.localIp, e.port, e.process });

    // Stable order so unchanged ground truth produces an identical fingerprint.
    std::sort(s.devices.begin(), s.devices.end(), [](const SeenDevice& a, const SeenDevice& b) {
        return a.kind != b.kind ? a.kind < b.kind : a.instanceId < b.instanceId;
    });
    // Processes often hold several identical sockets (e.g. one mDNS socket per
    // adapter, all bound to 0.0.0.0:5353): keep one of each.
    auto key = [](const SeenSocket& k) { return std::make_tuple(k.port, k.localIp, k.tcp, k.process); };
    std::sort(s.sockets.begin(), s.sockets.end(), [&](const SeenSocket& a, const SeenSocket& b) { return key(a) < key(b); });
    s.sockets.erase(std::unique(s.sockets.begin(), s.sockets.end(), [&](const SeenSocket& a, const SeenSocket& b) { return key(a) == key(b); }),
                    s.sockets.end());
    return s;
}
