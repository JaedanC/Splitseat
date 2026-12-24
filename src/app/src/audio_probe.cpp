#include "audio_probe.h"
#include "probes.h"

#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

namespace audio {
namespace {

std::mutex g_mutex;
std::set<std::string> g_playing;
std::string g_lastError;

constexpr const char* kPrefix = "SWD\\MMDEVAPI\\";

template <class T> void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

void SetError(const std::string& e)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_lastError = e;
}

std::string HrText(const char* what, HRESULT hr)
{
    char b[128];
    if (hr == AUDCLNT_E_DEVICE_IN_USE) snprintf(b, sizeof(b), "%s: device is in exclusive use by another app", what);
    else if (hr == AUDCLNT_E_DEVICE_INVALIDATED) snprintf(b, sizeof(b), "%s: device was removed", what);
    else snprintf(b, sizeof(b), "%s failed (0x%08lX)", what, (unsigned long)hr);
    return b;
}

// Three rising notes (C6, E6, G6) with a soft attack and exponential decay:
// short, distinctive, and not unpleasant at moderate volume.
float ChimeSample(double t)
{
    static const double kNotes[] = { 1046.5, 1318.5, 1568.0 };
    constexpr double kNoteLen = 0.17, kTail = 0.35;
    float s = 0.0f;
    for (int i = 0; i < 3; ++i) {
        const double nt = t - i * kNoteLen;
        if (nt < 0 || nt > kNoteLen + kTail) continue;
        const double attack = std::min(1.0, nt / 0.008);
        const double env = attack * std::exp(-nt * 7.0);
        s += (float)(env * std::sin(2.0 * 3.14159265358979 * kNotes[i] * nt));
    }
    return s * 0.28f;
}
constexpr double kChimeSeconds = 0.17 * 2 + 0.17 + 0.35;

void Play(std::string instanceId)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    IMMDeviceCollection* list = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    IAudioRenderClient* render = nullptr;
    WAVEFORMATEX* wf = nullptr;
    HRESULT hr = S_OK;

    // The tree's instance IDs are upper-cased; endpoint IDs are not, so match
    // case-insensitively against the live endpoint list rather than GetDevice().
    const std::string wanted = ToUpper(instanceId.substr(strlen(kPrefix)));
    UINT count = 0;
    std::vector<float> chunk;
    UINT32 bufferFrames = 0;
    bool isFloat = false;
    int bits = 0, channels = 0, rate = 0;
    UINT64 total = 0, written = 0;

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) { SetError(HrText("Audio enumerator", hr)); goto done; }
    hr = en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list);
    if (FAILED(hr)) { SetError(HrText("EnumAudioEndpoints", hr)); goto done; }
    list->GetCount(&count);
    for (UINT i = 0; i < count && !dev; ++i) {
        IMMDevice* d = nullptr;
        if (FAILED(list->Item(i, &d))) continue;
        LPWSTR id = nullptr;
        if (SUCCEEDED(d->GetId(&id)) && id) {
            if (ToUpper(Utf8(id)) == wanted) dev = d;
            CoTaskMemFree(id);
        }
        if (d != dev) d->Release();
    }
    if (!dev) { SetError("Speaker not found or not active (disabled or unplugged?)"); goto done; }

    hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client);
    if (FAILED(hr)) { SetError(HrText("Activate", hr)); goto done; }
    hr = client->GetMixFormat(&wf);
    if (FAILED(hr)) { SetError(HrText("GetMixFormat", hr)); goto done; }
    channels = wf->nChannels;
    rate = (int)wf->nSamplesPerSec;
    bits = wf->wBitsPerSample;
    // Extensible formats carry the real format tag in SubFormat.Data1.
    isFloat = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
              (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((WAVEFORMATEXTENSIBLE*)wf)->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT);
    if (!(isFloat && bits == 32) && !(!isFloat && (bits == 16 || bits == 32))) {
        SetError("Unsupported mix format (" + std::to_string(bits) + "-bit)");
        goto done;
    }

    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2000000 /* 200 ms */, 0, wf, nullptr);
    if (FAILED(hr)) { SetError(HrText("Initialize", hr)); goto done; }
    client->GetBufferSize(&bufferFrames);
    hr = client->GetService(IID_PPV_ARGS(&render));
    if (FAILED(hr)) { SetError(HrText("GetService", hr)); goto done; }

    total = (UINT64)(kChimeSeconds * rate);
    client->Start();
    while (written < total) {
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding))) break;
        UINT32 avail = bufferFrames - padding;
        if (avail > total - written) avail = (UINT32)(total - written);
        if (avail == 0) { Sleep(5); continue; }
        BYTE* data = nullptr;
        if (FAILED(render->GetBuffer(avail, &data))) break;
        for (UINT32 f = 0; f < avail; ++f) {
            const float v = ChimeSample((double)(written + f) / rate);
            for (int c = 0; c < channels; ++c) {
                const size_t k = (size_t)f * channels + c;
                if (isFloat) ((float*)data)[k] = v;
                else if (bits == 16) ((int16_t*)data)[k] = (int16_t)(v * 32767.0f);
                else ((int32_t*)data)[k] = (int32_t)(v * 2147483647.0f);
            }
        }
        render->ReleaseBuffer(avail, 0);
        written += avail;
        Sleep(10);
    }
    // Let the tail drain before stopping.
    for (int i = 0; i < 50; ++i) {
        UINT32 padding = 0;
        if (FAILED(client->GetCurrentPadding(&padding)) || padding == 0) break;
        Sleep(10);
    }
    client->Stop();
    SetError("");

done:
    if (wf) CoTaskMemFree(wf);
    SafeRelease(render);
    SafeRelease(client);
    SafeRelease(dev);
    SafeRelease(list);
    SafeRelease(en);
    CoUninitialize();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_playing.erase(instanceId);
}

} // namespace

bool IsRenderEndpoint(const std::string& instanceId)
{
    return instanceId.rfind(std::string(kPrefix) + "{0.0.0.", 0) == 0;
}

void PlayChime(const std::string& instanceId)
{
    if (!IsRenderEndpoint(instanceId)) return;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_playing.insert(instanceId).second) return; // already playing
    }
    std::thread(Play, instanceId).detach();
}

bool IsPlaying(const std::string& instanceId)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_playing.count(instanceId) > 0;
}

std::string LastError()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_lastError;
}

std::string DefaultOutputName()
{
    std::string out;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return out;
    IMMDevice* dev = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev))) {
        IPropertyStore* props = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) out = Utf8(v.pwszVal);
            PropVariantClear(&v);
            props->Release();
        }
        dev->Release();
    }
    en->Release();
    return out;
}

bool IsCaptureEndpoint(const std::string& instanceId)
{
    return instanceId.rfind(std::string(kPrefix) + "{0.0.1.", 0) == 0;
}

// ------------------------------------------------------------------ levels

namespace {

struct Meter {
    IMMDevice* device = nullptr;
    IAudioMeterInformation* meter = nullptr;
    IAudioClient* client = nullptr;          // a recording kept open so a microphone's meter moves
    IAudioCaptureClient* capture = nullptr;
    void Release()
    {
        if (client) client->Stop();
        SafeRelease(capture);
        SafeRelease(client);
        SafeRelease(meter);
        SafeRelease(device);
    }
};

std::mutex g_levelMutex;
std::vector<std::string> g_watch, g_listen; // upper-cased instance IDs
std::unordered_map<std::string, float> g_levels;
bool g_levelThread = false;

void StartListening(Meter& m)
{
    if (m.client || !m.device) return;
    if (FAILED(m.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&m.client))) return;
    WAVEFORMATEX* wf = nullptr;
    if (SUCCEEDED(m.client->GetMixFormat(&wf)) &&
        SUCCEEDED(m.client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0, wf, nullptr)) &&
        SUCCEEDED(m.client->GetService(IID_PPV_ARGS(&m.capture))))
        m.client->Start();
    else {
        SafeRelease(m.capture);
        SafeRelease(m.client);
    }
    if (wf) CoTaskMemFree(wf);
}

void Drain(Meter& m)
{
    if (!m.capture) return;
    UINT32 frames = 0;
    while (SUCCEEDED(m.capture->GetNextPacketSize(&frames)) && frames) {
        BYTE* data = nullptr;
        DWORD flags = 0;
        if (FAILED(m.capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
        m.capture->ReleaseBuffer(frames);
    }
}

void LevelThread()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::unordered_map<std::string, Meter> meters;
    std::unordered_map<std::string, IMMDevice*> byId; // live endpoints, refreshed every few seconds
    IMMDeviceEnumerator* en = nullptr;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    ULONGLONG nextScan = 0;
    for (;;) {
        std::vector<std::string> watch, listen;
        {
            std::lock_guard<std::mutex> lock(g_levelMutex);
            watch = g_watch;
            listen = g_listen;
        }
        const ULONGLONG now = GetTickCount64();
        if (en && now >= nextScan) {
            nextScan = now + 3000;
            for (auto& [id, d] : byId) d->Release();
            byId.clear();
            IMMDeviceCollection* list = nullptr;
            if (SUCCEEDED(en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &list))) {
                UINT count = 0;
                list->GetCount(&count);
                for (UINT i = 0; i < count; ++i) {
                    IMMDevice* d = nullptr;
                    LPWSTR wid = nullptr;
                    if (SUCCEEDED(list->Item(i, &d)) && SUCCEEDED(d->GetId(&wid))) {
                        byId[ToUpper(Utf8(wid))] = d;
                        d = nullptr;
                    }
                    if (wid) CoTaskMemFree(wid);
                    SafeRelease(d);
                }
                list->Release();
            }
            // Endpoints that went away: their meters go too.
            for (auto it = meters.begin(); it != meters.end();)
                if (!byId.count(it->first.substr(strlen(kPrefix)))) { it->second.Release(); it = meters.erase(it); }
                else ++it;
        }
        std::unordered_map<std::string, float> levels;
        for (const std::string& id : watch) {
            Meter& m = meters[id];
            if (!m.meter) {
                auto d = byId.find(id.substr(strlen(kPrefix)));
                if (d == byId.end()) continue;
                m.device = d->second;
                m.device->AddRef();
                if (FAILED(m.device->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, (void**)&m.meter))) { m.Release(); continue; }
            }
            const bool wantListen = std::find(listen.begin(), listen.end(), id) != listen.end();
            if (wantListen) { StartListening(m); Drain(m); }
            else if (m.client) { m.client->Stop(); SafeRelease(m.capture); SafeRelease(m.client); }
            float peak = 0;
            if (SUCCEEDED(m.meter->GetPeakValue(&peak))) levels[id] = peak;
        }
        // Meters nobody watches any more.
        for (auto it = meters.begin(); it != meters.end();)
            if (std::find(watch.begin(), watch.end(), it->first) == watch.end()) { it->second.Release(); it = meters.erase(it); }
            else ++it;
        {
            std::lock_guard<std::mutex> lock(g_levelMutex);
            g_levels = std::move(levels);
        }
        Sleep(66);
    }
}

} // namespace

void WatchLevels(const std::vector<std::string>& endpoints, const std::vector<std::string>& listen)
{
    std::lock_guard<std::mutex> lock(g_levelMutex);
    g_watch.clear();
    for (auto& e : endpoints) g_watch.push_back(ToUpper(e));
    g_listen.clear();
    for (auto& e : listen) g_listen.push_back(ToUpper(e));
    if (!g_levelThread) {
        g_levelThread = true;
        std::thread(LevelThread).detach();
    }
}

float Level(const std::string& instanceId)
{
    std::lock_guard<std::mutex> lock(g_levelMutex);
    auto it = g_levels.find(ToUpper(instanceId));
    return it == g_levels.end() ? 0.0f : it->second;
}

// ------------------------------------------------------------------ device volume

namespace {

// UI thread only. Each endpoint's IAudioEndpointVolume, looked up again every few seconds (an
// unplugged device, or a new default output).
struct VolumeEntry {
    IAudioEndpointVolume* vol = nullptr;
    ULONGLONG resolved = 0;
};
std::unordered_map<std::string, VolumeEntry> g_volumes;

IAudioEndpointVolume* VolumeOf(const std::string& instanceId)
{
    const std::string key = ToUpper(instanceId);
    VolumeEntry& e = g_volumes[key];
    const ULONGLONG now = GetTickCount64();
    if (e.resolved && now - e.resolved < 3000) return e.vol;
    SafeRelease(e.vol);
    e.resolved = now;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return nullptr;
    IMMDevice* dev = nullptr;
    if (key.empty()) {
        en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev);
    } else if (key.rfind(kPrefix, 0) == 0) {
        // Endpoint IDs are not upper-case: match against the live list (as Play does).
        const std::string wanted = key.substr(strlen(kPrefix));
        IMMDeviceCollection* list = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list))) {
            UINT count = 0;
            list->GetCount(&count);
            for (UINT i = 0; i < count && !dev; ++i) {
                IMMDevice* d = nullptr;
                LPWSTR id = nullptr;
                if (FAILED(list->Item(i, &d))) continue;
                if (SUCCEEDED(d->GetId(&id)) && id && ToUpper(Utf8(id)) == wanted) dev = d;
                else d->Release();
                if (id) CoTaskMemFree(id);
            }
            list->Release();
        }
    }
    if (dev) {
        dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&e.vol);
        dev->Release();
    }
    en->Release();
    return e.vol;
}

} // namespace

float OutputVolume(const std::string& instanceId, bool* muted)
{
    if (muted) *muted = false;
    IAudioEndpointVolume* v = VolumeOf(instanceId);
    float level = 0;
    if (!v || FAILED(v->GetMasterVolumeLevelScalar(&level))) return -1;
    BOOL m = FALSE;
    if (muted && SUCCEEDED(v->GetMute(&m))) *muted = m != FALSE;
    return level;
}

bool SetOutputVolume(const std::string& instanceId, float level)
{
    IAudioEndpointVolume* v = VolumeOf(instanceId);
    if (!v) return false;
    if (level > 0) v->SetMute(FALSE, nullptr); // turning it up unmutes, as Windows' own slider does
    return SUCCEEDED(v->SetMasterVolumeLevelScalar(std::clamp(level, 0.0f, 1.0f), nullptr));
}

bool SetOutputMute(const std::string& instanceId, bool mute)
{
    IAudioEndpointVolume* v = VolumeOf(instanceId);
    return v && SUCCEEDED(v->SetMute(mute ? TRUE : FALSE, nullptr));
}

} // namespace audio
