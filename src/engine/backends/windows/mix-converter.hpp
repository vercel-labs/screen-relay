#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

struct SwrContext;

namespace relay {
/// Packed interleaved sample layout of a playback mix format; s32 also carries 24-bit samples in 32 bits.
enum class MixSample { s16, s32, f32 };
/// Playback mix format as WASAPI reports it from IAudioClient::GetMixFormat.
struct MixFormat {
  uint32_t rate = 0;
  uint16_t channels = 0;
  uint64_t channel_mask = 0;
  MixSample sample = MixSample::s16;
};
/// Resamples one playback mix format to the 48 kHz stereo s16 frames the audio hub publishes.
class MixConverter {
 public:
  /// Builds the resampler and throws std::runtime_error when the format or the resampler is unusable.
  explicit MixConverter(const MixFormat& format);
  ~MixConverter();
  MixConverter(const MixConverter&) = delete;
  MixConverter& operator=(const MixConverter&) = delete;
  /// Converts interleaved frames; the output frame count varies with the resampler delay, and a null buffer with zero frames flushes it.
  const std::vector<int16_t>& convert(const uint8_t* data, size_t frames);
  /// Converts frames of silence, for a packet the device marked silent.
  const std::vector<int16_t>& silence(size_t frames);

 private:
  SwrContext* swr_ = nullptr;
  std::vector<int16_t> out_;
  std::vector<uint8_t> zeros_;
  size_t frame_bytes_ = 0;
};
}
