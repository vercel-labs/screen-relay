#include "core/audio.hpp"

#include <algorithm>
#include <optional>
#include <utility>

#ifdef RELAY_AUDIO
#include <opus.h>
#endif

namespace relay {

/** libopus state and output re-chunking behind AudioPipeline. */
struct AudioPipeline::Impl {
  Impl() {
#ifdef RELAY_AUDIO
    int error = OPUS_OK;
    encoder = opus_encoder_create(audio_sample_rate, int(audio_channels), OPUS_APPLICATION_RESTRICTED_LOWDELAY, &error);
    if (error != OPUS_OK) {
      encoder = nullptr;
    } else {
      opus_encoder_ctl(encoder, OPUS_SET_BITRATE(audio_opus_bitrate));
    }
    error = OPUS_OK;
    decoder = opus_decoder_create(audio_sample_rate, 1, &error);
    if (error != OPUS_OK) decoder = nullptr;
#endif
  }

  ~Impl() {
#ifdef RELAY_AUDIO
    if (encoder) opus_encoder_destroy(encoder);
    if (decoder) opus_decoder_destroy(decoder);
#endif
  }

#ifdef RELAY_AUDIO
  OpusEncoder* encoder = nullptr;
  OpusDecoder* decoder = nullptr;
#endif
  std::vector<int16_t> pending;
  unsigned silent_run = 0;
  std::optional<uint64_t> anchor_us;
  int64_t anchor_sample = 0;
  uint64_t fed_samples = 0;
  uint64_t framed_samples = 0;
};

AudioPipeline::AudioPipeline() : impl_(std::make_unique<Impl>()) {}

AudioPipeline::~AudioPipeline() = default;

bool AudioPipeline::available() const {
#ifdef RELAY_AUDIO
  return impl_->encoder != nullptr && impl_->decoder != nullptr;
#else
  return false;
#endif
}

std::vector<std::shared_ptr<const AudioFrame>> AudioPipeline::feed(const int16_t* interleaved_stereo, size_t frames,
                                                                   uint64_t capture_us, AudioDemand demand) {
  std::vector<std::shared_ptr<const AudioFrame>> out;
  if (frames == 0) return out;

  Impl& impl = *impl_;
  if (!impl.anchor_us) {
    impl.anchor_us = capture_us;
    impl.anchor_sample = int64_t(impl.fed_samples);
  } else {
    const int64_t expected = int64_t(*impl.anchor_us) +
                             (int64_t(impl.fed_samples) - impl.anchor_sample) * 1000000 / int64_t(audio_sample_rate);
    const int64_t drift = int64_t(capture_us) - expected;
    if (drift > int64_t(audio_reanchor_us) || drift < -int64_t(audio_reanchor_us)) {
      impl.anchor_us = capture_us;
      impl.anchor_sample = int64_t(impl.fed_samples);
    }
  }

  impl.pending.insert(impl.pending.end(), interleaved_stereo, interleaved_stereo + frames * audio_channels);
  impl.fed_samples += frames;

  const size_t frame_samples = audio_frame_samples * audio_channels;
  size_t consumed = 0;
  while (impl.pending.size() - consumed >= frame_samples) {
    const int16_t* samples = impl.pending.data() + consumed;
    const bool silent = std::all_of(samples, samples + frame_samples, [](int16_t sample) { return sample == 0; });
    if (silent) {
      ++impl.silent_run;
    } else {
      impl.silent_run = 0;
    }
    if (impl.silent_run <= audio_silence_frames && (demand.opus || demand.pcm)) {
      int64_t stamp = int64_t(*impl.anchor_us) +
                      (int64_t(impl.framed_samples) - impl.anchor_sample) * 1000000 / int64_t(audio_sample_rate);
      if (stamp < 0) stamp = 0;
      AudioFrame frame;
      frame.capture_us = uint64_t(stamp);
      if (demand.pcm) {
        frame.pcm.reserve(frame_samples * 2);
        for (size_t i = 0; i < frame_samples; ++i) {
          const uint16_t value = uint16_t(samples[i]);
          frame.pcm.push_back(uint8_t(value & 0xff));
          frame.pcm.push_back(uint8_t(value >> 8));
        }
      }
#ifdef RELAY_AUDIO
      if (demand.opus && impl.encoder) {
        std::vector<uint8_t> encoded(4000);
        const int bytes = opus_encode(impl.encoder, samples, int(audio_frame_samples), encoded.data(),
                                      int(encoded.size()));
        if (bytes >= 0) frame.opus.assign(encoded.begin(), encoded.begin() + bytes);
      }
#endif
      out.push_back(std::make_shared<const AudioFrame>(std::move(frame)));
    }
    impl.framed_samples += audio_frame_samples;
    consumed += frame_samples;
  }

  if (consumed > 0) impl.pending.erase(impl.pending.begin(), impl.pending.begin() + std::ptrdiff_t(consumed));
  return out;
}

void AudioPipeline::resetOutput() {
  Impl& impl = *impl_;
  impl.pending.clear();
  impl.silent_run = 0;
  impl.fed_samples = 0;
  impl.framed_samples = 0;
  impl.anchor_sample = 0;
  impl.anchor_us.reset();
#ifdef RELAY_AUDIO
  if (impl.encoder) opus_encoder_ctl(impl.encoder, OPUS_RESET_STATE);
#endif
}

bool AudioPipeline::decodeMic(AudioFormat format, const uint8_t* data, size_t size, std::vector<int16_t>& out) {
  out.clear();
  if (size == 0) return false;

  switch (format) {
    case AudioFormat::opus: {
#ifdef RELAY_AUDIO
      if (!impl_->decoder) return false;
      out.resize(mic_max_decoded_samples);
      const int samples = opus_decode(impl_->decoder, data, int(size), out.data(), int(out.size()), 0);
      if (samples < 0) {
        out.clear();
        return false;
      }
      out.resize(size_t(samples));
      return true;
#else
      return false;
#endif
    }
    case AudioFormat::pcm: {
      if (size % 2 != 0) return false;
      out.resize(size / 2);
      for (size_t i = 0; i < size; i += 2) {
        out[i / 2] = int16_t(uint16_t(data[i]) | (uint16_t(data[i + 1]) << 8));
      }
      return true;
    }
    case AudioFormat::none:
      return false;
  }
  return false;
}

void AudioPipeline::resetMic() {
#ifdef RELAY_AUDIO
  if (impl_->decoder) opus_decoder_ctl(impl_->decoder, OPUS_RESET_STATE);
#endif
}

}  // namespace relay
