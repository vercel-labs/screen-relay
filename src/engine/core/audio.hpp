#pragma once

#include "core/audio-source.hpp"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace relay {

/** Audio encoding a subscriber negotiated in its stream URL; none for legacy subscribers. */
enum class AudioFormat : uint8_t { none, opus, pcm };

constexpr size_t audio_frame_samples = audio_sample_rate / 50;
constexpr unsigned audio_silence_frames = 5;
constexpr uint64_t audio_reanchor_us = 40000;
constexpr uint64_t audio_max_age_us = 250000;
constexpr int audio_opus_bitrate = 128000;
constexpr size_t mic_max_decoded_samples = 5760;

inline bool audioStale(uint64_t capture_us, uint64_t now_us) {
  return now_us > capture_us && now_us - capture_us > audio_max_age_us;
}

constexpr uint8_t audio_state_output = 1;
constexpr uint8_t audio_state_mic = 2;
constexpr uint8_t audio_state_mic_demand = 4;
constexpr uint8_t audio_state_loopback_mix = 8;
constexpr uint8_t audio_state_bg_continue = 16;
constexpr uint8_t audio_state_aec = 32;
constexpr uint8_t audio_state_ns = 64;
constexpr uint8_t audio_state_agc = 128;

/** Type 10 audio state for one subscriber: audio_state_* flags and the hub-wide revision. */
struct AudioStatus {
  uint8_t flags = 0;
  uint16_t revision = 0;
};

/** Host audio defaults that type 10 and /capabilities report to every audio client. */
struct AudioPolicy {
  bool background_continue = true;
  bool echo_cancellation = true;
  bool noise_suppression = true;
  bool auto_gain_control = true;
};

/** One 20 ms desktop audio frame shared by every subscriber, holding only the encodings some subscriber needs. */
struct AudioFrame {
  uint64_t capture_us = 0;
  std::vector<uint8_t> opus;
  std::vector<uint8_t> pcm;
};

/** Encodings the next emitted frames must carry. */
struct AudioDemand {
  bool opus = false;
  bool pcm = false;
};

/**
 * Re-chunks desktop PCM into 20 ms stereo frames, gates silence, encodes Opus, and decodes mono mic packets.
 * Serialize output methods and mic methods separately.
 */
class AudioPipeline {
 public:
  AudioPipeline();
  ~AudioPipeline();
  AudioPipeline(const AudioPipeline&) = delete;
  AudioPipeline& operator=(const AudioPipeline&) = delete;

  /** True when libopus is compiled in and both the encoder and the mic decoder were created. */
  bool available() const;
  /** Accepts any number of interleaved stereo frames stamped with the steady_clock microseconds of the first one, and returns the 20 ms frames to send. */
  std::vector<std::shared_ptr<const AudioFrame>> feed(const int16_t* interleaved_stereo, size_t frames, uint64_t capture_us,
                                                      AudioDemand demand);
  /** Drops buffered output samples, the silence run, and the timestamp anchor. */
  void resetOutput();
  /** Replaces out with decoded mono samples; returns false with an empty out if the packet cannot be decoded. */
  bool decodeMic(AudioFormat format, const uint8_t* data, size_t size, std::vector<int16_t>& out);
  /** Resets the Opus decoder. */
  void resetMic();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace relay
