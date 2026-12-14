// Speaker identification: plays a short chime on one specific audio render
// endpoint so you can hear which physical speaker/headset it is.
#pragma once
#include <string>
#include <vector>

namespace audio {

// True for playback endpoints in the device tree ("SWD\MMDEVAPI\{0.0.0.xxxxxxxx}.{guid}").
// Capture endpoints (microphones) use {0.0.1.xxxxxxxx}.
bool IsRenderEndpoint(const std::string& instanceId);

// Starts playing the identification chime on a worker thread. Ignored while
// the same endpoint is still playing.
void PlayChime(const std::string& instanceId);
bool IsPlaying(const std::string& instanceId);

// Last failure (endpoint missing, in exclusive use, unsupported format...), "" if none.
std::string LastError();

// Windows' default playback device ("Speakers (Realtek(R) Audio)"), "" if none. One setting
// for the whole PC: every seat that plays on this PC's devices shares it.
std::string DefaultOutputName();

// Microphones and other recording endpoints ("SWD\MMDEVAPI\{0.0.1.xxxxxxxx}.{guid}").
bool IsCaptureEndpoint(const std::string& instanceId);

// Sound levels: the peak (0..1) of each endpoint in 'endpoints', measured on a background thread
// about 15 times a second; Level() returns the latest (0 for any other). A microphone's meter
// only moves while something records from it, so 'listen' names recording endpoints to open a
// (discarded) recording on; keep it to the one being inspected.
void WatchLevels(const std::vector<std::string>& endpoints, const std::vector<std::string>& listen);
float Level(const std::string& instanceId);

} // namespace audio
