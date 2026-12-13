#include "audio_probe.h"
#include "probes.h"

#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <audioclient.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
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

} // namespace audio
