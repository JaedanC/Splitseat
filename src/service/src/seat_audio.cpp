#include "seat_audio.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>

#include <multiseat/config.h>
#include <multiseat/log.h>
#include <multiseat/strings.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>

using namespace multiseat;

namespace {

// MS-RDPEA message types (SNDPROLOG.msgType).
enum : uint8_t {
    SNDC_CLOSE = 0x01,
    SNDC_WAVE = 0x02,
    SNDC_SETVOLUME = 0x03,
    SNDC_SETPITCH = 0x04,
    SNDC_WAVECONFIRM = 0x05,
    SNDC_TRAINING = 0x06,
    SNDC_FORMATS = 0x07,
    SNDC_CRYPTKEY = 0x08,
    SNDC_WAVEENCRYPT = 0x09,
    SNDC_UDPWAVE = 0x0A,
    SNDC_UDPWAVELAST = 0x0B,
    SNDC_QUALITYMODE = 0x0C,
    SNDC_WAVE2 = 0x0D,
};
constexpr uint32_t TSSNDCAPS_ALIVE = 0x1, TSSNDCAPS_VOLUME = 0x2;
constexpr uint16_t HIGH_QUALITY = 0x0002;
constexpr uint16_t kClientVersion = 8; // Wave2 PDUs (one message per block)
constexpr uint32_t CHANNEL_FLAG_FIRST = 0x1, CHANNEL_FLAG_LAST = 0x2;

uint16_t U16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t U32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
void Put16(std::string& s, uint16_t v) { s.push_back((char)(v & 0xFF)); s.push_back((char)(v >> 8)); }
void Put32(std::string& s, uint32_t v) { Put16(s, (uint16_t)(v & 0xFFFF)); Put16(s, (uint16_t)(v >> 16)); }

std::string Hex(const uint8_t* p, size_t n, size_t max = 32)
{
    std::string s;
    char b[4];
    for (size_t i = 0; i < n && i < max; ++i) { snprintf(b, sizeof(b), "%02x ", p[i]); s += b; }
    if (n > max) s += "...";
    return s;
}

// One AUDIO_FORMAT (WAVEFORMATEX on the wire, with its extra bytes).
struct Format {
    WAVEFORMATEX wfx{};
    std::string extra;
    std::string Text() const
    {
        char b[96];
        snprintf(b, sizeof(b), "%s %lu Hz %u ch %u-bit", wfx.wFormatTag == WAVE_FORMAT_PCM ? "PCM" : "codec", wfx.nSamplesPerSec, wfx.nChannels,
                 wfx.wBitsPerSample);
        return b;
    }
};

std::string EndpointName(IMMDevice* dev)
{
    std::string out;
    IPropertyStore* props = nullptr;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) out = Utf8(std::wstring(v.pwszVal));
        PropVariantClear(&v);
        props->Release();
    }
    return out;
}

// WASAPI playback of one PCM format on one endpoint (shared mode, Windows converts the format).
class Player {
public:
    ~Player() { Close(); }
    // Opens the first active endpoint of 'candidates', or Windows' default output.
    bool Open(const std::vector<SeatAudio::Endpoint>& candidates, const WAVEFORMATEX& wfx, std::string& name, std::string& error)
    {
        Close();
        opened_ = -1;
        IMMDeviceEnumerator* en = nullptr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (FAILED(hr)) { error = "no audio service (" + std::to_string(hr) + ")"; return false; }
        IMMDevice* dev = nullptr;
        for (size_t i = 0; i < candidates.size(); ++i) {
            IMMDevice* d = nullptr;
            DWORD state = 0;
            if (SUCCEEDED(en->GetDevice(Wide(candidates[i].id).c_str(), &d)) && SUCCEEDED(d->GetState(&state)) && state == DEVICE_STATE_ACTIVE) {
                dev = d;
                opened_ = (int)i;
                break;
            }
            if (d) d->Release();
        }
        const bool fallback = !dev;
        if (fallback && FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) dev = nullptr;
        en->Release();
        if (!dev) { error = candidates.empty() ? "no output device" : "its sound device is not plugged in, and there is no default output"; return false; }
        name = EndpointName(dev) + (fallback && !candidates.empty() ? " (its own is not plugged in)" : "");
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client_);
        dev->Release();
        if (FAILED(hr)) { error = "cannot use " + name + " (" + std::to_string(hr) + ")"; return false; }
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 10000000 /* 1 s ceiling; the seat sound delay setting decides how much stays queued */, 0, &wfx, nullptr);
        if (FAILED(hr)) { error = "cannot play on " + name + " (Initialize " + std::to_string(hr) + ")"; Close(); return false; }
        client_->GetBufferSize(&bufferFrames_);
        if (FAILED(client_->GetService(IID_PPV_ARGS(&render_)))) { error = "no render client on " + name; Close(); return false; }
        client_->GetService(IID_PPV_ARGS(&volume_));
        blockAlign_ = wfx.nBlockAlign ? wfx.nBlockAlign : 4;
        samplesPerSec_ = wfx.nSamplesPerSec ? wfx.nSamplesPerSec : 48000;
        pcm16_ = wfx.wFormatTag == WAVE_FORMAT_PCM && wfx.wBitsPerSample == 16 && (wfx.nChannels == 1 || wfx.nChannels == 2);
        channels_ = wfx.nChannels;
        if (volume_) volume_->SetMasterVolume(level_, nullptr);
        return true;
    }
    void Close()
    {
        if (client_ && started_) client_->Stop();
        if (volume_) { volume_->Release(); volume_ = nullptr; }
        if (render_) { render_->Release(); render_ = nullptr; }
        if (client_) { client_->Release(); client_ = nullptr; }
        started_ = false;
    }
    bool IsOpen() const { return client_ != nullptr; }
    // Queues PCM; what does not fit is dropped (the server paces in real time, so that only
    // happens after a stall). Returns false if the device went away.
    // At most 'maxQueuedMs' of sound stays queued (the seat sound delay): what does not fit is
    // skipped, the oldest part of the block first, so the sound stays close to live (Windows sends
    // ~186 ms blocks, a few at once when it starts). Returns false if the device went away.
    bool Write(const uint8_t* data, size_t bytes, uint64_t& dropped, uint32_t maxQueuedMs)
    {
        if (!client_) return false;
        UINT32 padding = 0;
        if (FAILED(client_->GetCurrentPadding(&padding))) return false;
        const UINT32 limit = std::min<UINT32>(bufferFrames_, (UINT32)((uint64_t)samplesPerSec_ * maxQueuedMs / 1000));
        const UINT32 frames = (UINT32)(bytes / blockAlign_), room = limit > padding ? limit - padding : 0;
        const UINT32 n = std::min(frames, room);
        if (n) {
            BYTE* buf = nullptr;
            if (FAILED(render_->GetBuffer(n, &buf))) return false;
            const uint8_t* src = data + (size_t)(frames - n) * blockAlign_; // the newest n frames
            if (pcm16_ && (left_ != 1.0f || right_ != 1.0f)) {
                // A seat's volume and balance on speakers it shares (16-bit PCM, which is what
                // we ask Windows for).
                const int16_t* in = (const int16_t*)src;
                int16_t* out = (int16_t*)buf;
                const float mono = std::max(left_, right_);
                for (UINT32 f = 0; f < n; ++f)
                    for (UINT32 c = 0; c < channels_; ++c) {
                        const float g = channels_ == 1 ? mono : c == 0 ? left_ : right_;
                        out[f * channels_ + c] = (int16_t)std::clamp(in[f * channels_ + c] * g, -32768.0f, 32767.0f);
                    }
            } else {
                memcpy(buf, src, (size_t)n * blockAlign_);
            }
            render_->ReleaseBuffer(n, 0);
        }
        dropped += frames - n;
        if (!started_ && SUCCEEDED(client_->Start())) started_ = true;
        return true;
    }
    // Milliseconds of sound queued (for the wave confirmations' timestamps).
    uint32_t QueuedMs() const
    {
        UINT32 padding = 0;
        if (!client_ || FAILED(client_->GetCurrentPadding(&padding))) return 0;
        return (uint32_t)((uint64_t)padding * 1000 / samplesPerSec_);
    }
    // Which of Open's candidates is playing (-1: Windows' default output).
    int Opened() const { return opened_; }
    void SetGain(float left, float right) { left_ = std::clamp(left, 0.0f, 1.0f); right_ = std::clamp(right, 0.0f, 1.0f); }
    void SetVolume(float level)
    {
        level_ = std::clamp(level, 0.0f, 1.0f);
        if (volume_) volume_->SetMasterVolume(level_, nullptr);
    }

private:
    IAudioClient* client_ = nullptr;
    IAudioRenderClient* render_ = nullptr;
    ISimpleAudioVolume* volume_ = nullptr;
    UINT32 bufferFrames_ = 0, blockAlign_ = 4, samplesPerSec_ = 48000;
    bool started_ = false;
    float level_ = 1.0f;
    int opened_ = -1;
    bool pcm16_ = false;
    UINT32 channels_ = 2;
    float left_ = 1.0f, right_ = 1.0f;
};

} // namespace

// One audio channel of one seat session: the client side of MS-RDPEA, and the player.
class SeatAudio::Stream : public std::enable_shared_from_this<SeatAudio::Stream> {
public:
    Stream(SeatAudio* owner, int seat, uint32_t session, std::string channel, HANDLE pipe)
        : owner_(owner), seat_(seat), session_(session), channel_(std::move(channel)), pipe_(pipe)
    {
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        readEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        writeEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~Stream()
    {
        Stop();
        if (pipe_) CloseHandle(pipe_);
        CloseHandle(stop_);
        CloseHandle(readEvent_);
        CloseHandle(writeEvent_);
    }
    void Start() { thread_ = std::thread([self = shared_from_this()] { self->Run(); }); }
    void Stop()
    {
        SetEvent(stop_);
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
        else if (thread_.joinable()) thread_.detach();
    }
    bool Done() const { return done_; }
    void Fill(DriverReport::SeatAudioStatus& s) const
    {
        std::lock_guard<std::mutex> lock(mu_);
        s.seat = (uint8_t)seat_;
        s.session = session_;
        s.output = output_;
        s.state = state_;
        s.format = format_;
        s.error = error_;
        s.blocks = blocks_;
        s.droppedMs = (uint32_t)(samplesPerSec_ ? dropped_ * 1000 / samplesPerSec_ : 0);
        s.queuedMs = queuedMs_;
    }

private:
    void SetState(const std::string& state, const std::string& error = {})
    {
        bool changed;
        {
            std::lock_guard<std::mutex> lock(mu_);
            changed = state != state_ || error != error_;
            state_ = state;
            error_ = error;
        }
        if (changed) owner_->Changed();
    }

    bool ReadMessage(std::string& msg)
    {
        msg.assign(64 * 1024, '\0');
        size_t have = 0;
        for (;;) {
            OVERLAPPED ov{};
            ov.hEvent = readEvent_;
            ResetEvent(readEvent_);
            DWORD got = 0;
            BOOL ok = ReadFile(pipe_, msg.data() + have, (DWORD)(msg.size() - have), &got, &ov);
            DWORD err = ok ? 0 : GetLastError();
            if (!ok && err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { stop_, readEvent_ };
                if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) {
                    CancelIoEx(pipe_, &ov);
                    GetOverlappedResult(pipe_, &ov, &got, TRUE);
                    return false;
                }
                ok = GetOverlappedResult(pipe_, &ov, &got, FALSE);
                err = ok ? 0 : GetLastError();
            }
            have += got;
            if (ok) { msg.resize(have); return true; }
            if (err == ERROR_MORE_DATA) { msg.resize(msg.size() * 2); continue; }
            return false; // broken: the session ended or its audio endpoint closed the channel
        }
    }

    bool WriteMessage(const std::string& pdu)
    {
        std::string out;
        if (wrap_) { // the peer sends CHANNEL_PDU_HEADERs: answer the same way
            Put32(out, (uint32_t)pdu.size());
            Put32(out, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST);
        }
        out += pdu;
        OVERLAPPED ov{};
        ov.hEvent = writeEvent_;
        ResetEvent(writeEvent_);
        DWORD wrote = 0;
        if (WriteFile(pipe_, out.data(), (DWORD)out.size(), &wrote, &ov)) return true;
        if (GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(writeEvent_, 2000) != WAIT_OBJECT_0) { CancelIoEx(pipe_, &ov); return false; }
        return GetOverlappedResult(pipe_, &ov, &wrote, FALSE) != FALSE;
    }

    static std::string Pdu(uint8_t type, const std::string& body)
    {
        std::string s;
        s.push_back((char)type);
        s.push_back(0);
        Put16(s, (uint16_t)body.size());
        return s + body;
    }

    // Server Audio Formats and Version PDU: answer with the PCM formats we take (Windows
    // converts them to the device's), then the quality mode.
    void OnServerFormats(const uint8_t* p, size_t n)
    {
        if (n < 20) return;
        const uint16_t count = U16(p + 14), version = U16(p + 17);
        std::vector<Format> server;
        size_t at = 20;
        for (uint16_t i = 0; i < count && at + 18 <= n; ++i) {
            Format f;
            f.wfx.wFormatTag = U16(p + at);
            f.wfx.nChannels = U16(p + at + 2);
            f.wfx.nSamplesPerSec = U32(p + at + 4);
            f.wfx.nAvgBytesPerSec = U32(p + at + 8);
            f.wfx.nBlockAlign = U16(p + at + 12);
            f.wfx.wBitsPerSample = U16(p + at + 14);
            f.wfx.cbSize = U16(p + at + 16);
            if (at + 18 + f.wfx.cbSize > n) break;
            f.extra.assign((const char*)p + at + 18, f.wfx.cbSize);
            at += 18 + f.wfx.cbSize;
            server.push_back(f);
            Log("%s audio: server format %u: tag 0x%04x, %lu Hz, %u ch, %u-bit, %lu bytes/s", SeatLabel(seat_).c_str(), i, f.wfx.wFormatTag,
                f.wfx.nSamplesPerSec, f.wfx.nChannels, f.wfx.wBitsPerSample, f.wfx.nAvgBytesPerSec);
        }
        // Ours: plain PCM, 16-bit, mono or stereo; 48 kHz stereo first.
        formats_.clear();
        for (const Format& f : server)
            if (f.wfx.wFormatTag == WAVE_FORMAT_PCM && f.wfx.wBitsPerSample == 16 && (f.wfx.nChannels == 1 || f.wfx.nChannels == 2)) formats_.push_back(f);
        std::stable_sort(formats_.begin(), formats_.end(), [](const Format& a, const Format& b) {
            auto rank = [](const Format& f) { return (f.wfx.nSamplesPerSec == 48000 ? 0 : f.wfx.nSamplesPerSec == 44100 ? 1 : 2) * 2 + (f.wfx.nChannels == 2 ? 0 : 1); };
            return rank(a) < rank(b);
        });
        serverVersion_ = version;
        Log("%s audio (%s): server version %u offers %u formats, %zu usable (first: %s)", SeatLabel(seat_).c_str(), channel_.c_str(), version, count,
            formats_.size(), formats_.empty() ? "none" : formats_[0].Text().c_str());
        std::string body;
        Put32(body, TSSNDCAPS_ALIVE | TSSNDCAPS_VOLUME);
        Put32(body, 0xFFFFFFFF); // volume: full, both channels
        Put32(body, 0);          // pitch
        Put16(body, 0);          // no UDP
        Put16(body, (uint16_t)formats_.size());
        body.push_back(0);       // cLastBlockConfirmed
        Put16(body, kClientVersion);
        body.push_back(0);
        for (const Format& f : formats_) {
            Put16(body, f.wfx.wFormatTag);
            Put16(body, f.wfx.nChannels);
            Put32(body, f.wfx.nSamplesPerSec);
            Put32(body, f.wfx.nAvgBytesPerSec);
            Put16(body, f.wfx.nBlockAlign);
            Put16(body, f.wfx.wBitsPerSample);
            Put16(body, (uint16_t)f.extra.size());
            body += f.extra;
        }
        WriteMessage(Pdu(SNDC_FORMATS, body));
        if (version >= 6) {
            std::string q;
            Put16(q, HIGH_QUALITY);
            Put16(q, 0);
            WriteMessage(Pdu(SNDC_QUALITYMODE, q));
        }
        SetState(formats_.empty() ? "no usable format" : "ready");
    }

    // A block of sound (format index into our list).
    void OnWave(uint16_t timeStamp, uint16_t formatNo, uint8_t blockNo, const uint8_t* data, size_t bytes)
    {
        if (formatNo < formats_.size()) {
            const ULONGLONG now = GetTickCount64();
            // Every 2 s at most (and at once for a new format): follow assignment changes and
            // plugged-in devices, and retry a device that could not be opened.
            if (formatNo != playingFormat_ || now >= nextOutputCheck_) {
                nextOutputCheck_ = now + 2000;
                const auto outputs = owner_->Outputs(seat_);
                if (!player_.IsOpen() || formatNo != playingFormat_ || !(outputs == playingOutputs_)) {
                    std::string name, error;
                    const bool ok = player_.Open(outputs, formats_[formatNo].wfx, name, error);
                    playingFormat_ = formatNo;
                    playingOutputs_ = outputs;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        output_ = ok ? name : "";
                        format_ = formats_[formatNo].Text();
                        samplesPerSec_ = formats_[formatNo].wfx.nSamplesPerSec;
                    }
                    const std::string outcome = ok ? "playing on " + name : "cannot play: " + error;
                    if (outcome != lastOutcome_) Log("%s audio: %s", SeatLabel(seat_).c_str(), outcome.c_str());
                    lastOutcome_ = outcome;
                    SetState(ok ? "playing" : "error", ok ? "" : error);
                }
                // Volume and balance (shared speakers) follow the config without reopening.
                const int o = player_.Opened();
                if (o >= 0 && o < (int)outputs.size()) player_.SetGain(outputs[o].left, outputs[o].right);
                else player_.SetGain(1.0f, 1.0f);
            }
            uint64_t dropped = 0;
            if (player_.IsOpen() && !player_.Write(data, bytes, dropped, owner_->LatencyMs())) {
                player_.Close(); // device unplugged: reopen (maybe elsewhere) with the next block
                nextOutputCheck_ = 0;
            }
            std::lock_guard<std::mutex> lock(mu_);
            dropped_ += dropped;
            ++blocks_;
            queuedMs_ = player_.QueuedMs();
        }
        // Wave Confirm: when it is played (timestamp plus what is queued ahead of it).
        std::string body;
        Put16(body, (uint16_t)(timeStamp + player_.QueuedMs()));
        body.push_back((char)blockNo);
        body.push_back(0);
        WriteMessage(Pdu(SNDC_WAVECONFIRM, body));
    }

    void Handle(const uint8_t* p, size_t n)
    {
        // The second part of a Wave Info + Wave pair: 4 padding bytes (their sound came in the
        // Wave Info PDU), then the rest of the block. It has no header.
        if (pendingWave_) {
            pendingWave_ = false;
            std::string block((const char*)pendingData_, 4);
            if (n > 4) block.append((const char*)p + 4, n - 4);
            OnWave(pendingTime_, pendingFormat_, pendingBlock_, (const uint8_t*)block.data(), block.size());
            return;
        }
        if (n < 4) return;
        const uint8_t type = p[0];
        const uint8_t* body = p + 4;
        const size_t len = n - 4;
        switch (type) {
        case SNDC_FORMATS: OnServerFormats(body, len); break;
        case SNDC_TRAINING:
            if (len >= 4) {
                std::string b;
                Put16(b, U16(body));
                Put16(b, U16(body + 2));
                WriteMessage(Pdu(SNDC_TRAINING, b));
                Log("%s audio: training answered", SeatLabel(seat_).c_str());
            }
            break;
        case SNDC_WAVE: // Wave Info: the first 4 bytes of the block; the rest follows
            if (len >= 12) {
                pendingWave_ = true;
                pendingTime_ = U16(body);
                pendingFormat_ = U16(body + 2);
                pendingBlock_ = body[4];
                memcpy(pendingData_, body + 8, 4);
            }
            break;
        case SNDC_WAVE2:
            if (len >= 12) OnWave(U16(body), U16(body + 2), body[4], body + 12, len - 12);
            break;
        case SNDC_SETVOLUME:
            if (len >= 4) {
                const uint32_t v = U32(body);
                player_.SetVolume((float)std::max(v & 0xFFFF, v >> 16) / 65535.0f);
            }
            break;
        case SNDC_CLOSE:
            player_.Close();
            SetState("idle");
            break;
        case SNDC_SETPITCH:
        case SNDC_QUALITYMODE:
        case SNDC_CRYPTKEY: break;
        default:
            if (unknownLogged_++ < 10) Log("%s audio: unknown PDU type 0x%02x (%zu bytes): %s", SeatLabel(seat_).c_str(), type, n, Hex(p, n).c_str());
        }
    }

    void Run()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        Log("%s audio channel %s for session %u", SeatLabel(seat_).c_str(), channel_.c_str(), session_);
        SetState("waiting for the session");
        // Our end is the pipe's server end: wait for the provider to open the client end.
        {
            OVERLAPPED ov{};
            ov.hEvent = readEvent_;
            ResetEvent(readEvent_);
            BOOL connected = ConnectNamedPipe(pipe_, &ov);
            DWORD err = connected ? 0 : GetLastError();
            if (!connected && err == ERROR_IO_PENDING) {
                HANDLE waits[2] = { stop_, readEvent_ };
                const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 15000);
                DWORD ignored = 0;
                if (w != WAIT_OBJECT_0 + 1) CancelIoEx(pipe_, &ov);
                connected = w == WAIT_OBJECT_0 + 1 && GetOverlappedResult(pipe_, &ov, &ignored, FALSE);
                err = connected ? 0 : GetLastError();
            } else if (!connected && err == ERROR_PIPE_CONNECTED) {
                connected = TRUE;
            }
            if (!connected) {
                Log("%s audio channel %s: the provider never connected (error %lu)", SeatLabel(seat_).c_str(), channel_.c_str(), err);
                done_ = true;
                SetState("closed");
                CoUninitialize();
                return;
            }
        }
        std::string msg;
        int logged = 0;
        while (ReadMessage(msg)) {
            const auto* p = (const uint8_t*)msg.data();
            size_t n = msg.size();
            // Static channel data read through a file handle comes with a CHANNEL_PDU_HEADER
            // (length, flags); dynamic channel data comes bare.
            if (n >= 8 && U32(p) == n - 8 && (U32(p + 4) & (CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST))) {
                wrap_ = true;
                p += 8;
                n -= 8;
            }
            if (logged < 6) { ++logged; Log("%s audio: received %zu bytes%s: %s", SeatLabel(seat_).c_str(), n, wrap_ ? " (channel header)" : "", Hex(p, n).c_str()); }
            Handle(p, n);
        }
        player_.Close();
        Log("%s audio channel %s closed (%llu blocks)", SeatLabel(seat_).c_str(), channel_.c_str(), (unsigned long long)blocks_);
        done_ = true;
        SetState("closed");
        CoUninitialize();
    }

    SeatAudio* owner_;
    const int seat_;
    const uint32_t session_;
    const std::string channel_;
    HANDLE pipe_, stop_, readEvent_, writeEvent_;
    std::thread thread_;
    std::atomic<bool> done_{ false };
    // protocol state (thread only)
    bool wrap_ = false;
    uint16_t serverVersion_ = 0;
    std::vector<Format> formats_;
    bool pendingWave_ = false;
    uint16_t pendingTime_ = 0, pendingFormat_ = 0;
    uint8_t pendingBlock_ = 0, pendingData_[4] = {};
    int unknownLogged_ = 0;
    Player player_;
    uint16_t playingFormat_ = 0xFFFF;
    std::vector<SeatAudio::Endpoint> playingOutputs_;
    ULONGLONG nextOutputCheck_ = 0;
    std::string lastOutcome_; // last "playing on ..." / "cannot play: ..." logged
    // status (under mu_)
    mutable std::mutex mu_;
    std::string state_, error_, output_, format_;
    uint64_t blocks_ = 0, dropped_ = 0;
    uint32_t queuedMs_ = 0; // sound queued after the last block (the delay the seat hears, plus the block)
    uint32_t samplesPerSec_ = 0;
};

SeatAudio::SeatAudio(std::function<void()> onChange) : onChange_(std::move(onChange)) {}

SeatAudio::~SeatAudio()
{
    std::vector<std::shared_ptr<Stream>> streams;
    {
        std::lock_guard<std::mutex> lock(mu_);
        streams.swap(streams_);
    }
    for (auto& s : streams) s->Stop();
}

void SeatAudio::AddChannel(int seat, uint32_t session, const std::string& channel, HANDLE pipe)
{
    auto s = std::make_shared<Stream>(this, seat, session, channel, pipe);
    {
        std::lock_guard<std::mutex> lock(mu_);
        // Forget channels that have closed.
        streams_.erase(std::remove_if(streams_.begin(), streams_.end(), [](const std::shared_ptr<Stream>& x) { return x->Done(); }), streams_.end());
        streams_.push_back(s);
    }
    s->Start();
    Changed();
}

void SeatAudio::SetOutputs(const std::array<std::vector<Endpoint>, kMaxSeats>& outputs)
{
    std::lock_guard<std::mutex> lock(mu_);
    outputs_ = outputs;
}

std::vector<SeatAudio::Endpoint> SeatAudio::Outputs(int seat) const
{
    std::lock_guard<std::mutex> lock(mu_);
    return seat >= 0 && seat < kMaxSeats ? outputs_[seat] : std::vector<Endpoint>{};
}

void SeatAudio::Status(DriverReport& rep) const
{
    std::lock_guard<std::mutex> lock(mu_);
    rep.seatAudio.clear();
    for (auto& s : streams_) {
        if (s->Done()) continue;
        DriverReport::SeatAudioStatus st;
        s->Fill(st);
        rep.seatAudio.push_back(st);
    }
    rep.seatOutputs.clear();
    for (int seat = 0; seat < kMaxSeats; ++seat)
        for (auto& e : outputs_[seat]) rep.seatOutputs.push_back({ (uint8_t)seat, e.name });
}
