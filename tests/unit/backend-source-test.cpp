#include "backends/linux/audio.hpp"
#include "backends/macos/audio-sink.hpp"
#ifdef RELAY_AUDIO
#include "backends/windows/mix-converter.hpp"
#endif
#include "core/capture-bucket.hpp"
#include "core/capture.hpp"
#include "core/wait.hpp"
#ifdef __APPLE__
#include <CoreVideo/CoreVideo.h>
#endif
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
static void require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
struct SourceState {
  relay::Wake wake;
  std::atomic<unsigned> captures{0};
  std::atomic<bool> red{false};
  std::atomic<bool> larger{false};
  int invalid = 0;
  SourceState() { require(wake.valid(), "damage wake unavailable"); }
  void damage() { wake.signal(); }
};
// This source has no display connection or native-backend factory dependency.
class CpuSource final : public relay::CaptureSource {
  std::shared_ptr<SourceState> state;
  int width, height;
  std::vector<uint8_t> pixels;
 public:
  explicit CpuSource(std::shared_ptr<SourceState> s, int w = 1280, int h = 720)
      : state(std::move(s)), width(w), height(h), pixels(size_t(w) * size_t(h) * 4) {}
  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override { return {width, height}; }
  bool drainDamage() override { return state->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::FrameView capture() override {
    ++state->captures;
    const bool red = state->red.load();
    for (size_t i = 0; i < pixels.size(); i += 4) {
      pixels[i] = red ? 48 : 96; pixels[i + 1] = red ? 64 : 176;
      pixels[i + 2] = red ? 192 : 32; pixels[i + 3] = 255;
    }
    return {pixels.data(), state->invalid == 2 ? 1 : width * 4,
            state->invalid == 1 ? 1 : width, height, relay::PixelFormat::BGRA};
  }
};
struct Frames {
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<relay::EncodedFrame> items;
  bool publish(std::shared_ptr<const relay::EncodedFrame> frame) {
    { std::lock_guard<std::mutex> lock(mutex); items.push_back(*frame); }
    changed.notify_all(); return true;
  }
  relay::EncodedFrame at(size_t index) {
    std::unique_lock<std::mutex> lock(mutex);
    require(changed.wait_for(lock, 3s, [&] { return items.size() > index; }), "encoded frame timeout");
    return items[index];
  }
};
static void decodedPixel(const relay::EncodedFrame& encoded, bool red, int width, int height) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
  require(codec, "H264 decoder unavailable");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  AVPacket* packet = av_packet_alloc();
  SwsContext* converter = nullptr;
  try {
    require(decoder && frame && packet, "decoder allocation failed");
    require(avcodec_open2(decoder, codec, nullptr) >= 0, "decoder open failed");
    require(av_new_packet(packet, int(encoded.annex_b.size())) >= 0, "packet allocation failed");
    std::copy(encoded.annex_b.begin(), encoded.annex_b.end(), packet->data);
    require(avcodec_send_packet(decoder, packet) >= 0, "decoder rejected IDR");
    require(avcodec_receive_frame(decoder, frame) >= 0, "fresh decoder could not decode IDR");
    require(frame->width == width && frame->height == height, "decoded dimensions differ");
    converter = sws_getContext(width, height, AVPixelFormat(frame->format), width, height,
                              AV_PIX_FMT_RGB24, SWS_POINT, nullptr, nullptr, nullptr);
    require(converter, "RGB decoder conversion failed");
    const int* coefficients = sws_getCoefficients(SWS_CS_ITU709);
    require(sws_setColorspaceDetails(converter, coefficients, 0, coefficients, 1,
                                    0, 1 << 16, 1 << 16) >= 0, "decoder colorspace failed");
    std::vector<uint8_t> rgb(size_t(width) * height * 3);
    uint8_t* planes[] = {rgb.data(), nullptr, nullptr, nullptr};
    int strides[] = {width * 3, 0, 0, 0};
    require(sws_scale(converter, frame->data, frame->linesize, 0, height, planes, strides) == height,
            "decoded RGB conversion incomplete");
    const int expected[] = {red ? 192 : 32, red ? 64 : 176, red ? 48 : 96};
    for (int channel = 0; channel < 3; ++channel)
      require(std::abs(int(rgb[(size_t(height) / 2 * width + width / 2) * 3 + channel]) - expected[channel]) <= 12,
              "decoded source pixel differs from independent RGB expectation");
  } catch (...) {
    sws_freeContext(converter); av_packet_free(&packet); av_frame_free(&frame);
    avcodec_free_context(&decoder); throw;
  }
  sws_freeContext(converter); av_packet_free(&packet); av_frame_free(&frame);
  avcodec_free_context(&decoder);
}
static const relay::CaptureSettings capture_settings{60, 1000000, 8000000, 40000000};
static void healthySource() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state] { return std::make_unique<CpuSource>(state); });
  std::string error;
  require(encoder.start(error), error.c_str());
  require(state->captures == 0, "capture occurred with no session");
  encoder.beginSession(17);
  const auto initial = frames.at(0);
  require(initial.generation == 17 && initial.sequence == 1 && initial.keyframe,
          "initial session did not start with sequence-one keyframe");
  decodedPixel(initial, false, 1280, 720);
  encoder.acknowledge(17, 1);
  const unsigned captured = state->captures;
  std::this_thread::sleep_for(150ms);
  require(state->captures == captured, "idle source caused extra capture");
  state->red = true; state->damage();
  const auto changed = frames.at(1);
  require(changed.generation == 17 && changed.sequence == 2 && changed.pts_us > initial.pts_us,
          "damage did not produce ordered fresh frame");
  encoder.endSession(17); encoder.beginSession(18);
  const auto fresh = frames.at(2);
  require(fresh.generation == 18 && fresh.sequence == 1 && fresh.keyframe,
          "new generation did not reset sequence and IDR");
  decodedPixel(fresh, true, 1280, 720);
  encoder.stop();
  const unsigned stopped = state->captures;
  state->damage(); std::this_thread::sleep_for(50ms);
  require(state->captures == stopped, "capture continued after shutdown");
  require(encoder.error().empty(), "healthy source produced fatal error");
}
static void runtimeSize(int width, int height, unsigned fps = 60) {
  auto state = std::make_shared<SourceState>(); Frames frames;
  auto settings = capture_settings;
  settings.fps = fps;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> frame) { return frames.publish(std::move(frame)); },
      settings, [state, width, height] { return std::make_unique<CpuSource>(state, width, height); });
  std::string error; require(encoder.start(error), error.c_str()); encoder.beginSession(20);
  const auto initial = frames.at(0);
  require(initial.width == width && initial.height == height && initial.keyframe,
          "runtime source dimensions were not encoded");
  if (fps == 120) {
    bool level_supported = false;
    const auto& bytes = initial.annex_b;
    for (size_t i = 0; i + 6 < bytes.size(); ++i)
      if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1 &&
          (bytes[i + 3] & 31) == 7) {
        level_supported = bytes[i + 6] >= 42;
        break;
      }
    require(level_supported, "720p120 SPS level is below 4.2");
  }
  decodedPixel(initial, false, width, height);
  encoder.acknowledge(20, 1);
  state->red = true; state->damage();
  const auto changed = frames.at(1);
  require(changed.width == width && changed.height == height && !changed.keyframe,
          "damage frame at runtime dimensions was not encoded");
  encoder.stop();
}
static void identicalDamageRefines() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> frame) { return frames.publish(std::move(frame)); },
      capture_settings, [state] { return std::make_unique<CpuSource>(state); });
  std::string error; require(encoder.start(error), error.c_str()); encoder.beginSession(19);
  frames.at(0);
  encoder.setFlowControl(19, 2, 8000000, false, 0);
  const auto blocked_until = std::chrono::steady_clock::now() + 200ms;
  while (std::chrono::steady_clock::now() < blocked_until) {
    state->damage(); std::this_thread::sleep_for(2ms);
  }
  { std::lock_guard<std::mutex> lock(frames.mutex);
    require(frames.items.size() == 1, "refinement ran with a frame in flight");
  }
  state->damage(); encoder.acknowledge(19, 1);
  bool refined = false;
  const auto timeout = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < timeout) {
    state->damage(); std::this_thread::sleep_for(2ms);
    std::lock_guard<std::mutex> lock(frames.mutex);
    if (frames.items.size() > 1) { refined = true; break; }
  }
  require(refined, "identical damage starved refinement");
  require(state->captures > 2, "identical damage was not captured");
  encoder.stop();
}
static void invalidSource(int invalid) {
  auto state = std::make_shared<SourceState>(); state->invalid = invalid;
  std::atomic<unsigned> published{0};
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame>) { ++published; return true; },
      capture_settings, [state] { return std::make_unique<CpuSource>(state); });
  std::string error; require(encoder.start(error), error.c_str()); encoder.beginSession(1);
  const auto deadline = std::chrono::steady_clock::now() + 4s;
  while (encoder.error().empty() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(20ms);
  require(encoder.error().find("invalid capture frame") != std::string::npos,
          "invalid source did not fail within bounded retries");
  encoder.stop(); require(published == 0 && state->captures == 3,
                          "invalid source published or retried without bound");
}
class StripeSource final : public relay::CaptureSource {
  std::shared_ptr<SourceState> state;
  int width, height;
  std::vector<uint8_t> pixels;
 public:
  StripeSource(std::shared_ptr<SourceState> s, int w, int h)
      : state(std::move(s)), width(w), height(h), pixels(size_t(w) * size_t(h) * 4) {}
  static int shade(int y) { return 40 + (y / 16) * 37 % 176; }
  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override { return {width, height}; }
  bool drainDamage() override { return state->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::FrameView capture() override {
    ++state->captures;
    const bool stripes = state->red.load();
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < width; ++x) {
        uint8_t* p = pixels.data() + (size_t(y) * width + x) * 4;
        p[0] = p[1] = p[2] = uint8_t(stripes ? shade(y) : 128); p[3] = 255;
      }
    return {pixels.data(), width * 4, width, height, relay::PixelFormat::BGRA};
  }
};
static void decodedStripes(const std::vector<relay::EncodedFrame>& sequence, int width, int height) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
  require(codec, "H264 decoder unavailable");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  AVPacket* packet = av_packet_alloc();
  try {
    require(decoder && frame && packet && avcodec_open2(decoder, codec, nullptr) >= 0, "decoder open failed");
    for (const auto& encoded : sequence) {
      require(av_new_packet(packet, int(encoded.annex_b.size())) >= 0, "packet allocation failed");
      std::copy(encoded.annex_b.begin(), encoded.annex_b.end(), packet->data);
      require(avcodec_send_packet(decoder, packet) >= 0, "decoder rejected frame");
      require(avcodec_receive_frame(decoder, frame) >= 0, "decoder did not return the frame");
      av_packet_unref(packet);
    }
    require(frame->width == width && frame->height == height, "decoded dimensions differ");
    for (int y = 8; y < height; y += 16) {
      const int luma = frame->data[0][size_t(y) * frame->linesize[0] + width / 2];
      const int expected = 16 + 219 * StripeSource::shade(y) / 255;
      require(std::abs(luma - expected) <= 6, "a band of the damaged frame decoded to the wrong shade");
    }
  } catch (...) {
    av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&decoder); throw;
  }
  av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&decoder);
}
static void fullScreenDamage(int width, int height) {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state, width, height] { return std::make_unique<StripeSource>(state, width, height); });
  std::string error; require(encoder.start(error), error.c_str()); encoder.beginSession(21);
  const auto initial = frames.at(0);
  encoder.acknowledge(21, 1);
  state->red = true; state->damage();
  const auto changed = frames.at(1);
  require(!changed.keyframe, "full-screen damage was not encoded as a delta frame");
  encoder.stop();
  decodedStripes({initial, changed}, width, height);
}
class ResizingSource final : public relay::CaptureSource {
  std::shared_ptr<SourceState> state;
  std::vector<uint8_t> pixels;
  bool reported_larger = false;
 public:
  ResizingSource(std::shared_ptr<SourceState> s, int max_width, int max_height)
      : state(std::move(s)), pixels(size_t(max_width) * size_t(max_height) * 4) {
    for (size_t i = 0; i < pixels.size(); i += 4) {
      pixels[i] = 96; pixels[i + 1] = 176; pixels[i + 2] = 32; pixels[i + 3] = 255;
    }
  }
  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override {
    return reported_larger ? std::make_pair(960, 540) : std::make_pair(640, 360);
  }
  bool drainDamage() override { return state->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::SourceChange pollChange() override {
    if (state->larger.load() && !reported_larger) {
      reported_larger = true;
      return relay::SourceChange::rebind;
    }
    return relay::SourceChange::none;
  }
  relay::FrameView capture() override {
    return reported_larger ? relay::FrameView{pixels.data(), 960 * 4, 960, 540, relay::PixelFormat::BGRA}
                           : relay::FrameView{pixels.data(), 640 * 4, 640, 360, relay::PixelFormat::BGRA};
  }
};
static void dynamicResizeRebindsSource() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  std::mutex resize_mutex;
  std::condition_variable resize_changed;
  std::pair<int, int> resized_to{0, 0};
  relay::CaptureEncoder* live = nullptr;
  relay::CaptureEncoder encoder(
      [&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state] { return std::make_unique<ResizingSource>(state, 960, 540); },
      {},
      {},
      [&](int width, int height) {
        { std::lock_guard<std::mutex> lock(resize_mutex); resized_to = {width, height}; }
        resize_changed.notify_all();
        if (live) live->beginSession(2);
      });
  live = &encoder;
  std::string error; require(encoder.start(error), error.c_str());
  require(encoder.dimensions() == std::make_pair(640, 360), "initial encoder dimensions mismatch");
  encoder.beginSession(1);
  const auto initial = frames.at(0);
  require(initial.generation == 1 && initial.sequence == 1 && initial.keyframe &&
          initial.width == 640 && initial.height == 360, "resize test initial IDR mismatch");
  encoder.acknowledge(1, 1);
  std::this_thread::sleep_for(150ms);
  state->larger = true;
  state->damage();
  {
    std::unique_lock<std::mutex> lock(resize_mutex);
    require(resize_changed.wait_for(lock, 3s, [&] { return resized_to.first != 0; }), "resize callback timeout");
    require(resized_to == std::make_pair(960, 540), "resize callback reported the wrong size");
  }
  require(encoder.dimensions() == std::make_pair(960, 540), "encoder dimensions did not follow the resize");
  size_t index = 1;
  relay::EncodedFrame after;
  while (true) {
    after = frames.at(index++);
    if (after.generation == 2) break;
    require(index < 8, "no frame was published after the resize");
  }
  require(after.sequence == 1 && after.keyframe && after.width == 960 && after.height == 540,
          "a resize must publish a new-size IDR");
  decodedPixel(after, false, 960, 540);
  encoder.stop();
}
class RacingResizeSource final : public relay::CaptureSource {
  std::shared_ptr<SourceState> state;
  std::vector<uint8_t> pixels;
  bool resized = false;
  bool threw_once = false;
 public:
  RacingResizeSource(std::shared_ptr<SourceState> s, int max_width, int max_height)
      : state(std::move(s)), pixels(size_t(max_width) * size_t(max_height) * 4, 128) {}
  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override {
    return resized ? std::make_pair(640, 360) : std::make_pair(960, 540);
  }
  bool drainDamage() override { return state->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::SourceChange pollChange() override {
    if (threw_once && !resized) {
      resized = true;
      return relay::SourceChange::rebind;
    }
    return relay::SourceChange::none;
  }
  relay::FrameView capture() override {
    if (state->larger.load() && !resized) {
      threw_once = true;
      throw std::runtime_error("Display resized during capture");
    }
    return resized ? relay::FrameView{pixels.data(), 640 * 4, 640, 360, relay::PixelFormat::BGRA}
                   : relay::FrameView{pixels.data(), 960 * 4, 960, 540, relay::PixelFormat::BGRA};
  }
};
static void resizeRaceDuringCaptureRebindsImmediately() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureEncoder* live = nullptr;
  relay::CaptureEncoder encoder(
      [&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state] { return std::make_unique<RacingResizeSource>(state, 960, 540); },
      {}, {},
      [&](int, int) { if (live) live->beginSession(2); });
  live = &encoder;
  std::string error; require(encoder.start(error), error.c_str());
  encoder.beginSession(1);
  const auto initial = frames.at(0);
  require(initial.width == 960 && initial.height == 540, "race test initial size mismatch");
  encoder.acknowledge(1, 1);
  state->larger = true;
  state->damage();
  size_t index = 1;
  relay::EncodedFrame after;
  while (true) {
    after = frames.at(index++);
    if (after.generation == 2) break;
    require(index < 8, "race resize did not produce generation 2");
  }
  require(after.keyframe && after.sequence == 1 && after.width == 640 && after.height == 360,
          "race resize must rebind to the smaller size");
  encoder.stop();
}
#ifdef __APPLE__
class NativeGraySource final : public relay::CaptureSource {
  std::shared_ptr<SourceState> state;
  int width, height;
  std::vector<uint8_t> pixels;
  CVPixelBufferRef buffer = nullptr;
 public:
  NativeGraySource(std::shared_ptr<SourceState> s, int w, int h)
      : state(std::move(s)), width(w), height(h), pixels(size_t(w) * size_t(h) * 4, 128) {
    for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
    CFDictionaryRef io_props = CFDictionaryCreate(nullptr, nullptr, nullptr, 0,
                                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void* keys[] = {kCVPixelBufferIOSurfacePropertiesKey};
    const void* values[] = {io_props};
    CFDictionaryRef attrs = CFDictionaryCreate(nullptr, keys, values, 1,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CVReturn created = CVPixelBufferCreate(nullptr, size_t(w), size_t(h), kCVPixelFormatType_32BGRA, attrs, &buffer);
    CFRelease(attrs);
    CFRelease(io_props);
    require(created == kCVReturnSuccess && buffer != nullptr, "CVPixelBufferCreate failed");
    require(CVPixelBufferLockBaseAddress(buffer, 0) == kCVReturnSuccess, "CVPixelBufferLockBaseAddress failed");
    auto* dst = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
    const size_t dst_stride = CVPixelBufferGetBytesPerRow(buffer);
    const size_t row_bytes = size_t(w) * 4;
    for (int y = 0; y < h; ++y) std::memcpy(dst + size_t(y) * dst_stride, pixels.data() + size_t(y) * row_bytes, row_bytes);
    CVPixelBufferUnlockBaseAddress(buffer, 0);
  }
  ~NativeGraySource() override {
    if (buffer) CVPixelBufferRelease(buffer);
  }
  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override { return {width, height}; }
  bool drainDamage() override { return state->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::FrameView capture() override {
    ++state->captures;
    return {pixels.data(), width * 4, width, height, relay::PixelFormat::BGRA};
  }
  relay::FrameView captureNative(bool) override {
    ++state->captures;
    CVPixelBufferRetain(buffer);
    relay::FrameView view{};
    view.width = width;
    view.height = height;
    view.format = relay::PixelFormat::BGRA;
    view.native_handle = buffer;
    return view;
  }
  void releaseNative(void* handle) override {
    if (handle) CVPixelBufferRelease(static_cast<CVPixelBufferRef>(handle));
  }
};
static void zeroCopyRefinementPreservesImage() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state] { return std::make_unique<NativeGraySource>(state, 640, 360); });
  std::string error; require(encoder.start(error), error.c_str()); encoder.beginSession(22);
  const auto initial = frames.at(0);
  encoder.acknowledge(22, 1);
  const auto refined = frames.at(1);
  require(!refined.keyframe, "zero-copy refinement was not encoded as a delta frame");
  encoder.stop();
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
  require(codec, "H264 decoder unavailable");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  AVPacket* packet = av_packet_alloc();
  try {
    require(decoder && frame && packet && avcodec_open2(decoder, codec, nullptr) >= 0, "decoder open failed");
    for (const auto& encoded : {initial, refined}) {
      require(av_new_packet(packet, int(encoded.annex_b.size())) >= 0, "packet allocation failed");
      std::copy(encoded.annex_b.begin(), encoded.annex_b.end(), packet->data);
      require(avcodec_send_packet(decoder, packet) >= 0, "decoder rejected zero-copy frame");
      require(avcodec_receive_frame(decoder, frame) >= 0, "decoder did not return zero-copy frame");
      av_packet_unref(packet);
    }
    const int luma = frame->data[0][size_t(frame->height / 2) * frame->linesize[0] + frame->width / 2];
    require(std::abs(luma - 126) <= 10, "zero-copy refinement decoded to wrong luminance");
  } catch (...) {
    av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&decoder); throw;
  }
  av_packet_free(&packet); av_frame_free(&frame); avcodec_free_context(&decoder);
}
#endif
class BufferedDamageSource final : public relay::CaptureSource {
  std::shared_ptr<SourceState> state;
  int width, height;
  std::vector<uint8_t> frame;
  std::atomic<bool> buffered_dirty{false};
 public:
  BufferedDamageSource(std::shared_ptr<SourceState> s, int w, int h)
      : state(std::move(s)), width(w), height(h), frame(size_t(w) * h * 4) {}
  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override { return {width, height}; }
  bool drainDamage() override {
    state->wake.consume();
    return buffered_dirty.exchange(false);
  }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::FrameView capture() override {
    const unsigned count = ++state->captures;
    const bool red = count > 1;
    for (size_t i = 0; i < frame.size(); i += 4) {
      frame[i] = red ? 48 : 96;
      frame[i + 1] = red ? 64 : 176;
      frame[i + 2] = red ? 192 : 32;
      frame[i + 3] = 255;
    }
    if (count == 1) buffered_dirty.store(true);
    return {frame.data(), width * 4, width, height, relay::PixelFormat::BGRA};
  }
};
static void bufferedDamageDrainedWithoutWake() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state] { return std::make_unique<BufferedDamageSource>(state, 640, 360); });
  std::string error; require(encoder.start(error), error.c_str());
  encoder.beginSession(23);
  encoder.setFlowControl(23, 2, 8000000, false, 0);
  const auto first = frames.at(0);
  require(first.generation == 23 && first.sequence == 1 && first.keyframe, "initial frame missing");
  const auto second = frames.at(1);
  require(second.generation == 23 && second.sequence == 2 && !second.keyframe,
          "buffered damage frame was not encoded without fd wake");
  require(state->captures >= 2, "buffered damage did not trigger a second capture");
  encoder.stop();
}
static void watcherCatchesStreamAddedDuringSnapshot() {
  using namespace relay::linux_audio;
  constexpr uint32_t mic = 7;
  MicDemandReconciler watch;
  watch.connected(mic);
  watch.subscribed();
  watch.listed({1, 9});
  watch.listed({2, 9});
  watch.event(StreamEvent::added, 5);
  const auto fetch = watch.listDone();
  require(fetch.size() == 1 && fetch[0] == 5, "stream added mid-snapshot was not queued for fetch");
  require(watch.state() == WatchState::watching, "listDone did not start watching");
  require(!watch.demanded(), "a stream demanded before its mid-snapshot fetch");
  watch.fetched({5, mic});
  require(watch.demanded(), "stream added mid-snapshot did not demand after its fetch");
}

static void watcherIgnoresRemovedSnapshotEntry() {
  using namespace relay::linux_audio;
  constexpr uint32_t mic = 4;
  MicDemandReconciler watch;
  watch.connected(mic);
  watch.subscribed();
  watch.event(StreamEvent::removed, 6);
  watch.listed({6, mic});
  require(watch.listDone().empty(), "removed stream was queued for fetch");
  require(!watch.demanded(), "removed stream was restored by the snapshot list");
}

static void watcherDropsLateReplyForRemovedStream() {
  using namespace relay::linux_audio;
  constexpr uint32_t mic = 3;
  MicDemandReconciler watch;
  watch.connected(mic);
  watch.subscribed();
  watch.listed({1, 9});
  require(watch.listDone().empty(), "snapshot with no mid-snapshot change queued a fetch");
  require(!watch.demanded(), "a stream on another source demanded the microphone");
  const auto pending = watch.event(StreamEvent::added, 2);
  require(pending.size() == 1 && pending[0] == 2, "added stream was not queued for fetch");
  watch.event(StreamEvent::removed, 2);
  watch.fetched({2, mic});
  require(!watch.demanded(), "the late reply revived a removed stream");
  const auto later = watch.event(StreamEvent::added, 3);
  require(later.size() == 1 && later[0] == 3, "a later stream was not queued for fetch");
  watch.fetched({3, mic});
  require(watch.demanded(), "a later stream did not demand after a removed stream reply");
}

static void watcherClearsMissingStreams() {
  using namespace relay::linux_audio;
  constexpr uint32_t mic = 5;
  MicDemandReconciler watch;
  watch.connected(mic);
  watch.subscribed();
  watch.listed({1, mic});
  watch.listDone();
  require(watch.demanded(), "listed stream did not demand the microphone");
  watch.missing(1);
  require(!watch.demanded(), "missing snapshot entry still demanded the microphone");
  const auto pending = watch.event(StreamEvent::added, 2);
  require(pending.size() == 1 && pending[0] == 2, "added stream was not queued for fetch");
  watch.missing(2);
  require(!watch.demanded(), "missing event stream still demanded the microphone");
}

static void watcherExcludesCorkedInternalAndMeterStreams() {
  using namespace relay::linux_audio;
  constexpr uint32_t mic = 11;
  MicDemandReconciler watch;
  watch.connected(mic);
  watch.subscribed();
  watch.listed({1, mic, true});
  watch.listed({2, mic, false, true});
  watch.listed({3, mic, false, false, true});
  watch.listed({4, 12});
  watch.listDone();
  require(!watch.demanded(), "corked, meter, internal, or foreign stream demanded the microphone");
  auto changed = watch.event(StreamEvent::changed, 1);
  require(changed.size() == 1 && changed[0] == 1, "uncork change was not queued for fetch");
  watch.fetched({1, mic});
  require(watch.demanded(), "uncorked stream did not demand the microphone");
  changed = watch.event(StreamEvent::changed, 1);
  require(changed.size() == 1 && changed[0] == 1, "recork change was not queued for fetch");
  watch.fetched({1, mic, true});
  require(!watch.demanded(), "recorked stream still demanded the microphone");
}

static void watcherRebuildsOnReconnect() {
  using namespace relay::linux_audio;
  constexpr uint32_t mic = 2;
  MicDemandReconciler watch;
  watch.connected(mic);
  require(watch.state() == WatchState::subscribing, "connected did not subscribe");
  watch.subscribed();
  watch.listed({1, mic});
  require(!watch.demanded(), "listed stream demanded before the snapshot finished");
  watch.listDone();
  require(watch.demanded(), "finished snapshot did not demand for the listed stream");
  watch.disconnected();
  require(watch.state() == WatchState::disconnected && !watch.demanded(), "disconnect kept state or demand");
  watch.connected(mic);
  require(watch.state() == WatchState::subscribing && !watch.demanded(), "reconnect kept demand");
  watch.subscribed();
  watch.listed({5, 9});
  watch.listDone();
  require(!watch.demanded(), "reconnect kept a stream from the previous snapshot");
  const auto pending = watch.event(StreamEvent::added, 6);
  require(pending.size() == 1 && pending[0] == 6, "stream added in the new cycle was not queued for fetch");
  watch.fetched({6, mic});
  require(watch.demanded(), "new cycle did not demand for a fetched stream");
}

#ifdef RELAY_AUDIO
static constexpr double tone_pi = 3.14159265358979323846;
static constexpr double goertzel_1khz = 1.9828897227476208;
static constexpr double goertzel_3khz = 1.8477590650225735;
static double tonePower(const std::vector<int16_t>& pcm, size_t channel, double coefficient) {
  double previous = 0, before = 0;
  for (size_t frame = 0; frame < pcm.size() / 2; ++frame) {
    const double sample = double(pcm[frame * 2 + channel]) / 32768.0;
    const double current = sample + coefficient * previous - before;
    before = previous;
    previous = current;
  }
  return previous * previous + before * before - coefficient * previous * before;
}
static void mixConverterConvertsFormats() {
  const size_t six_channel_frames = 4410;
  std::vector<float> six_channel(six_channel_frames * 6);
  for (size_t frame = 0; frame < six_channel_frames; ++frame) {
    const float value = float(0.25 * std::sin(2 * tone_pi * 1000 * double(frame) / 44100));
    for (size_t channel = 0; channel < 6; ++channel) six_channel[frame * 6 + channel] = value;
  }
  relay::MixConverter multichannel({44100, 6, 0x3F, relay::MixSample::f32});
  std::vector<int16_t> from_float;
  for (size_t offset = 0; offset < six_channel_frames; offset += 1024) {
    const size_t frames = std::min<size_t>(1024, six_channel_frames - offset);
    const auto& pcm = multichannel.convert(reinterpret_cast<const uint8_t*>(six_channel.data() + offset * 6), frames);
    from_float.insert(from_float.end(), pcm.begin(), pcm.end());
  }
  const auto& float_tail = multichannel.convert(nullptr, 0);
  from_float.insert(from_float.end(), float_tail.begin(), float_tail.end());
  const size_t float_frames = from_float.size() / 2;
  require(float_frames >= 4736 && float_frames <= 4864, "44100 Hz six-channel float mix did not resample to 0.1 s at 48 kHz");
  require(tonePower(from_float, 0, goertzel_1khz) > 10 * tonePower(from_float, 0, goertzel_3khz),
          "44100 Hz six-channel float mix lost its 1 kHz tone");
  require(tonePower(from_float, 1, goertzel_1khz) > 10 * tonePower(from_float, 1, goertzel_3khz),
          "44100 Hz six-channel float mix is not stereo");

  const size_t stereo_frames = 4800;
  std::vector<int16_t> stereo(stereo_frames * 2);
  for (size_t frame = 0; frame < stereo_frames; ++frame) {
    const int16_t value = int16_t(8192 * std::sin(2 * tone_pi * 1000 * double(frame) / 48000));
    stereo[frame * 2] = value;
    stereo[frame * 2 + 1] = value;
  }
  relay::MixConverter plain({48000, 2, 0, relay::MixSample::s16});
  std::vector<int16_t> from_s16;
  for (size_t offset = 0; offset < stereo_frames; offset += 1024) {
    const size_t frames = std::min<size_t>(1024, stereo_frames - offset);
    const auto& pcm = plain.convert(reinterpret_cast<const uint8_t*>(stereo.data() + offset * 2), frames);
    from_s16.insert(from_s16.end(), pcm.begin(), pcm.end());
  }
  const auto& s16_tail = plain.convert(nullptr, 0);
  from_s16.insert(from_s16.end(), s16_tail.begin(), s16_tail.end());
  const size_t s16_out = from_s16.size() / 2;
  require(s16_out >= 4736 && s16_out <= 4864, "48000 Hz stereo s16 mix did not keep 0.1 s at 48 kHz");
  require(tonePower(from_s16, 0, goertzel_1khz) > 10 * tonePower(from_s16, 0, goertzel_3khz),
          "48000 Hz stereo s16 mix lost its 1 kHz tone");
}
static void mixConverterRejectsInvalidFormat() {
  bool threw = false;
  try {
    relay::MixConverter invalid({48000, 0, 0, relay::MixSample::s16});
  } catch (const std::exception&) {
    threw = true;
  }
  require(threw, "a mix format without channels was accepted");
}
#endif

static void audioSinkWaitsForCallback() {
  relay::macos::AudioSink sink;
  std::atomic<bool> entered{false}, released{false}, detached{false}, delivered{false};
  sink.attach([&](const int16_t*, size_t, uint64_t) {
    entered = true;
    while (!released.load()) std::this_thread::sleep_for(1ms);
  }, {});
  std::thread callback([&] { delivered = sink.deliver(nullptr, 0, 0); });
  while (!entered.load()) std::this_thread::sleep_for(1ms);
  std::thread stopper([&] { sink.detach(); detached = true; });
  std::this_thread::sleep_for(100ms);
  require(!detached.load(), "detach returned while an audio callback was still running");
  released = true;
  callback.join();
  stopper.join();
  require(delivered.load(), "an attached sink did not deliver audio");
  require(detached.load(), "detach did not return after the audio callback finished");
  require(!sink.deliver(nullptr, 0, 0), "a detached sink still delivered audio");
}

static void audioSinkDetachesFromOwnCallback() {
  relay::macos::AudioSink sink;
  std::atomic<bool> returned{false};
  sink.attach([&](const int16_t*, size_t, uint64_t) { sink.detach(); returned = true; }, {});
  std::thread watchdog([&] {
    for (int waited = 0; waited < 500 && !returned.load(); ++waited) std::this_thread::sleep_for(10ms);
    if (!returned.load()) {
      std::fputs("audio sink: detach inside its own callback deadlocked\n", stderr);
      std::_Exit(1);
    }
  });
  const bool delivered = sink.deliver(nullptr, 0, 0);
  watchdog.join();
  require(delivered, "an attached sink did not deliver audio");
  require(returned.load(), "detach inside the audio callback never returned");
  require(!sink.deliver(nullptr, 0, 0), "a detached sink still delivered audio");
}

static void audioSinkWaitsForErrorCallback() {
  relay::macos::AudioSink sink;
  std::atomic<bool> entered{false}, released{false}, detached{false}, failed{false};
  sink.attach({}, [&](const std::string&) {
    entered = true;
    while (!released.load()) std::this_thread::sleep_for(1ms);
  });
  std::thread callback([&] { failed = sink.fail("desktop audio stopped"); });
  while (!entered.load()) std::this_thread::sleep_for(1ms);
  std::thread stopper([&] { sink.detach(); detached = true; });
  std::this_thread::sleep_for(100ms);
  require(!detached.load(), "detach returned while an audio error callback was still running");
  released = true;
  callback.join();
  stopper.join();
  require(failed.load(), "an attached sink did not report an audio error");
  require(detached.load(), "detach did not return after the audio error callback finished");
  require(!sink.fail("desktop audio stopped"), "a detached sink still reported audio errors");
}
static void scaledSurfaceFitsLevel52(int width, int height, unsigned fps) {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureSettings settings = capture_settings;
  settings.fps = fps;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      settings, [state, width, height] { return std::make_unique<CpuSource>(state, width, height); });
  std::string error; require(encoder.start(error), error.c_str());
  const auto stream = encoder.dimensions();
  require(stream.first < width && stream.second < height, "oversized surface was not scaled down");
  encoder.beginSession(22);
  encoder.setFlowControl(22, 2, 8000000, false, 0);
  const auto initial = frames.at(0);
  require(initial.width == stream.first && initial.height == stream.second && initial.keyframe,
          "scaled initial IDR dimensions mismatch");
  uint8_t sps_level = 0;
  const auto& bytes = initial.annex_b;
  for (size_t i = 0; i + 6 < bytes.size(); ++i) {
    if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1 && (bytes[i + 3] & 31) == 7) {
      sps_level = bytes[i + 6];
      break;
    }
  }
  require(sps_level > 0 && sps_level <= 52, "scaled stream SPS level exceeds H.264 level 5.2");
  decodedPixel(initial, false, stream.first, stream.second);
  encoder.stop();
}
static void restartKeepsSession() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state] { return std::make_unique<CpuSource>(state); });
  std::string error;
  require(encoder.start(error), error.c_str());
  encoder.beginSession(23);
  const auto first = frames.at(0);
  require(first.generation == 23 && first.sequence == 1, "restart test initial frame");
  encoder.acknowledge(23, 1);
  state->red = true; state->damage();
  const auto second = frames.at(1);
  require(second.generation == 23 && second.sequence == 2, "restart test second frame");
  encoder.acknowledge(23, 2);
  require(encoder.restart(error), error.c_str());
  state->damage();
  const auto third = frames.at(2);
  require(third.generation == 23 && third.sequence == 3 && third.keyframe,
          "restart must keep the viewer's generation and sequence and resume with a keyframe");
  encoder.stop();
}
static void restartAfterFailedStartKeepsSession() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  std::atomic<int> starts{0};
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state, &starts]() -> std::unique_ptr<relay::CaptureSource> {
        if (starts++ == 1) return nullptr;
        return std::make_unique<CpuSource>(state);
      });
  std::string error;
  require(encoder.start(error), error.c_str());
  encoder.beginSession(24);
  const auto first = frames.at(0);
  require(first.generation == 24 && first.sequence == 1, "failed restart test initial frame");
  encoder.acknowledge(24, 1);
  state->red = true; state->damage();
  const auto second = frames.at(1);
  require(second.generation == 24 && second.sequence == 2, "failed restart test second frame");
  encoder.acknowledge(24, 2);
  require(!encoder.restart(error) && !error.empty(), "failing source restart reported success");
  require(!encoder.error().empty(), "failing source restart lost its error");
  error.clear();
  require(encoder.restart(error), error.c_str());
  state->damage();
  const auto third = frames.at(2);
  require(third.generation == 24 && third.sequence == 3 && third.keyframe,
          "restart after a failed start must keep the session and resume the sequence");
  encoder.stop();
}
static void beginSessionWhileFailedThenRestartResumes() {
  auto state = std::make_shared<SourceState>(); Frames frames;
  std::atomic<int> starts{0};
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state, &starts]() -> std::unique_ptr<relay::CaptureSource> {
        if (starts++ == 1) return nullptr;
        return std::make_unique<CpuSource>(state);
      });
  std::string error;
  require(encoder.start(error), error.c_str());
  encoder.beginSession(25);
  const auto first = frames.at(0);
  require(first.generation == 25 && first.sequence == 1, "reconnect test initial frame");
  encoder.endSession(25);
  require(!encoder.restart(error), "expected failed restart while idle");
  encoder.beginSession(26);
  error.clear();
  require(encoder.restart(error), error.c_str());
  state->damage();
  const auto resumed = frames.at(1);
  require(resumed.generation == 26 && resumed.sequence == 1 && resumed.keyframe,
          "viewer attaching while capture is failed must receive a keyframe after restart");
  encoder.stop();
}

/** Fake encoder that passes its probe, then fails every later submit or reset while counting each call. */
class DyingEncoder final : public relay::VideoEncoder {
 public:
  DyingEncoder(std::string name, std::atomic<unsigned>* calls, bool fail_async)
      : name_(std::move(name)), calls_(calls), fail_async_(fail_async), y_(640 * 360, 16), uv_(640 * 180, 128) {}

  const std::string& name() const override { return name_; }
  bool hardware() const override { return true; }
  relay::EncoderInput inputFormat() const override { return relay::EncoderInput::nv12; }
  relay::EncoderPlanes planes() override { return {{y_.data(), uv_.data()}, {640, 640}}; }

  bool submit(const relay::EncodeRequest& req, std::string& error) override {
    ++*calls_;
    if (!probed_) {
      probed_ = true;
      queue(req, relay::EncodeStatus::encoded, true, {});
      return true;
    }
    if (fail_async_) {
      queue(req, relay::EncodeStatus::failed, false, "hardware encode failed");
      return true;
    }
    error = "hardware submit failed";
    return false;
  }

  bool poll(std::vector<relay::EncodeResult>& out, bool) override {
    ++*calls_;
    if (ready_.empty()) return false;
    while (!ready_.empty()) {
      out.push_back(std::move(ready_.front()));
      ready_.pop_front();
    }
    return true;
  }

  void flush(std::vector<relay::EncodeResult>& out) override { poll(out, false); }

  /** Succeeds for the probe reset so the encoder opens, then rejects every later reset. */
  bool reset(std::string& error) override {
    ++*calls_;
    if (++resets_ == 1) return true;
    error = name_ + " reset rejected";
    return false;
  }

 private:
  void queue(const relay::EncodeRequest& req, relay::EncodeStatus status, bool keyframe, std::string error) {
    relay::EncodeResult result;
    result.status = status;
    result.pts_us = req.pts_us;
    result.tag = req.tag;
    result.keyframe = keyframe;
    result.encode_ns = 1000000;
    result.error = std::move(error);
    if (status == relay::EncodeStatus::encoded) {
      result.annex_b = {0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x20, 0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80,
                        0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21};
    }
    ready_.push_back(std::move(result));
  }

  std::string name_;
  std::atomic<unsigned>* calls_;
  bool fail_async_;
  bool probed_ = false;
  unsigned resets_ = 0;
  std::vector<uint8_t> y_, uv_;
  std::deque<relay::EncodeResult> ready_;
};

static void fatalEncoderFailureStopsWorker(bool fail_async) {
  auto state = std::make_shared<SourceState>();
  std::atomic<unsigned> calls{0}, published{0};
  relay::EncoderFactories factories;
  factories.hardware = [&](const relay::EncoderConfig&, relay::EncoderReadyCallback, std::string&) {
    return std::make_unique<DyingEncoder>("dying_hw", &calls, fail_async);
  };
  factories.software = [](const relay::EncoderConfig&, relay::EncoderReadyCallback, std::string& error) {
    error = "software encoder unavailable";
    return std::unique_ptr<relay::VideoEncoder>();
  };
  relay::CaptureEncoder encoder(
      [&](std::shared_ptr<const relay::EncodedFrame>) { ++published; return true; },
      capture_settings, [state] { return std::make_unique<CpuSource>(state, 640, 360); }, {}, factories);
  std::string error;
  require(encoder.start(error), error.c_str());
  encoder.beginSession(31);
  const auto deadline = std::chrono::steady_clock::now() + 4s;
  while (encoder.error().empty() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(20ms);
  require(encoder.error().find("software encoder unavailable") != std::string::npos,
          "hardware failure without a software fallback did not stop capture");
  const unsigned calls_at_fatal = calls.load();
  std::this_thread::sleep_for(200ms);
  require(calls == calls_at_fatal, "capture kept calling the encoder after a fatal transition");
  require(published == 0, "a fatal encoder failure published a frame");
  encoder.stop();
  relay::EncoderController::clearCooldowns();
}

static void failedSoftwareResetStopsWorker() {
  auto state = std::make_shared<SourceState>();
  state->invalid = 1;
  std::atomic<unsigned> calls{0}, published{0};
  relay::EncoderFactories factories;
  factories.software = [&](const relay::EncoderConfig&, relay::EncoderReadyCallback, std::string&) {
    return std::make_unique<DyingEncoder>("dying_sw", &calls, false);
  };
  relay::CaptureSettings settings = capture_settings;
  settings.encoder = "x264";
  relay::CaptureEncoder encoder(
      [&](std::shared_ptr<const relay::EncodedFrame>) { ++published; return true; },
      settings, [state] { return std::make_unique<CpuSource>(state, 640, 360); }, {}, factories);
  std::string error;
  require(encoder.start(error), error.c_str());
  encoder.beginSession(34);
  const auto deadline = std::chrono::steady_clock::now() + 4s;
  while (encoder.error().empty() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(20ms);
  require(encoder.error().find("dying_sw reset rejected") != std::string::npos,
          "a failed software reset after a capture error did not stop the worker");
  const unsigned calls_at_fatal = calls.load();
  std::this_thread::sleep_for(300ms);
  require(calls == calls_at_fatal, "capture kept calling the encoder after a failed reset");
  require(published == 0, "a capture error published a frame");
  encoder.stop();
}

/** Oversized source whose second capture changes pixels the first partial view never covered. */
class ShadowBootstrapSource final : public relay::CaptureSource {
 public:
  ShadowBootstrapSource(std::shared_ptr<SourceState> s, int w, int h)
      : state(std::move(s)), width(w), height(h), pixels(size_t(w) * size_t(h) * 4) {
    paint(0, 0, width, height, 96, 176, 32);
  }

  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override { return {width, height}; }
  bool drainDamage() override { return state->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }

  /** Returns only the damaged square while leaving a second change for the later full snapshot. */
  relay::FrameView captureChanged(bool full) override {
    if (full) return fullView();
    paint(0, 0, 256, 256, 48, 64, 192);
    pending_damage = true;
    return {pixels.data(), width * 4, 256, 256, relay::PixelFormat::BGRA, 0, 0};
  }

  /** Returns the full frame after changing pixels outside every rectangle reported so far. */
  relay::FrameView capture() override {
    paint(width - 512, height - 512, 256, 256, 48, 64, 192);
    return fullView();
  }

  /** Reports the first partial damage once, then reports damage as unknown. */
  bool changedRects(std::vector<relay::DamageRect>& out) override {
    if (!pending_damage) return false;
    pending_damage = false;
    out.push_back({0, 0, 256, 256});
    return true;
  }

 private:
  void paint(int x, int y, int w, int h, uint8_t b, uint8_t g, uint8_t r) {
    for (int row = y; row < y + h; ++row)
      for (int col = x; col < x + w; ++col) {
        uint8_t* p = pixels.data() + (size_t(row) * size_t(width) + size_t(col)) * 4u;
        p[0] = b; p[1] = g; p[2] = r; p[3] = 255;
      }
  }

  relay::FrameView fullView() const {
    return {pixels.data(), width * 4, width, height, relay::PixelFormat::BGRA, 0, 0};
  }

  std::shared_ptr<SourceState> state;
  int width, height;
  std::vector<uint8_t> pixels;
  bool pending_damage = false;
};

/** Decodes a frame sequence and returns the RGB pixel at one point of the last decoded frame. */
static std::vector<int> decodedRgbAt(const std::vector<relay::EncodedFrame>& sequence, int width, int height,
                                     int x, int y) {
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
  require(codec, "H264 decoder unavailable");
  AVCodecContext* decoder = avcodec_alloc_context3(codec);
  AVFrame* frame = av_frame_alloc();
  AVPacket* packet = av_packet_alloc();
  SwsContext* converter = nullptr;
  std::vector<int> pixel;
  try {
    require(decoder && frame && packet, "decoder allocation failed");
    require(avcodec_open2(decoder, codec, nullptr) >= 0, "decoder open failed");
    for (const auto& encoded : sequence) {
      require(av_new_packet(packet, int(encoded.annex_b.size())) >= 0, "packet allocation failed");
      std::copy(encoded.annex_b.begin(), encoded.annex_b.end(), packet->data);
      require(avcodec_send_packet(decoder, packet) >= 0, "decoder rejected a frame");
      require(avcodec_receive_frame(decoder, frame) >= 0, "decoder did not return a frame");
      av_packet_unref(packet);
    }
    require(frame->width == width && frame->height == height, "decoded dimensions differ");
    converter = sws_getContext(width, height, AVPixelFormat(frame->format), width, height,
                               AV_PIX_FMT_RGB24, SWS_POINT, nullptr, nullptr, nullptr);
    require(converter, "RGB decoder conversion failed");
    const int* coefficients = sws_getCoefficients(SWS_CS_ITU709);
    require(sws_setColorspaceDetails(converter, coefficients, 0, coefficients, 1, 0, 1 << 16, 1 << 16) >= 0,
            "decoder colorspace failed");
    std::vector<uint8_t> rgb(size_t(width) * size_t(height) * 3u);
    uint8_t* planes[] = {rgb.data(), nullptr, nullptr, nullptr};
    int strides[] = {width * 3, 0, 0, 0};
    require(sws_scale(converter, frame->data, frame->linesize, 0, height, planes, strides) == height,
            "decoded RGB conversion incomplete");
    const size_t offset = (size_t(y) * size_t(width) + size_t(x)) * 3u;
    pixel = {rgb[offset], rgb[offset + 1], rgb[offset + 2]};
  } catch (...) {
    sws_freeContext(converter); av_packet_free(&packet); av_frame_free(&frame);
    avcodec_free_context(&decoder); throw;
  }
  sws_freeContext(converter); av_packet_free(&packet); av_frame_free(&frame);
  avcodec_free_context(&decoder);
  return pixel;
}

static void shadowBootstrapKeepsOffRectChanges() {
  constexpr int width = 5120, height = 2880, square = 256;
  auto state = std::make_shared<SourceState>();
  Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state, width, height] { return std::make_unique<ShadowBootstrapSource>(state, width, height); });
  std::string error;
  require(encoder.start(error), error.c_str());
  const auto stream = encoder.dimensions();
  require(stream.first < width && stream.second < height, "shadow bootstrap test needs a scaled stream");
  encoder.beginSession(32);
  const auto initial = frames.at(0);
  require(initial.keyframe, "shadow bootstrap test initial frame was not an IDR");
  encoder.acknowledge(32, 1);
  state->damage();
  const auto publish_deadline = std::chrono::steady_clock::now() + 3s;
  while (std::chrono::steady_clock::now() < publish_deadline) {
    { std::lock_guard<std::mutex> lock(frames.mutex);
      if (frames.items.size() > 1) break;
    }
    std::this_thread::sleep_for(10ms);
  }
  std::this_thread::sleep_for(150ms);
  encoder.stop();
  std::vector<relay::EncodedFrame> sequence;
  {
    std::lock_guard<std::mutex> lock(frames.mutex);
    sequence = frames.items;
  }
  require(sequence.size() > 1, "the bootstrap frame after partial damage was not published");
  const int inside_x = int(int64_t(square / 2) * stream.first / width);
  const int inside_y = int(int64_t(square / 2) * stream.second / height);
  const int outside_x = int(int64_t(width - 512 + square / 2) * stream.first / width);
  const int outside_y = int(int64_t(height - 512 + square / 2) * stream.second / height);
  const auto inside = decodedRgbAt(sequence, stream.first, stream.second, inside_x, inside_y);
  const auto outside = decodedRgbAt(sequence, stream.first, stream.second, outside_x, outside_y);
  const auto is_red = [](const std::vector<int>& rgb) {
    return std::abs(rgb[0] - 192) <= 16 && std::abs(rgb[1] - 64) <= 16 && std::abs(rgb[2] - 48) <= 16;
  };
  require(is_red(inside), "the damaged sub-rect was lost from the bootstrap frame");
  require(is_red(outside), "a change outside the first partial rect was dropped from the bootstrap frame");
}

/** Source that never stops reporting damage while its pixels stay identical. */
class FloodSource final : public relay::CaptureSource {
 public:
  FloodSource(std::shared_ptr<SourceState> s, int w, int h)
      : state(std::move(s)), width(w), height(h), pixels(size_t(w) * size_t(h) * 4, 128) {
    for (size_t i = 3; i < pixels.size(); i += 4) pixels[i] = 255;
  }

  relay::WaitHandle fd() const override { return state->wake.handle(); }
  std::pair<int, int> dimensions() const override { return {width, height}; }
  bool drainDamage() override {
    state->wake.consume();
    return true;
  }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::FrameView capture() override {
    ++state->captures;
    return {pixels.data(), width * 4, width, height, relay::PixelFormat::BGRA};
  }

 private:
  std::shared_ptr<SourceState> state;
  int width, height;
  std::vector<uint8_t> pixels;
};

static void damageFloodStaysPaced() {
  auto state = std::make_shared<SourceState>();
  Frames frames;
  relay::CaptureEncoder encoder([&](std::shared_ptr<const relay::EncodedFrame> f) { return frames.publish(std::move(f)); },
      capture_settings, [state] { return std::make_unique<FloodSource>(state, 640, 360); });
  std::string error;
  require(encoder.start(error), error.c_str());
  encoder.beginSession(33);
  encoder.setFlowControl(33, 1u << 20, 8000000, false, 0);
  frames.at(0);
  const unsigned before = state->captures;
  const auto begin = std::chrono::steady_clock::now();
  const auto until = begin + 1s;
  while (std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(5ms);
  const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
  const unsigned captures = state->captures - before;
  encoder.stop();
  const unsigned paced = unsigned(elapsed * double(capture_settings.fps));
  require(captures <= paced + relay::CaptureBucket::burst + 1,
          "continuous damage bypassed the capture token bucket");
  require(captures >= std::max(10u, paced / 2), "continuous damage starved capture pacing");
}

int main() {
  try {
    healthySource(); runtimeSize(1920, 1080); runtimeSize(1366, 768); runtimeSize(3840, 2160);
    runtimeSize(1280, 720, 120);
    scaledSurfaceFitsLevel52(6016, 3384, 60);
    scaledSurfaceFitsLevel52(3008, 1692, 120);
    fullScreenDamage(1920, 1080); fullScreenDamage(1366, 768);
    dynamicResizeRebindsSource();
    resizeRaceDuringCaptureRebindsImmediately();
    identicalDamageRefines(); invalidSource(1); invalidSource(2);
    restartKeepsSession(); restartAfterFailedStartKeepsSession(); beginSessionWhileFailedThenRestartResumes();
    fatalEncoderFailureStopsWorker(false); fatalEncoderFailureStopsWorker(true);
    failedSoftwareResetStopsWorker();
    shadowBootstrapKeepsOffRectChanges(); damageFloodStaysPaced();
    bufferedDamageDrainedWithoutWake();
    watcherCatchesStreamAddedDuringSnapshot(); watcherIgnoresRemovedSnapshotEntry();
    watcherDropsLateReplyForRemovedStream(); watcherClearsMissingStreams();
    watcherExcludesCorkedInternalAndMeterStreams(); watcherRebuildsOnReconnect();
#ifdef RELAY_AUDIO
    mixConverterConvertsFormats(); mixConverterRejectsInvalidFormat();
#endif
    audioSinkWaitsForCallback(); audioSinkDetachesFromOwnCallback(); audioSinkWaitsForErrorCallback();
#ifdef __APPLE__
    zeroCopyRefinementPreservesImage();
#endif
    std::puts("backend source: decoded fresh IDRs, damage, refinement, idle, shutdown, invalid frames, mic demand watcher, audio sink"
#ifdef RELAY_AUDIO
              " and mix converter"
#endif
              " passed");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "backend source: %s\n", error.what()); return 1;
  }
}
