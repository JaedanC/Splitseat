// Speaker identification: plays a short chime on one specific audio render
// endpoint so you can hear which physical speaker/headset it is.
#pragma once
#include <string>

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

} // namespace audio
