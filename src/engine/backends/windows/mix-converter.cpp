#include "backends/windows/mix-converter.hpp"
extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}
#include <algorithm>
#include <stdexcept>

namespace relay {
namespace {
/// Maps a packed mix sample layout to the matching FFmpeg sample format.
AVSampleFormat sampleFormat(MixSample sample) {
  switch (sample) {
  case MixSample::s16: return AV_SAMPLE_FMT_S16;
  case MixSample::s32: return AV_SAMPLE_FMT_S32;
  case MixSample::f32: return AV_SAMPLE_FMT_FLT;
  }
  return AV_SAMPLE_FMT_S16;
}
}

MixConverter::MixConverter(const MixFormat& format) {
  if (!format.rate || !format.channels)
    throw std::runtime_error("the audio mix format needs a sample rate and a channel count");
  const AVSampleFormat sample = sampleFormat(format.sample);
  AVChannelLayout input{};
  int status = 0;
  if (format.channel_mask) status = av_channel_layout_from_mask(&input, format.channel_mask);
  else av_channel_layout_default(&input, format.channels);
  AVChannelLayout output{};
  if (!status) status = av_channel_layout_from_mask(&output, AV_CH_LAYOUT_STEREO);
  if (!status)
    status = swr_alloc_set_opts2(&swr_, &output, AV_SAMPLE_FMT_S16, 48000, &input, sample,
                                 int(format.rate), 0, nullptr);
  av_channel_layout_uninit(&input);
  av_channel_layout_uninit(&output);
  if (status >= 0 && swr_init(swr_) >= 0) {
    frame_bytes_ = size_t(format.channels) * av_get_bytes_per_sample(sample);
    return;
  }
  swr_free(&swr_);
  throw std::runtime_error("the audio resampler rejected the mix format");
}

MixConverter::~MixConverter() { swr_free(&swr_); }

const std::vector<int16_t>& MixConverter::silence(size_t frames) {
  zeros_.assign(frames * frame_bytes_, 0);
  return convert(zeros_.empty() ? nullptr : zeros_.data(), frames);
}

const std::vector<int16_t>& MixConverter::convert(const uint8_t* data, size_t frames) {
  const int64_t bound = swr_get_out_samples(swr_, int(frames));
  if (bound < 0) throw std::runtime_error("the audio resampler could not size its output");
  out_.assign(std::max<size_t>(size_t(bound), 1) * 2, 0);
  uint8_t* target = reinterpret_cast<uint8_t*>(out_.data());
  const uint8_t* source = data;
  const int produced = swr_convert(swr_, &target, int(bound), data ? &source : nullptr, int(frames));
  if (produced < 0) throw std::runtime_error("the audio resampler failed");
  out_.resize(size_t(produced) * 2);
  return out_;
}
}
