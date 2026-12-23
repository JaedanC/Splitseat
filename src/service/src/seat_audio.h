// Each seat its own sound device.
//
// A seat session started by the protocol provider uses Remote Desktop audio redirection: Windows
// gives the session its own "Remote Audio" playback device (rdpendp.dll), which only that
// session sees and which is its default, and sends what plays on it over an audio channel
// (MS-RDPEA, the Remote Desktop Protocol: Audio Output Virtual Channel Extension). The provider
// hands our end of that channel to the service (MsgType::SeatAudioChannel); SeatAudio speaks the
// client side of MS-RDPEA on it and plays the PCM on the seat's output device: the playback
// endpoint of a sound device assigned to the seat (Windows' default output if none is).
//
// So Windows' default output (one setting for the whole PC) is never involved: changing the
// default in a seat only changes that seat's own Remote Audio device, which is its only one.
#pragma once
#include <multiseat/driver_report.h>
#include <multiseat/protocol.h>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <windows.h>

class SeatAudio {
public:
    // A playback endpoint: MMDevice ID ("{0.0.0.00000000}.{guid}") and its name. On speakers
    // several seats share (SharingMode::Mix) each seat's sound is scaled by its own volume and
    // balance: gain (0..1) for the left and right channel. Changing those does not reopen it.
    struct Endpoint {
        std::string id, name;
        float left = 1.0f, right = 1.0f;
        bool operator==(const Endpoint& o) const { return id == o.id && name == o.name; }
    };
    // onChange: called (on a stream's thread, must not block) when Status() changes.
    explicit SeatAudio(std::function<void()> onChange);
    ~SeatAudio();
    // The seat session's audio channel: our end of the pipe (owned from now on).
    void AddChannel(int seat, uint32_t session, const std::string& channel, HANDLE pipe);
    // Per seat: the playback endpoints of the sound devices assigned to it, in order; the first
    // one that is plugged in (active) is used. Empty = Windows' default output.
    void SetOutputs(const std::array<std::vector<Endpoint>, multiseat::kMaxSeats>& outputs);
    std::vector<Endpoint> Outputs(int seat) const;
    // The seat sound delay: at most this much sound stays queued for a seat's output (config
    // audio_latency_ms). Windows sends ~186 ms blocks, so much less than that makes it choppy.
    void SetLatencyMs(uint32_t ms) { latencyMs_ = ms; }
    uint32_t LatencyMs() const { return latencyMs_; }
    void Status(multiseat::DriverReport& rep) const;

private:
    class Stream;
    void Changed() const { if (onChange_) onChange_(); }
    std::function<void()> onChange_;
    mutable std::mutex mu_;
    std::array<std::vector<Endpoint>, multiseat::kMaxSeats> outputs_;
    std::vector<std::shared_ptr<Stream>> streams_;
    std::atomic<uint32_t> latencyMs_{ 250 };
    friend class Stream;
};
