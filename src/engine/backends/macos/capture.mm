#include "core/capture-errors.hpp"
#include "core/capture-source.hpp"
#include "core/wait.hpp"
#include "backends/macos/audio-sink.hpp"
#include "backends/macos/audio.hpp"
#include "backends/macos/display.hpp"
#include "backends/macos/frame-tap.hpp"
#include "backends/macos/health.hpp"
#include "core/capture-telemetry.hpp"
#include "core/image-scale.hpp"
#import <AppKit/AppKit.h>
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
constexpr int cursor_polls_per_second = 20;
constexpr int cursor_settle_polls = 2;
constexpr int cursor_idle_polls = 5;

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
  std::vector<MacCapture*> sources;
  std::mutex telemetryMutex;
  CaptureTelemetry telemetry;
  std::atomic<bool> retired{false};
  bool haveFrame = false;
  std::string failure;
  AudioSink sink;
  std::mutex restart_mutex;
  std::function<void()> audio_restart;
  /// Counts completed display changes so each capture source rebinds once per change.
  uint64_t resize_epoch = 0;
  /// Stream size from before the latest change, so late frames that still carry it are dropped.
  int stale_width = 0, stale_height = 0;
  CursorImage cursor_image;
  /// Counts cursor image changes so each capture source publishes an image once.
  uint64_t cursor_epoch = 0;
  CGPoint cursor_position = CGPointMake(-1, -1);
  int cursor_still_polls = 0;
  std::mutex reconfigure_mutex;
  std::function<bool(const Display&, bool)> reconfigure_hook;

  void fail(const std::string& message);
  void audioStopped(const std::string& message);
  void checkDisplay();
  /// Reads the system cursor often while it moves and a few times a second at rest, and signals sources when it changes.
  void pollCursor();
  void frame(CMSampleBufferRef sample);
  void audio(CMSampleBufferRef sample);
  void setAudioRestart(std::function<void()> hook);
  void setReconfigure(std::function<bool(const Display&, bool)> hook);
  /// Builds an IOSurface-backed BGRA frame of the new size by scaling the previous frame, or dark gray without one.
  CVPixelBufferRef makePlaceholderBuffer(CVPixelBufferRef previous, int new_w, int new_h);
};

namespace {
std::mutex tapStateMutex;
std::weak_ptr<CaptureState> tapState;
std::mutex activeTapsMutex;
std::vector<CaptureState::TapEntry> activeTaps;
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

/** Renders the system cursor at the stream's scale with straight alpha, or returns an empty image when macOS reports none. */
CursorImage systemCursor(const Display& display) {
  CursorImage out;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSCursor* cursor = [NSCursor currentSystemCursor];
#pragma clang diagnostic pop
  NSImage* image = cursor.image;
  const NSSize size = image.size;
  const double points = CGRectGetWidth(display.bounds);
  if (!image || !(size.width >= 1) || !(size.height >= 1) || !(points >= 1)) return out;
  const double limit = CursorImage::max_extent;
  const double scale = std::min({display.width / points, limit / size.width, limit / size.height});
  const int width = std::max(1, int(std::floor(size.width * scale + 0.001)));
  const int height = std::max(1, int(std::floor(size.height * scale + 0.001)));
  NSRect box = NSMakeRect(0, 0, width, height);
  CGImageRef drawn = [image CGImageForProposedRect:&box context:nil hints:nil];
  if (!drawn) return out;
  std::vector<uint8_t> rgba(size_t(width) * size_t(height) * 4);
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef context = CGBitmapContextCreate(rgba.data(), size_t(width), size_t(height), 8, size_t(width) * 4, space,
                                               uint32_t(kCGImageAlphaPremultipliedLast));
  CGColorSpaceRelease(space);
  if (!context) return out;
  CGContextDrawImage(context, CGRectMake(0, 0, width, height), drawn);
  CGContextRelease(context);
  for (size_t i = 0; i < rgba.size(); i += 4) {
    const unsigned alpha = rgba[i + 3];
    if (alpha == 0 || alpha == 255) continue;
    for (size_t c = i; c < i + 3; ++c) rgba[c] = uint8_t(std::min(255u, (rgba[c] * 255u + alpha / 2) / alpha));
  }
  const NSPoint hot = cursor.hotSpot;
  out.width = uint16_t(width);
  out.height = uint16_t(height);
  out.xhot = uint16_t(std::clamp(int(std::lround(hot.x * scale)), 0, width - 1));
  out.yhot = uint16_t(std::clamp(int(std::lround(hot.y * scale)), 0, height - 1));
  out.rgba = std::move(rgba);
  return out;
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
  /// Installs the audio restart and display reconfigure hooks, then starts a stream with desktop audio when it is available.
  void start() {
    std::weak_ptr<SharedCapture> weak = weak_from_this();
    state->setAudioRestart([weak] {
      if (auto capture = weak.lock())
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ capture->restartWithoutAudio(); });
    });
    state->setReconfigure([weak](const Display& display, bool contentChanged) {
      if (auto capture = weak.lock()) return capture->reconfigure(display, contentChanged);
      return false;
    });
    const Display target = currentDisplay();
    std::lock_guard<std::mutex> lock(stream_mutex);
    if (stream_state == CaptureStreamState::stopped || stream_state == CaptureStreamState::retired) return;
    startStream(audioWanted(), target);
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
  /// Copies the display that streams should target without reading it outside the state lock.
  Display currentDisplay() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->display;
  }
  /// Builds a content filter for one display, throwing when that display is no longer shareable.
  SCContentFilter* displayFilter(CGDirectDisplayID id) {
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
    for (SCDisplay* candidate in contentResult->content.displays)
      if (candidate.displayID == id) return [[SCContentFilter alloc] initWithDisplay:candidate excludingWindows:@[]];
    throw std::runtime_error("The selected display is not available for screen capture");
  }
  /// Builds a stream configuration for one display size, requesting desktop audio only when asked.
  SCStreamConfiguration* streamConfiguration(const Display& target, bool audio) {
    SCStreamConfiguration* config = [[SCStreamConfiguration alloc] init];
    config.width = target.width;
    config.height = target.height;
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
    return config;
  }
  /// Builds the stream, and when desktop audio was requested, retries once screen-only after a non-terminal failure.
  void startStream(bool audio, const Display& target) {
    if (!audio) {
      openStream(false, target);
      return;
    }
    try {
      openStream(true, target);
    } catch (const std::exception& error) {
      std::string reason = error.what();
      latchTerminalFailure(reason);
      if (terminalCaptureError(reason)) throw;
      stopStream();
      openStream(false, target);
      audioAvailability().disable(weak_from_this(), std::move(reason));
    }
  }
  /// Creates and starts one stream, with desktop audio only when requested, and throws on any failure.
  void openStream(bool audio, const Display& target) {
    @autoreleasepool {
      SCContentFilter* filter = displayFilter(target.id);
      SCStreamConfiguration* config = streamConfiguration(target, audio);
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
      cursor_queue = dispatch_queue_create("relay.macos.cursor", DISPATCH_QUEUE_SERIAL);
      cursor_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, cursor_queue);
      dispatch_source_set_timer(cursor_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / cursor_polls_per_second, NSEC_PER_SEC / 100);
      dispatch_source_set_event_handler(cursor_timer, ^{
        @autoreleasepool {
          if (auto current = weak.lock()) current->pollCursor();
        }
      });
      dispatch_resume(cursor_timer);
    }
  }
  /// Releases the current stream, its queues, and its timer synchronously.
  void stopStream() {
    @autoreleasepool {
      if (timer) { dispatch_source_cancel(timer); timer = nil; }
      if (cursor_timer) { dispatch_source_cancel(cursor_timer); cursor_timer = nil; }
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
      if (cursor_queue) dispatch_sync(cursor_queue, ^{});
      stream = nil;
      output = nil;
      queue = nil;
      audio_queue = nil;
      cursor_queue = nil;
    }
  }
  /// Sends a new filter, when given, and a new configuration to the running stream and waits up to ten seconds for each.
  void updateStream(SCContentFilter* filter, SCStreamConfiguration* config) {
    if (filter) {
      dispatch_semaphore_t completed = dispatch_semaphore_create(0);
      __block NSError* updateError = nil;
      [stream updateContentFilter:filter completionHandler:^(NSError* error) {
        updateError = error;
        dispatch_semaphore_signal(completed);
      }];
      if (dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0)
        throw std::runtime_error("Timed out updating the screen capture filter");
      if (updateError) throw std::runtime_error(errorMessage(updateError, "Updating the screen capture filter"));
    }
    {
      dispatch_semaphore_t completed = dispatch_semaphore_create(0);
      __block NSError* updateError = nil;
      [stream updateConfiguration:config completionHandler:^(NSError* error) {
        updateError = error;
        dispatch_semaphore_signal(completed);
      }];
      if (dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0)
        throw std::runtime_error("Timed out updating the screen capture configuration");
      if (updateError) throw std::runtime_error(errorMessage(updateError, "Updating the screen capture configuration"));
    }
  }
  /// Applies a new display identity or size to the running stream; returns false if the stream is stopping or restarting.
  bool reconfigure(const Display& target, bool contentChanged) {
    @autoreleasepool {
      std::unique_lock<std::mutex> lock(stream_mutex, std::try_to_lock);
      if (!lock.owns_lock() || stream_state != CaptureStreamState::running || !stream || !started) return false;
      SCContentFilter* filter = contentChanged ? displayFilter(target.id) : nil;
      updateStream(filter, streamConfiguration(target, audioOutputAdded));
      return true;
    }
  }
  /// Replaces the stream with a video-only one on the same CaptureState, failing video only if that restart fails.
  void restartWithoutAudio() {
    if (!audioWanted()) return;
    const Display target = currentDisplay();
    std::string message;
    {
      std::lock_guard<std::mutex> lock(stream_mutex);
      if (stream_state != CaptureStreamState::running) return;
      audioAvailability().disable();
      stopStream();
      try {
        startStream(false, target);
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
  dispatch_source_t cursor_timer = nil;
  dispatch_queue_t cursor_queue = nil;
  mutable std::mutex stream_mutex;
  CaptureStreamState stream_state = CaptureStreamState::idle;
  bool started = false, outputAdded = false, audioOutputAdded = false;
};

/** Provides zero-copy CVPixelBufferRef handles for GPU encoding and lazy CPU BGRA frames for software paths. */
class MacCapture final : public CaptureSource {
 public:
  MacCapture() : shared(SharedCapture::shared()), state(shared->state) {
    if (!ready.valid()) throw std::runtime_error("Creating the capture pipe failed");
    ready.signal();
    std::unique_lock<std::mutex> lock(state->mutex);
    state->sources.push_back(this);
    width = state->display.width;
    height = state->display.height;
    seen_epoch = state->resize_epoch;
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
  bool handlesStreamScale() const override { return true; }
  PixelFormat pixelFormat() const override { return PixelFormat::BGRA; }
  SourceChange pollChange() override {
    if (state->retired.load()) return SourceChange::replace;
    std::lock_guard<std::mutex> stateLock(state->mutex);
    if (state->resize_epoch == seen_epoch) return SourceChange::none;
    seen_epoch = state->resize_epoch;
    width = state->display.width;
    height = state->display.height;
    std::lock_guard<std::mutex> lock(mutex);
    front.clear();
    pendingFull = true;
    pending.clear();
    last.clear();
    return SourceChange::rebind;
  }
  bool drainDamage() override {
    std::lock_guard<std::mutex> lock(mutex);
    ready.consume();
    return pendingFull || !pending.empty();
  }
  DamageReport consumeDamage() override {
    std::lock_guard<std::mutex> stateLock(state->mutex);
    if (!state->failure.empty()) throw std::runtime_error(state->failure);
    if (state->resize_epoch != seen_epoch) return {DamageKind::none, {}};
    std::lock_guard<std::mutex> lock(mutex);
    if (pendingFull) {
      pendingFull = false;
      pending.clear();
      return {DamageKind::full, {}};
    }
    if (!pending.empty()) {
      DamageReport report{DamageKind::rects, std::move(pending)};
      pending.clear();
      return report;
    }
    return {DamageKind::none, {}};
  }
  DamageReport captureDamage() override {
    std::lock_guard<std::mutex> lock(mutex);
    DamageReport report = std::move(last_capture_damage);
    last_capture_damage = {};
    return report;
  }
  bool cursorSupported() const override { return true; }
  std::optional<CursorImage> cursor(bool force) override {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->cursor_epoch == 0 || (!force && seen_cursor == state->cursor_epoch)) return std::nullopt;
    seen_cursor = state->cursor_epoch;
    return state->cursor_image;
  }
  /// Called by the shared capture when the cursor image changes.
  void cursorChanged() {
    std::lock_guard<std::mutex> lock(mutex);
    ready.signal();
  }
  FrameView capture() override { return captureChanged(true); }
  FrameView captureNative(bool full) override {
    std::vector<DamageRect> rects;
    takeCapturePending(full, rects);
    CVPixelBufferRef buffer = acquireLatestBuffer();
    return {nullptr, width * 4, width, height, PixelFormat::BGRA, 0, 0, buffer};
  }
  void releaseNative(void* handle) override {
    if (handle) CVPixelBufferRelease(static_cast<CVPixelBufferRef>(handle));
  }
  FrameView captureChanged(bool full) override {
    std::vector<DamageRect> rects;
    takeCapturePending(full || front.empty(), rects);
    CVPixelBufferRef buffer = acquireLatestBuffer();
    struct BufferGuard {
      CVPixelBufferRef ref;
      ~BufferGuard() { if (ref) CVPixelBufferRelease(ref); }
    } guard{buffer};
    if (front.empty()) front.resize(size_t(width) * size_t(height) * 4);
    PixelLock pixelsLock(buffer);
    const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
    const size_t stride = CVPixelBufferGetBytesPerRow(buffer);
    if (!pixels || CVPixelBufferGetWidth(buffer) != size_t(width) ||
        CVPixelBufferGetHeight(buffer) != size_t(height) || stride < size_t(width) * 4)
      throw std::runtime_error("Screen capture returned an invalid image stride");
    if (lastFull) {
      for (int y = 0; y < height; ++y)
        std::memcpy(front.data() + size_t(y) * size_t(width) * 4, pixels + size_t(y) * stride, size_t(width) * 4);
    } else {
      for (const auto& rect : rects) {
        if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 ||
            rect.x > width - rect.width || rect.y > height - rect.height)
          throw std::runtime_error("Screen capture returned an out-of-bounds damage rect");
        for (int y = rect.y; y < rect.y + rect.height; ++y)
          std::memcpy(front.data() + (size_t(y) * width + rect.x) * 4,
                      pixels + size_t(y) * stride + size_t(rect.x) * 4, size_t(rect.width) * 4);
      }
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
  void takeCapturePending(bool full, std::vector<DamageRect>& rects) {
    std::lock_guard<std::mutex> lock(mutex);
    const bool had_full = pendingFull;
    lastFull = full || pendingFull;
    rects.swap(pending);
    pendingFull = false;
    last = lastFull ? std::vector<DamageRect>{} : rects;
    if (had_full) last_capture_damage = {DamageKind::full, {}};
    else if (!rects.empty()) last_capture_damage = {DamageKind::rects, rects};
    else last_capture_damage = {DamageKind::none, {}};
  }
  CVPixelBufferRef acquireLatestBuffer() {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->failure.empty()) throw std::runtime_error(state->failure);
    if (state->resize_epoch != seen_epoch) throw std::runtime_error("Display resized during capture");
    if (!state->latest_buffer) throw std::runtime_error("Screen capture has no frame");
    if (CVPixelBufferGetWidth(state->latest_buffer) != size_t(width) ||
        CVPixelBufferGetHeight(state->latest_buffer) != size_t(height))
      throw std::runtime_error("Display buffer size mismatch during capture");
    return CVPixelBufferRetain(state->latest_buffer);
  }
  std::shared_ptr<SharedCapture> shared;
  std::shared_ptr<CaptureState> state;
  int width = 0, height = 0;
  uint64_t seen_epoch = 0;
  uint64_t seen_cursor = 0;
  Wake ready;
  std::mutex mutex;
  std::vector<uint8_t> front;
  std::vector<DamageRect> pending, last;
  bool pendingFull = true, lastFull = true;
  DamageReport last_capture_damage;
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

void CaptureState::setReconfigure(std::function<bool(const Display&, bool)> hook) {
  std::lock_guard<std::mutex> lock(reconfigure_mutex);
  reconfigure_hook = std::move(hook);
}

CVPixelBufferRef CaptureState::makePlaceholderBuffer(CVPixelBufferRef previous, int new_w, int new_h) {
  CVPixelBufferRef placeholder = nullptr;
  @autoreleasepool {
    NSDictionary* attributes = @{
      (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
      (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
      (__bridge NSString*)kCVPixelBufferWidthKey : @(new_w),
      (__bridge NSString*)kCVPixelBufferHeightKey : @(new_h),
    };
    if (CVPixelBufferCreate(kCFAllocatorDefault, size_t(new_w), size_t(new_h), kCVPixelFormatType_32BGRA,
                            (__bridge CFDictionaryRef)attributes, &placeholder) != kCVReturnSuccess)
      return nullptr;
  }
  if (CVPixelBufferLockBaseAddress(placeholder, 0) != kCVReturnSuccess) {
    CVPixelBufferRelease(placeholder);
    return nullptr;
  }
  auto* destination = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(placeholder));
  const size_t stride = CVPixelBufferGetBytesPerRow(placeholder);
  bool scaled = false;
  if (previous && destination && stride >= size_t(new_w) * 4 &&
      CVPixelBufferGetPixelFormatType(previous) == kCVPixelFormatType_32BGRA) {
    const int previous_w = int(CVPixelBufferGetWidth(previous));
    const int previous_h = int(CVPixelBufferGetHeight(previous));
    if (previous_w > 0 && previous_h > 0 &&
        CVPixelBufferLockBaseAddress(previous, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
      const auto* source = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(previous));
      const size_t source_stride = CVPixelBufferGetBytesPerRow(previous);
      if (source && source_stride >= size_t(previous_w) * 4) {
        RgbaScaleTable table;
        table.build(previous_w, previous_h, new_w, new_h);
        scaleRgbaRect(source, int(source_stride), table, destination, int(stride), {0, 0, new_w, new_h});
        scaled = true;
      }
      CVPixelBufferUnlockBaseAddress(previous, kCVPixelBufferLock_ReadOnly);
    }
  }
  if (!scaled && destination)
    for (int y = 0; y < new_h; ++y)
      std::fill_n(reinterpret_cast<uint32_t*>(destination + size_t(y) * stride), size_t(new_w), 0xff202020u);
  CVPixelBufferUnlockBaseAddress(placeholder, 0);
  return placeholder;
}

void CaptureState::pollCursor() {
  Display target{};
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (sources.empty() || !failure.empty()) return;
    target = display;
  }
  if (CGEventRef event = CGEventCreate(nullptr)) {
    const CGPoint position = CGEventGetLocation(event);
    CFRelease(event);
    cursor_still_polls = CGPointEqualToPoint(position, cursor_position) ? cursor_still_polls + 1 : 0;
    cursor_position = position;
  }
  if (cursor_still_polls > cursor_settle_polls && cursor_still_polls % cursor_idle_polls != 0) return;
  CursorImage next = systemCursor(target);
  std::lock_guard<std::mutex> lock(mutex);
  if (cursor_epoch != 0 && next.width == cursor_image.width && next.height == cursor_image.height &&
      next.xhot == cursor_image.xhot && next.yhot == cursor_image.yhot && next.rgba == cursor_image.rgba)
    return;
  cursor_image = std::move(next);
  ++cursor_epoch;
  for (auto* source : sources) source->cursorChanged();
}

void CaptureState::checkDisplay() {
  if (retired.load()) return;
  Display previous{};
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure.empty()) return;
    previous = display;
  }
  Display now{};
  try {
    now = findDisplay();
  } catch (const std::exception& error) {
    fail(error.what());
    return;
  }
  const bool sameSize = now.width == previous.width && now.height == previous.height &&
                        now.native_width == previous.native_width && now.native_height == previous.native_height;
  if (now.id == previous.id && sameSize) {
    if (CGRectEqualToRect(now.bounds, previous.bounds)) return;
    {
      std::lock_guard<std::mutex> lock(mutex);
      display = now;
    }
    notifyDisplayChanged();
    return;
  }
  std::function<bool(const Display&, bool)> hook;
  {
    std::lock_guard<std::mutex> lock(reconfigure_mutex);
    hook = reconfigure_hook;
  }
  if (!hook) {
    fail("Screen capture is not ready for a display change");
    return;
  }
  try {
    if (!hook(now, now.id != previous.id)) return;
  } catch (const std::exception& error) {
    fail(error.what());
    return;
  }
  CVPixelBufferRef placeholder = nullptr;
  {
    CVPixelBufferRef previousBuffer = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex);
      previousBuffer = latest_buffer ? CVPixelBufferRetain(latest_buffer) : nullptr;
    }
    BufferRelease previousGuard{previousBuffer};
    placeholder = makePlaceholderBuffer(previousBuffer, now.width, now.height);
  }
  if (!placeholder) {
    fail("Allocating a frame for the new display size failed");
    return;
  }
  BufferRelease placeholderGuard{placeholder};
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure.empty()) return;
    CVPixelBufferRef replaced = latest_buffer;
    latest_buffer = placeholder;
    placeholderGuard.buf = nullptr;
    if (replaced) CVPixelBufferRelease(replaced);
    stale_width = previous.width;
    stale_height = previous.height;
    display = now;
    haveFrame = true;
    ++resize_epoch;
    arrived.notify_all();
    for (auto* source : sources) source->damaged({}, true);
  }
  notifyDisplayChanged();
}

namespace {
/// Reports whether a delivered frame still carries the stream size from before a resize.
bool staleFrame(int width, int height, int stale_w, int stale_h, int cur_w, int cur_h) {
  return width == stale_w && height == stale_h && (stale_w != cur_w || stale_h != cur_h);
}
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
  if (!buffer || CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_32BGRA) {
    checkDisplay();
    throw std::runtime_error("Screen capture returned an invalid image");
  }
  const int buffer_width = int(CVPixelBufferGetWidth(buffer));
  const int buffer_height = int(CVPixelBufferGetHeight(buffer));
  int current_width = 0, current_height = 0, withdrawn_width = 0, withdrawn_height = 0;
  {
    std::lock_guard<std::mutex> lock(mutex);
    current_width = display.width;
    current_height = display.height;
    withdrawn_width = stale_width;
    withdrawn_height = stale_height;
  }
  if (buffer_width != current_width || buffer_height != current_height) {
    if (staleFrame(buffer_width, buffer_height, withdrawn_width, withdrawn_height, current_width, current_height)) return;
    checkDisplay();
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!failure.empty()) return;
      current_width = display.width;
      current_height = display.height;
      withdrawn_width = stale_width;
      withdrawn_height = stale_height;
    }
    if (buffer_width != current_width || buffer_height != current_height) {
      if (staleFrame(buffer_width, buffer_height, withdrawn_width, withdrawn_height, current_width, current_height)) return;
      throw std::runtime_error("Screen capture returned an invalid image");
    }
  }
  std::vector<DamageRect> rects;
  bool full = !dirtyRects(info[SCStreamFrameInfoDirtyRects], current_width, current_height, rects);
  for (const auto& rect : rects)
    if (rect.x == 0 && rect.y == 0 && rect.width == current_width && rect.height == current_height) full = true;
  CVPixelBufferRetain(buffer);
  BufferRelease frameGuard{buffer};
  BufferRelease previousGuard;
  std::vector<TapEntry> active;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure.empty()) return;
    stale_width = 0;
    stale_height = 0;
    previousGuard.buf = latest_buffer;
    latest_buffer = buffer;
    frameGuard.buf = nullptr;
    full = full || !haveFrame;
    if (full) rects = {{0, 0, current_width, current_height}};
    haveFrame = true;
    arrived.notify_all();
    for (auto* source : sources) source->damaged(rects, full);
  }
  {
    std::lock_guard<std::mutex> lock(activeTapsMutex);
    active = activeTaps;
  }
  if (!active.empty()) {
    try {
      PixelLock pixelsLock(buffer);
      const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
      const size_t stride = CVPixelBufferGetBytesPerRow(buffer);
      if (pixels && stride >= size_t(current_width) * 4) {
        const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
        for (const auto& tap : active) {
          const TapRect& rect = tap.rect;
          if (rect.x < 0 || rect.y < 0 || rect.width <= 0 || rect.height <= 0 || rect.x + rect.width > current_width ||
              rect.y + rect.height > current_height)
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
  CVPixelBufferRef seed = nullptr;
  int id = 0;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->failure.empty() || rect.width <= 0 || rect.height <= 0 || rect.x < 0 || rect.y < 0 ||
        rect.x + rect.width > state->display.width || rect.y + rect.height > state->display.height)
      return 0;
    static std::atomic<int> next{1};
    id = next++;
    {
      std::lock_guard<std::mutex> tapLock(activeTapsMutex);
      activeTaps.push_back({id, rect, tap});
    }
    if (state->latest_buffer) seed = CVPixelBufferRetain(state->latest_buffer);
  }
  if (seed) {
    BufferRelease seedGuard{seed};
    @autoreleasepool {
      try {
        PixelLock pixelsLock(seed);
        const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(seed));
        const size_t stride = CVPixelBufferGetBytesPerRow(seed);
        if (pixels && stride >= size_t(rect.width) * 4)
          tap(pixels + size_t(rect.y) * stride + size_t(rect.x) * 4, int(stride), rect.width, rect.height,
              kCMTimeZero);
      } catch (...) {
      }
    }
  }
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
  std::lock_guard<std::mutex> lock(activeTapsMutex);
  activeTaps.erase(std::remove_if(activeTaps.begin(), activeTaps.end(),
                                  [id](const CaptureState::TapEntry& entry) { return entry.id == id; }),
                   activeTaps.end());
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
