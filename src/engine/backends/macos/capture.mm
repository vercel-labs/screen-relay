#include "core/capture-errors.hpp"
#include "core/capture-source.hpp"
#include "core/wait.hpp"
#include "backends/macos/audio-sink.hpp"
#include "backends/macos/audio.hpp"
#include "backends/macos/display.hpp"
#include "backends/macos/frame-tap.hpp"
#include "backends/macos/health.hpp"
#include "core/capture-telemetry.hpp"
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace relay {
namespace macos {
struct CaptureState;
}
}

@interface RelayCaptureOutput : NSObject <SCStreamOutput, SCStreamDelegate> {
 @public
  std::weak_ptr<relay::macos::CaptureState> state;
}
@end

namespace relay {
namespace macos {
namespace {
constexpr size_t max_pending_rects = 256;

double nowSeconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string errorMessage(NSError* error, const char* action) {
  if (error.code == SCStreamErrorUserDeclined)
    return "Screen Recording permission is missing. In System Settings > Privacy & Security > Screen & System Audio Recording, enable the app that started relay, then restart it";
  const char* description = error.localizedDescription.UTF8String;
  return std::string(action) + ": " + (description ? description : "unknown error") + " (" + std::to_string(error.code) + ")";
}

class SharedCapture;

constexpr const char* audio_unavailable = "Desktop audio capture is unavailable";

class AudioAvailability {
 public:
  bool available() const {
    std::lock_guard<std::mutex> lock(mutex);
    return !failure;
  }
  void reset() {
    std::lock_guard<std::mutex> lock(mutex);
    failure.reset();
  }
  void disable() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure) failure.emplace();
  }
  void disable(std::weak_ptr<SharedCapture> capture, std::string message) {
    std::lock_guard<std::mutex> lock(mutex);
    failure = Failure{std::move(capture), std::move(message)};
  }
  std::optional<std::string> reason(const std::weak_ptr<SharedCapture>& capture) const {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure) return std::nullopt;
    if (!capture.owner_before(failure->capture) && !failure->capture.owner_before(capture) && !failure->message.empty()) {
      return failure->message;
    }
    return audio_unavailable;
  }

 private:
  struct Failure {
    std::weak_ptr<SharedCapture> capture;
    std::string message;
  };
  mutable std::mutex mutex;
  std::optional<Failure> failure;
};

AudioAvailability& audioAvailability() {
  static AudioAvailability availability;
  return availability;
}

/// Reports whether desktop audio can be requested now, which is false before macOS 13 and after any audio failure.
bool audioWanted() {
  if (@available(macOS 13.0, *)) return audioAvailability().available();
  return false;
}

/// Reports whether a ScreenCaptureKit error belongs to desktop audio, so video is never failed for it.
bool audioFailure(NSError* error) {
  if (@available(macOS 13.0, *))
    return [error.domain isEqualToString:SCStreamErrorDomain] &&
           (error.code == SCStreamErrorFailedToStartAudioCapture || error.code == SCStreamErrorFailedToStopAudioCapture);
  return false;
}

struct ContentResult {
  std::mutex mutex;
  std::condition_variable ready;
  bool done = false;
  SCShareableContent* content = nil;
  NSError* error = nil;
};

struct StartResult {
  std::mutex mutex;
  std::condition_variable ready;
  bool done = false, abandoned = false;
  NSError* error = nil;
};

class PixelLock {
 public:
  explicit PixelLock(CVPixelBufferRef value) : buffer(value) {
    if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
      throw std::runtime_error("Locking the screen capture image failed");
  }
  ~PixelLock() { unlock(); }
  void unlock() {
    if (buffer) { CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly); buffer = nullptr; }
  }
 private:
  CVPixelBufferRef buffer;
};

/// Releases a retained CVPixelBufferRef when it leaves scope.
struct BufferRelease {
  CVPixelBufferRef buf = nullptr;
  ~BufferRelease() {
    if (buf) CVPixelBufferRelease(buf);
  }
};

class MacCapture;
}

/** Holds the latest retained ScreenCaptureKit CVPixelBuffer, failure state, subscribed sources, and the audio sink. */
struct CaptureState {
  explicit CaptureState(Display selected) : display(selected) {
    requireSurfaceSize(display.width, display.height);
    telemetry.start(nowSeconds());
  }
  ~CaptureState() {
    if (latest_buffer) CVPixelBufferRelease(latest_buffer);
  }
  struct TapEntry {
    int id;
    TapRect rect;
    FrameTap callback;
  };
  Display display;
  std::mutex mutex;
  std::condition_variable arrived;
  CVPixelBufferRef latest_buffer = nullptr;
  CMTime latest_pts = kCMTimeInvalid;
  std::vector<MacCapture*> sources;
  std::vector<TapEntry> taps;
  std::mutex telemetryMutex;
  CaptureTelemetry telemetry;
  std::atomic<bool> retired{false};
  bool haveFrame = false;
  std::string failure;
  AudioSink sink;
  std::mutex restart_mutex;
  std::function<void()> audio_restart;

  void fail(const std::string& message);
  void audioStopped(const std::string& message);
  void checkDisplay();
  void frame(CMSampleBufferRef sample);
  void audio(CMSampleBufferRef sample);
  void setAudioRestart(std::function<void()> hook);
};

namespace {
std::mutex tapStateMutex;
std::weak_ptr<CaptureState> tapState;
std::mutex terminalMutex;
std::string terminalFailure;

void latchTerminalFailure(const std::string& message) {
  if (!terminalCaptureError(message)) return;
  std::lock_guard<std::mutex> lock(terminalMutex);
  if (terminalFailure.empty()) terminalFailure = message;
}

std::string latchedTerminalFailure() {
  std::lock_guard<std::mutex> lock(terminalMutex);
  return terminalFailure;
}

/** Explicit lifecycle state of one SharedCapture ScreenCaptureKit stream. */
enum class CaptureStreamState : uint8_t { idle, running, retired, stopped };

/** Shares one ScreenCaptureKit display stream across capture consumers. */
class SharedCapture final : public std::enable_shared_from_this<SharedCapture> {
 public:
  static std::weak_ptr<SharedCapture> current;
  static std::recursive_mutex lifecycleMutex;

  static std::shared_ptr<SharedCapture> shared() {
    std::lock_guard<std::recursive_mutex> lock(lifecycleMutex);
    auto existing = current.lock();
    const std::string terminal = latchedTerminalFailure();
    if (!terminal.empty()) throw std::runtime_error(terminal);
    if (existing && existing->failed()) {
      const std::string failure = existing->failure();
      latchTerminalFailure(failure);
      if (terminalCaptureError(failure)) throw std::runtime_error(failure);
    }
    if (!existing || existing->failed() || existing->retired()) {
      if (existing) existing->stop();
      existing = std::make_shared<SharedCapture>();
      try {
        existing->start();
      } catch (const std::exception& error) {
        latchTerminalFailure(error.what());
        throw;
      }
      current = existing;
    }
    return existing;
  }

  SharedCapture() : state(std::make_shared<CaptureState>(findDisplay())) {
    std::lock_guard<std::mutex> lock(tapStateMutex);
    tapState = state;
  }
  ~SharedCapture() { stop(); }
  /// Installs the audio restart hook and starts a stream with desktop audio when it is available.
  void start() {
    std::weak_ptr<SharedCapture> weak = weak_from_this();
    state->setAudioRestart([weak] {
      if (auto capture = weak.lock())
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ capture->restartWithoutAudio(); });
    });
    std::lock_guard<std::mutex> lock(stream_mutex);
    if (stream_state == CaptureStreamState::stopped || stream_state == CaptureStreamState::retired) return;
    startStream(audioWanted());
    stream_state = CaptureStreamState::running;
  }
  /// Stops the current stream synchronously once any in-flight start or audio restart has finished.
  void stop() {
    std::lock_guard<std::mutex> lock(stream_mutex);
    if (stream_state == CaptureStreamState::stopped) return;
    stream_state = CaptureStreamState::stopped;
    stopStream();
  }
  bool failed() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return !state->failure.empty();
  }
  std::string failure() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->failure;
  }
  /// Marks this capture as replaced so new consumers open a fresh stream even if another consumer still holds this one.
  void retire() {
    {
      std::lock_guard<std::mutex> lock(stream_mutex);
      if (stream_state != CaptureStreamState::stopped) stream_state = CaptureStreamState::retired;
    }
    if (auto currentState = state) currentState->retired = true;
  }
  bool retired() const {
    std::lock_guard<std::mutex> lock(stream_mutex);
    return stream_state == CaptureStreamState::retired || stream_state == CaptureStreamState::stopped;
  }
  std::shared_ptr<CaptureState> state;
 private:
  /// Builds the stream, and when desktop audio was requested, retries once screen-only after a non-terminal failure.
  void startStream(bool audio) {
    if (!audio) {
      openStream(false);
      return;
    }
    try {
      openStream(true);
    } catch (const std::exception& error) {
      std::string reason = error.what();
      latchTerminalFailure(reason);
      if (terminalCaptureError(reason)) throw;
      stopStream();
      openStream(false);
      audioAvailability().disable(weak_from_this(), std::move(reason));
    }
  }
  /// Creates and starts one stream, with desktop audio only when requested, and throws on any failure.
  void openStream(bool audio) {
    @autoreleasepool {
      auto contentResult = std::make_shared<ContentResult>();
      [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent* content, NSError* error) {
          std::lock_guard<std::mutex> lock(contentResult->mutex);
          contentResult->content = content;
          contentResult->error = error;
          contentResult->done = true;
          contentResult->ready.notify_one();
        }];
      std::unique_lock<std::mutex> lock(contentResult->mutex);
      if (!contentResult->ready.wait_for(lock, std::chrono::seconds(10), [&] { return contentResult->done; }))
        throw std::runtime_error("Timed out listing displays for screen capture");
      if (contentResult->error) throw std::runtime_error(errorMessage(contentResult->error, "Listing displays for screen capture"));
      SCDisplay* selected = nil;
      for (SCDisplay* candidate in contentResult->content.displays)
        if (candidate.displayID == state->display.id) { selected = candidate; break; }
      if (!selected) throw std::runtime_error("The selected display is not available for screen capture");
      lock.unlock();
      SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:selected excludingWindows:@[]];
      SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
      config.width = state->display.width;
      config.height = state->display.height;
      config.pixelFormat = kCVPixelFormatType_32BGRA;
      config.colorSpaceName = kCGColorSpaceSRGB;
      config.showsCursor = NO;
      config.queueDepth = 4;
      config.minimumFrameInterval = kCMTimeZero;
      if (@available(macOS 13.0, *)) {
        if (audio) {
          config.capturesAudio = YES;
          config.sampleRate = 48000;
          config.channelCount = 2;
          config.excludesCurrentProcessAudio = YES;
        }
      }
      output = [[RelayCaptureOutput alloc] init];
      output->state = state;
      queue = dispatch_queue_create("relay.macos.capture", DISPATCH_QUEUE_SERIAL);
      stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:output];
      NSError* outputError = nil;
      if (![stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&outputError])
        throw std::runtime_error(errorMessage(outputError, "Adding screen capture output"));
      outputAdded = true;
      if (audio) {
        if (@available(macOS 13.0, *)) {
          audio_queue = dispatch_queue_create("relay.macos.audio", DISPATCH_QUEUE_SERIAL);
          NSError* audioError = nil;
          if (![stream addStreamOutput:output type:SCStreamOutputTypeAudio sampleHandlerQueue:audio_queue error:&audioError])
            throw std::runtime_error(errorMessage(audioError, "Adding desktop audio output"));
          audioOutputAdded = true;
        }
      }
      auto result = std::make_shared<StartResult>();
      SCStream* starting = stream;
      [stream startCaptureWithCompletionHandler:^(NSError* startError) {
        std::lock_guard<std::mutex> guard(result->mutex);
        if (result->abandoned) {
          if (!startError) [starting stopCaptureWithCompletionHandler:nil];
          return;
        }
        result->error = startError;
        result->done = true;
        result->ready.notify_one();
      }];
      std::unique_lock<std::mutex> startLock(result->mutex);
      if (!result->ready.wait_for(startLock, std::chrono::seconds(10), [&] { return result->done; })) {
        result->abandoned = true;
        throw std::runtime_error("Timed out starting screen capture");
      }
      NSError* startError = result->error;
      startLock.unlock();
      if (startError)
        throw std::runtime_error(errorMessage(startError, audio && audioFailure(startError) ? "Starting desktop audio capture" : "Starting screen capture"));
      started = true;
      if (audio) audioAvailability().reset();
      timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
      std::weak_ptr<CaptureState> weak = state;
      dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
      dispatch_source_set_event_handler(timer, ^{ if (auto current = weak.lock()) current->checkDisplay(); });
      dispatch_resume(timer);
    }
  }
  /// Releases the current stream, its queues, and its timer synchronously.
  void stopStream() {
    @autoreleasepool {
      if (timer) { dispatch_source_cancel(timer); timer = nil; }
      if (stream && started) {
        started = false;
        dispatch_semaphore_t completed = dispatch_semaphore_create(0);
        [stream stopCaptureWithCompletionHandler:^(NSError* error) {
          (void)error;
          dispatch_semaphore_signal(completed);
        }];
        if (dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0)
          std::cerr << "Timed out stopping screen capture\n";
      }
      if (stream && output && outputAdded) {
        outputAdded = false;
        [stream removeStreamOutput:output type:SCStreamOutputTypeScreen error:nil];
      }
      if (stream && output && audioOutputAdded) {
        audioOutputAdded = false;
        if (@available(macOS 13.0, *))
          [stream removeStreamOutput:output type:SCStreamOutputTypeAudio error:nil];
      }
      if (queue) dispatch_sync(queue, ^{});
      if (audio_queue) dispatch_sync(audio_queue, ^{});
      stream = nil;
      output = nil;
      queue = nil;
      audio_queue = nil;
    }
  }
  /// Replaces the stream with a video-only one on the same CaptureState, failing video only if that restart fails.
  void restartWithoutAudio() {
    if (!audioWanted()) return;
    std::string message;
    {
      std::lock_guard<std::mutex> lock(stream_mutex);
      if (stream_state != CaptureStreamState::running) return;
      audioAvailability().disable();
      stopStream();
      try {
        startStream(false);
      } catch (const std::exception& error) {
        message = error.what();
      }
    }
    if (!message.empty()) state->fail(message);
  }
  SCStream* stream = nil;
  RelayCaptureOutput* output = nil;
  dispatch_queue_t queue = nil;
  dispatch_queue_t audio_queue = nil;
  dispatch_source_t timer = nil;
  mutable std::mutex stream_mutex;
  CaptureStreamState stream_state = CaptureStreamState::idle;
  bool started = false, outputAdded = false, audioOutputAdded = false;
};

/** Provides zero-copy CVPixelBufferRef handles for GPU encoding and lazy CPU BGRA frames for software paths. */
class MacCapture final : public CaptureSource {
 public:
  MacCapture() : shared(SharedCapture::shared()), state(shared->state),
                 width(state->display.width), height(state->display.height) {
    if (!ready.valid()) throw std::runtime_error("Creating the capture pipe failed");
    ready.signal();
    std::unique_lock<std::mutex> lock(state->mutex);
    state->sources.push_back(this);
    if (!state->arrived.wait_for(lock, std::chrono::seconds(2), [&] { return state->haveFrame || !state->failure.empty(); })) {
      state->sources.erase(std::remove(state->sources.begin(), state->sources.end(), this), state->sources.end());
      throw std::runtime_error("Timed out waiting for the first screen capture frame");
    }
    if (!state->failure.empty()) {
      const std::string error = state->failure;
      state->sources.erase(std::remove(state->sources.begin(), state->sources.end(), this), state->sources.end());
      throw std::runtime_error(error);
    }
  }
  ~MacCapture() override {
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      state->sources.erase(std::remove(state->sources.begin(), state->sources.end(), this), state->sources.end());
    }
  }
  WaitHandle fd() const override { return ready.handle(); }
  std::pair<int, int> dimensions() const override { return {width, height}; }
  PixelFormat pixelFormat() const override { return PixelFormat::BGRA; }
  bool stale() const override { return state->retired.load(); }
  bool drainDamage() override {
    std::lock_guard<std::mutex> lock(mutex);
    ready.consume();
    return pendingFull || !pending.empty();
  }
  FrameView capture() override { return captureChanged(true); }
  FrameView captureNative(bool full) override {
    std::vector<DamageRect> rects;
    {
      std::lock_guard<std::mutex> lock(mutex);
      lastFull = full || pendingFull;
      rects.swap(pending);
      pendingFull = false;
      last = lastFull ? std::vector<DamageRect>{} : rects;
    }
    CVPixelBufferRef buffer = acquireLatestBuffer();
    return {nullptr, width * 4, width, height, PixelFormat::BGRA, 0, 0, buffer};
  }
  void releaseNative(void* handle) override {
    if (handle) CVPixelBufferRelease(static_cast<CVPixelBufferRef>(handle));
  }
  FrameView captureChanged(bool full) override {
    std::vector<DamageRect> rects;
    {
      std::lock_guard<std::mutex> lock(mutex);
      lastFull = full || pendingFull || front.empty();
      rects.swap(pending);
      pendingFull = false;
      last = lastFull ? std::vector<DamageRect>{} : rects;
    }
    CVPixelBufferRef buffer = acquireLatestBuffer();
    struct BufferGuard {
      CVPixelBufferRef ref;
      ~BufferGuard() { if (ref) CVPixelBufferRelease(ref); }
    } guard{buffer};
    if (front.empty()) front.resize(size_t(width) * size_t(height) * 4);
    PixelLock pixelsLock(buffer);
    const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
    const size_t stride = CVPixelBufferGetBytesPerRow(buffer);
    if (!pixels || stride < size_t(width) * 4)
      throw std::runtime_error("Screen capture returned an invalid image stride");
    if (lastFull) {
      for (int y = 0; y < height; ++y)
        std::memcpy(front.data() + size_t(y) * size_t(width) * 4, pixels + size_t(y) * stride, size_t(width) * 4);
    } else {
      for (const auto& rect : rects)
        for (int y = rect.y; y < rect.y + rect.height; ++y)
          std::memcpy(front.data() + (size_t(y) * width + rect.x) * 4,
                      pixels + size_t(y) * stride + size_t(rect.x) * 4, size_t(rect.width) * 4);
    }
    pixelsLock.unlock();
    return {front.data(), width * 4, width, height, PixelFormat::BGRA, 0, 0, nullptr};
  }
  bool changedRects(std::vector<DamageRect>& rects) override {
    std::lock_guard<std::mutex> lock(mutex);
    if (lastFull) return false;
    rects = last;
    return true;
  }
  void damaged(const std::vector<DamageRect>& rects, bool full) {
    std::lock_guard<std::mutex> lock(mutex);
    if (full || (!pendingFull && rects.size() > max_pending_rects - pending.size())) {
      pendingFull = true; pending.clear();
    } else if (!pendingFull) pending.insert(pending.end(), rects.begin(), rects.end());
    ready.signal();
  }
 private:
  CVPixelBufferRef acquireLatestBuffer() {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->failure.empty()) throw std::runtime_error(state->failure);
    if (!state->latest_buffer) throw std::runtime_error("Screen capture has no frame");
    return CVPixelBufferRetain(state->latest_buffer);
  }
  std::shared_ptr<SharedCapture> shared;
  std::shared_ptr<CaptureState> state;
  int width, height;
  Wake ready;
  std::mutex mutex;
  std::vector<uint8_t> front;
  std::vector<DamageRect> pending, last;
  bool pendingFull = true, lastFull = true;
};

/** Converts ScreenCaptureKit dirty rectangles to clipped pixel damage, or returns false when unavailable. */
bool dirtyRects(id value, int width, int height, std::vector<DamageRect>& rects) {
  if (![value isKindOfClass:[NSArray class]] || [value count] == 0) return false;
  for (id item in (NSArray*)value) {
    CGRect rect;
    if ([item isKindOfClass:[NSDictionary class]]) {
      if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)item, &rect)) return false;
    } else if ([item isKindOfClass:[NSValue class]] && std::strcmp([(NSValue*)item objCType], @encode(CGRect)) == 0) {
      [(NSValue*)item getValue:&rect size:sizeof(rect)];
    } else return false;
    const double x0 = CGRectGetMinX(rect), y0 = CGRectGetMinY(rect);
    const double x1 = CGRectGetMaxX(rect), y1 = CGRectGetMaxY(rect);
    if (!std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) || !std::isfinite(y1)) return false;
    const int left = int(std::floor(std::clamp(x0, 0.0, double(width))));
    const int top = int(std::floor(std::clamp(y0, 0.0, double(height))));
    const int right = int(std::ceil(std::clamp(x1, 0.0, double(width))));
    const int bottom = int(std::ceil(std::clamp(y1, 0.0, double(height))));
    if (right > left && bottom > top) rects.push_back({left, top, right - left, bottom - top});
  }
  return !rects.empty();
}
}

namespace {
std::weak_ptr<SharedCapture> SharedCapture::current;
std::recursive_mutex SharedCapture::lifecycleMutex;

/** Captures desktop audio from the shared ScreenCaptureKit stream on macOS 13 and later. */
class MacAudio final : public AudioBackend {
 public:
  explicit MacAudio(AudioBackendConfig settings) : config(settings) {}
  AudioCapabilities capabilities() const override {
    AudioCapabilities audio;
    audio.output = config.enable_output && audioAvailability().available();
    audio.loopback_mix = true;
    audio.sample_rate = 48000;
    return audio;
  }
  bool startOutput(AudioOutputCallback on_pcm, AudioErrorCallback on_error) override {
    if (!config.enable_output) return false;
    if (!audioAvailability().available()) {
      if (on_error) on_error(audio_unavailable);
      return false;
    }
    std::shared_ptr<SharedCapture> capture;
    try {
      capture = SharedCapture::shared();
    } catch (const std::exception& error) {
      if (on_error) on_error(error.what());
      return false;
    }
    if (auto failure = audioAvailability().reason(capture)) {
      if (on_error) on_error(*failure);
      return false;
    }
    capture->state->sink.attach(std::move(on_pcm), std::move(on_error));
    shared = std::move(capture);
    return true;
  }
  void stopOutput() override {
    if (!shared) return;
    shared->state->sink.detach();
    shared.reset();
  }
  bool startMicDemand(MicDemandCallback) override { return false; }
  void stopMicDemand() override {}
  bool writeMicPcm(const int16_t*, size_t) override { return false; }
  void flushMic() override {}
 private:
  AudioBackendConfig config;
  std::shared_ptr<SharedCapture> shared;
};
}  // namespace

std::unique_lock<std::recursive_mutex> holdCaptureLifecycle() {
  return std::unique_lock<std::recursive_mutex>(SharedCapture::lifecycleMutex);
}

std::string captureFailure() {
  const std::string terminal = latchedTerminalFailure();
  if (!terminal.empty()) return terminal;
  std::lock_guard<std::recursive_mutex> lock(SharedCapture::lifecycleMutex);
  auto capture = SharedCapture::current.lock();
  if (capture && capture->failed()) return capture->failure();
  return {};
}

void resetCapture() {
  std::lock_guard<std::recursive_mutex> lock(SharedCapture::lifecycleMutex);
  std::shared_ptr<SharedCapture> capture = SharedCapture::current.lock();
  SharedCapture::current.reset();
  if (capture) {
    capture->retire();
    capture->stop();
  }
  std::lock_guard<std::mutex> tapLock(tapStateMutex);
  tapState.reset();
}

void CaptureState::fail(const std::string& message) {
  latchTerminalFailure(message);
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure.empty() && !terminalCaptureError(message)) return;
    failure = message;
    arrived.notify_all();
    for (auto* source : sources) source->damaged({}, true);
  }
  sink.fail(message);
}

void CaptureState::audioStopped(const std::string& message) {
  sink.fail(message);
  std::function<void()> restart;
  {
    std::lock_guard<std::mutex> lock(restart_mutex);
    restart = audio_restart;
  }
  if (restart) restart();
}

void CaptureState::setAudioRestart(std::function<void()> hook) {
  std::lock_guard<std::mutex> lock(restart_mutex);
  audio_restart = std::move(hook);
}

void CaptureState::checkDisplay() {
  try {
    const auto now = findDisplay();
    if (now.id != display.id || now.native_width != display.native_width || now.native_height != display.native_height ||
        now.width != display.width || now.height != display.height ||
        !CGRectEqualToRect(now.bounds, display.bounds))
      fail("The display changed from " + std::to_string(display.width) + "x" + std::to_string(display.height) + " to " +
           std::to_string(now.width) + "x" + std::to_string(now.height) + " or moved; restart relay to stream it");
  } catch (const std::exception& error) { fail(error.what()); }
}

void CaptureState::frame(CMSampleBufferRef sample) {
  CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
  if (!attachments || CFArrayGetCount(attachments) == 0) return;
  NSDictionary* info = (__bridge NSDictionary*)CFArrayGetValueAtIndex(attachments, 0);
  NSNumber* status = info[SCStreamFrameInfoStatus];
  if (!status) return;
  const auto frameStatus = status.integerValue;
  if (frameStatus == SCFrameStatusIdle) {
    std::lock_guard<std::mutex> lock(telemetryMutex);
    telemetry.idle(nowSeconds());
    return;
  }
  if (frameStatus != SCFrameStatusComplete && frameStatus != SCFrameStatusStarted) return;
  {
    std::lock_guard<std::mutex> lock(telemetryMutex);
    telemetry.complete(nowSeconds());
  }
  CVPixelBufferRef buffer = CMSampleBufferGetImageBuffer(sample);
  if (!buffer || CVPixelBufferGetWidth(buffer) != size_t(display.width) ||
      CVPixelBufferGetHeight(buffer) != size_t(display.height) || CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_32BGRA) {
    checkDisplay();
    throw std::runtime_error("Screen capture returned an invalid image");
  }
  std::vector<DamageRect> rects;
  bool full = !dirtyRects(info[SCStreamFrameInfoDirtyRects], display.width, display.height, rects);
  for (const auto& rect : rects)
    if (rect.x == 0 && rect.y == 0 && rect.width == display.width && rect.height == display.height) full = true;
  CVPixelBufferRetain(buffer);
  BufferRelease frameGuard{buffer};
  BufferRelease previousGuard;
  std::vector<TapEntry> active;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure.empty()) return;
    previousGuard.buf = latest_buffer;
    latest_buffer = buffer;
    latest_pts = CMSampleBufferGetPresentationTimeStamp(sample);
    frameGuard.buf = nullptr;
    full = full || !haveFrame;
    if (full) rects = {{0, 0, display.width, display.height}};
    haveFrame = true;
    arrived.notify_all();
    for (auto* source : sources) source->damaged(rects, full);
    active = taps;
  }
  if (!active.empty()) {
    try {
      PixelLock pixelsLock(buffer);
      const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
      const size_t stride = CVPixelBufferGetBytesPerRow(buffer);
      if (pixels && stride >= size_t(display.width) * 4) {
        const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
        for (const auto& tap : active) {
          const TapRect& rect = tap.rect;
          if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || rect.x + rect.width > display.width ||
              rect.y + rect.height > display.height)
            continue;
          try {
            tap.callback(pixels + size_t(rect.y) * stride + size_t(rect.x) * 4, int(stride), rect.width, rect.height, pts);
          } catch (...) {
          }
        }
      }
      pixelsLock.unlock();
    } catch (...) {
    }
  }
}

void CaptureState::audio(CMSampleBufferRef sample) {
  CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
  const AudioStreamBasicDescription* format =
      description ? CMAudioFormatDescriptionGetStreamBasicDescription(description) : nullptr;
  if (!format || format->mFormatID != kAudioFormatLinearPCM || (format->mFormatFlags & kAudioFormatFlagIsBigEndian) != 0)
    return;
  const bool floating = (format->mFormatFlags & kAudioFormatFlagIsFloat) != 0;
  const bool signed16 = (format->mFormatFlags & kAudioFormatFlagIsSignedInteger) != 0 && format->mBitsPerChannel == 16;
  const bool interleaved = (format->mFormatFlags & kAudioFormatFlagIsNonInterleaved) == 0;
  const uint32_t channels = format->mChannelsPerFrame;
  if (channels < 1 || channels > 8 || (!floating && !signed16) || (floating && format->mBitsPerChannel != 32)) return;
  size_t needed = 0;
  if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
          sample, &needed, nullptr, 0, kCFAllocatorDefault, kCFAllocatorDefault,
          kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, nullptr) != noErr ||
      needed < sizeof(AudioBufferList))
    return;
  AudioBufferList* list = static_cast<AudioBufferList*>(std::malloc(needed));
  if (!list) return;
  CMBlockBufferRef block = nullptr;
  const OSStatus status = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
      sample, nullptr, list, needed, kCFAllocatorDefault, kCFAllocatorDefault,
      kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block);
  struct BufferListGuard {
    AudioBufferList* list;
    CMBlockBufferRef block;
    ~BufferListGuard() {
      if (block) CFRelease(block);
      std::free(list);
    }
  } guard{list, block};
  if (status != noErr || list->mNumberBuffers == 0) return;
  const size_t frames = static_cast<size_t>(CMSampleBufferGetNumSamples(sample));
  const size_t sample_bytes = floating ? sizeof(float) : sizeof(int16_t);
  if (frames == 0) return;
  if (interleaved) {
    if (!list->mBuffers[0].mData || list->mBuffers[0].mDataByteSize < frames * channels * sample_bytes) return;
  } else {
    if (list->mNumberBuffers < channels) return;
    for (uint32_t channel = 0; channel < channels; ++channel)
      if (!list->mBuffers[channel].mData || list->mBuffers[channel].mDataByteSize < frames * sample_bytes) return;
  }
  const auto read = [&](size_t frame, uint32_t channel) -> int16_t {
    const AudioBuffer& buffer = list->mBuffers[interleaved ? 0 : channel];
    const size_t offset = (interleaved ? frame * channels + channel : frame) * sample_bytes;
    const auto* bytes = static_cast<const uint8_t*>(buffer.mData) + offset;
    if (!floating) {
      int16_t value;
      std::memcpy(&value, bytes, sizeof value);
      return value;
    }
    float value;
    std::memcpy(&value, bytes, sizeof value);
    return static_cast<int16_t>(std::lrint(std::clamp(value, -1.0f, 1.0f) * 32767.0f));
  };
  std::vector<int16_t> pcm(frames * 2);
  for (size_t frame = 0; frame < frames; ++frame) {
    const int16_t left = read(frame, 0);
    pcm[frame * 2] = left;
    pcm[frame * 2 + 1] = channels > 1 ? read(frame, 1) : left;
  }
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  sink.deliver(pcm.data(), frames, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count()));
}

std::unique_ptr<CaptureSource> makeCaptureSource() { return std::make_unique<MacCapture>(); }

int addFrameTap(TapRect rect, FrameTap tap) {
  std::shared_ptr<CaptureState> state;
  {
    std::lock_guard<std::mutex> lock(tapStateMutex);
    state = tapState.lock();
  }
  if (!state) {
    state = SharedCapture::shared()->state;
    std::lock_guard<std::mutex> lock(tapStateMutex);
    tapState = state;
  }
  const auto valid = [&rect, &state] {
    return rect.width > 0 && rect.height > 0 && rect.x >= 0 && rect.y >= 0 &&
           rect.x + rect.width <= state->display.width && rect.y + rect.height <= state->display.height;
  };
  CVPixelBufferRef seed = nullptr;
  CMTime seed_pts = kCMTimeInvalid;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!valid()) return 0;
    if (state->failure.empty() && state->latest_buffer) {
      seed = CVPixelBufferRetain(state->latest_buffer);
      seed_pts = state->latest_pts;
    }
  }
  if (seed) {
    BufferRelease seedGuard{seed};
    @autoreleasepool {
      try {
        PixelLock pixelsLock(seed);
        const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(seed));
        const size_t stride = CVPixelBufferGetBytesPerRow(seed);
        if (pixels && stride >= size_t(rect.width) * 4) {
          const CMTime pts = CMTIME_IS_VALID(seed_pts) ? seed_pts : CMClockGetTime(CMClockGetHostTimeClock());
          tap(pixels + size_t(rect.y) * stride + size_t(rect.x) * 4, int(stride), rect.width, rect.height, pts);
        }
      } catch (...) {
      }
    }
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  if (!state->failure.empty() || !valid()) return 0;
  static std::atomic<int> next{1};
  const int id = next++;
  state->taps.push_back({id, rect, std::move(tap)});
  return id;
}

CaptureTelemetry::WindowStats captureWindow(double seconds) {
  std::shared_ptr<CaptureState> state;
  {
    std::lock_guard<std::mutex> lock(tapStateMutex);
    state = tapState.lock();
  }
  if (!state) return {};
  std::lock_guard<std::mutex> lock(state->telemetryMutex);
  return state->telemetry.window(nowSeconds(), seconds);
}

TelemetrySnapshot captureTelemetry() {
  std::shared_ptr<CaptureState> state;
  {
    std::lock_guard<std::mutex> lock(tapStateMutex);
    state = tapState.lock();
  }
  if (!state) return {};
  std::lock_guard<std::mutex> lock(state->telemetryMutex);
  return state->telemetry.snapshot(nowSeconds());
}

void removeFrameTap(int id) {
  std::shared_ptr<CaptureState> state;
  {
    std::lock_guard<std::mutex> lock(tapStateMutex);
    state = tapState.lock();
  }
  if (!state) return;
  std::lock_guard<std::mutex> lock(state->mutex);
  state->taps.erase(std::remove_if(state->taps.begin(), state->taps.end(),
                                   [id](const CaptureState::TapEntry& entry) { return entry.id == id; }),
                    state->taps.end());
}

std::unique_ptr<AudioBackend> makeAudioBackend(const AudioBackendConfig& config) {
  if (@available(macOS 13.0, *)) return std::make_unique<MacAudio>(config);
  throw std::runtime_error("System audio capture needs macOS 13 or later");
}
}
}

@implementation RelayCaptureOutput
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  (void)stream;
  @autoreleasepool {
    if (@available(macOS 13.0, *)) {
      if (type == SCStreamOutputTypeAudio) {
        if (auto current = state.lock()) {
          try { current->audio(sample); }
          catch (const std::exception& error) { current->sink.fail(error.what()); }
        }
        return;
      }
    }
    if (type != SCStreamOutputTypeScreen) return;
    if (auto current = state.lock()) {
      try { current->frame(sample); }
      catch (const std::exception& error) { current->fail(error.what()); }
    }
  }
}
- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error {
  (void)stream;
  @autoreleasepool {
    if (auto current = state.lock()) {
      if (relay::macos::audioFailure(error)) {
        current->audioStopped(relay::macos::errorMessage(error, "Desktop audio capture stopped"));
        return;
      }
      current->checkDisplay();
      current->fail(relay::macos::errorMessage(error, "Screen capture stopped"));
    }
  }
}
@end
