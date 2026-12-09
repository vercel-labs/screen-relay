#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace relay {

inline constexpr uint32_t audio_sample_rate = 48000;
inline constexpr unsigned audio_channels = 2;

inline uint64_t steadyMicros() {
  return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

/** What an audio backend supports on this host, reported once after it is created. */
struct AudioCapabilities {
  bool output = false;
  bool microphone = false;
  bool mic_demand = false;
  bool loopback_mix = false;
  uint32_t sample_rate = audio_sample_rate;
};

/** Receives any number of interleaved stereo 48 kHz PCM16 frames stamped with the steady_clock microseconds of the first frame. */
using AudioOutputCallback = std::function<void(const int16_t* interleaved_stereo, size_t frames, uint64_t capture_us)>;
/** Reports whether any external desktop stream is recording from the virtual microphone. */
using MicDemandCallback = std::function<void(bool demanded)>;
/** Reports an unrecoverable output failure; the backend has already stopped delivering PCM. */
using AudioErrorCallback = std::function<void(const std::string& message)>;

/** Host policy handed to an audio backend factory. */
struct AudioBackendConfig {
  bool enable_output = true;
  bool enable_mic = true;
  bool attached_display = false;
};

/**
 * A platform desktop audio source with an optional virtual microphone sink.
 * Callbacks may run on backend threads and never run after the matching stop call returns; writeMicPcm and flushMic run on the engine service thread.
 */
class AudioBackend {
 public:
  virtual ~AudioBackend() = default;
  virtual AudioCapabilities capabilities() const = 0;
  virtual bool startOutput(AudioOutputCallback on_pcm, AudioErrorCallback on_error) = 0;
  virtual void stopOutput() = 0;
  virtual bool startMicDemand(MicDemandCallback) { return false; }
  virtual void stopMicDemand() {}
  virtual bool writeMicPcm(const int16_t*, size_t) { return false; }
  virtual void flushMic() {}
};

}  // namespace relay
