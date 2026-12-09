#include "core/capture-errors.hpp"
#include "core/capture-source.hpp"
#include "core/wait.hpp"
#include "backends/macos/display.hpp"
#include "backends/macos/frame-tap.hpp"
#include "backends/macos/health.hpp"
#include "core/capture-telemetry.hpp"
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreVideo/CoreVideo.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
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

class MacCapture;
}

/// Holds the latest screen image, capture failure, and subscribed sources.
struct CaptureState {
  explicit CaptureState(Display selected) : display(selected) {
    requireSurfaceSize(display.width, display.height);
    image.resize(size_t(display.width) * display.height * 4);
    telemetry.start(nowSeconds());
  }
  struct TapEntry {
    int id;
    TapRect rect;
    FrameTap callback;
  };
  Display display;
  std::mutex mutex;
  std::condition_variable arrived;
  std::vector<uint8_t> image;
  std::vector<MacCapture*> sources;
  std::vector<TapEntry> taps;
  std::mutex telemetryMutex;
  CaptureTelemetry telemetry;
  std::atomic<bool> retired{false};
  bool haveFrame = false;
  std::string failure;

  void fail(const std::string& message);
  void checkDisplay();
  void frame(CMSampleBufferRef sample);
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

/// Shares one screen capture stream across capture sources.
class SharedCapture {
 public:
  static std::weak_ptr<SharedCapture> current;
  static std::weak_ptr<SharedCapture> live;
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
      live = existing;
    }
    return existing;
  }

  SharedCapture() : state(std::make_shared<CaptureState>(findDisplay())) {
    std::lock_guard<std::mutex> lock(tapStateMutex);
    tapState = state;
  }
  ~SharedCapture() { stop(); }
  void stop() {
    std::lock_guard<std::mutex> lock(stopMutex);
    if (stopped_) return;
    stopped_ = true;
    @autoreleasepool {
      if (timer) { dispatch_source_cancel(timer); timer = nil; }
      if (stream) {
        dispatch_semaphore_t completed = dispatch_semaphore_create(0);
        [stream stopCaptureWithCompletionHandler:^(NSError* error) {
          (void)error;
          dispatch_semaphore_signal(completed);
        }];
        if (dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0)
          std::cerr << "Timed out stopping screen capture\n";
        if (output) [stream removeStreamOutput:output type:SCStreamOutputTypeScreen error:nil];
      }
      // Wait for an in-flight sample callback and the cancelled display timer before the buffers are released.
      if (queue) dispatch_sync(queue, ^{});
      stream = nil;
      output = nil;
      queue = nil;
    }
  }
  bool failed() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return !state->failure.empty();
  }
  std::string failure() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    return state->failure;
  }
  /// Marks this capture as replaced, so a source created later starts a new stream even if another consumer
  /// still holds this one.
  void retire() {
    retired_ = true;
    if (auto current = state) current->retired = true;
  }
  bool retired() const { return retired_; }
  void start() {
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
      config.queueDepth = 3;
      config.minimumFrameInterval = kCMTimeZero;
      output = [[RelayCaptureOutput alloc] init];
      output->state = state;
      queue = dispatch_queue_create("relay.macos.capture", DISPATCH_QUEUE_SERIAL);
      stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:output];
      NSError* error = nil;
      if (![stream addStreamOutput:output type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&error])
        throw std::runtime_error(errorMessage(error, "Adding screen capture output"));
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
      if (result->error) throw std::runtime_error(errorMessage(result->error, "Starting screen capture"));
      timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
      std::weak_ptr<CaptureState> weak = state;
      dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
      dispatch_source_set_event_handler(timer, ^{ if (auto current = weak.lock()) current->checkDisplay(); });
      dispatch_resume(timer);
    }
  }
  std::shared_ptr<CaptureState> state;
 private:
  SCStream* stream = nil;
  RelayCaptureOutput* output = nil;
  dispatch_queue_t queue = nil;
  dispatch_source_t timer = nil;
  std::atomic<bool> retired_{false};
  std::mutex stopMutex;
  bool stopped_ = false;
};

/// Provides frames and damage notifications to one capture consumer.
class MacCapture final : public CaptureSource {
 public:
  MacCapture() : shared(SharedCapture::shared()), state(shared->state),
                 width(state->display.width), height(state->display.height), front(size_t(width) * height * 4) {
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
    std::lock_guard<std::mutex> lock(state->mutex);
    state->sources.erase(std::remove(state->sources.begin(), state->sources.end(), this), state->sources.end());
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
  FrameView captureChanged(bool full) override {
    std::vector<DamageRect> rects;
    {
      std::lock_guard<std::mutex> lock(mutex);
      lastFull = full || pendingFull;
      rects.swap(pending);
      pendingFull = false;
      last = lastFull ? std::vector<DamageRect>{} : rects;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->failure.empty()) throw std::runtime_error(state->failure);
    if (lastFull) std::memcpy(front.data(), state->image.data(), front.size());
    else for (const auto& rect : rects)
      for (int y = rect.y; y < rect.y + rect.height; ++y)
        std::memcpy(front.data() + (size_t(y) * width + rect.x) * 4,
                    state->image.data() + (size_t(y) * width + rect.x) * 4, size_t(rect.width) * 4);
    return {front.data(), width * 4, width, height, PixelFormat::BGRA};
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
  std::shared_ptr<SharedCapture> shared;
  std::shared_ptr<CaptureState> state;
  int width, height;
  Wake ready;
  std::mutex mutex;
  std::vector<uint8_t> front;
  std::vector<DamageRect> pending, last;
  bool pendingFull = true, lastFull = true;
};

/// Converts ScreenCaptureKit dirty rectangles to clipped pixel damage, or returns false when unavailable.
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
std::weak_ptr<SharedCapture> SharedCapture::live;
std::recursive_mutex SharedCapture::lifecycleMutex;
}  // namespace

std::unique_lock<std::recursive_mutex> holdCaptureLifecycle() {
  return std::unique_lock<std::recursive_mutex>(SharedCapture::lifecycleMutex);
}

void resetCapture() {
  std::lock_guard<std::recursive_mutex> lock(SharedCapture::lifecycleMutex);
  std::shared_ptr<SharedCapture> capture = SharedCapture::live.lock();
  if (!capture) capture = SharedCapture::current.lock();
  SharedCapture::live.reset();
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
  std::lock_guard<std::mutex> lock(mutex);
  if (!failure.empty() && !terminalCaptureError(message)) return;
  failure = message;
  arrived.notify_all();
  for (auto* source : sources) source->damaged({}, true);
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
  PixelLock pixelsLock(buffer);
  const auto* pixels = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
  const size_t stride = CVPixelBufferGetBytesPerRow(buffer);
  if (!pixels || stride < size_t(display.width) * 4)
    throw std::runtime_error("Screen capture returned an invalid image stride");
  std::vector<TapEntry> active;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (!failure.empty()) return;
    full = full || !haveFrame;
    if (full) rects = {{0, 0, display.width, display.height}};
    for (const auto& rect : rects)
      for (int y = rect.y; y < rect.y + rect.height; ++y)
        std::memcpy(image.data() + (size_t(y) * display.width + rect.x) * 4,
                    pixels + size_t(y) * stride + size_t(rect.x) * 4, size_t(rect.width) * 4);
    haveFrame = true;
    arrived.notify_all();
    for (auto* source : sources) source->damaged(rects, full);
    active = taps;
  }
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
  pixelsLock.unlock();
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
  std::lock_guard<std::mutex> lock(state->mutex);
  if (rect.width <= 0 || rect.height <= 0 || rect.x < 0 || rect.y < 0 || rect.x + rect.width > state->display.width ||
      rect.y + rect.height > state->display.height)
    return 0;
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
}
}

@implementation RelayCaptureOutput
- (void)stream:(SCStream*)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
  (void)stream;
  if (type != SCStreamOutputTypeScreen) return;
  @autoreleasepool {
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
      current->checkDisplay();
      current->fail(relay::macos::errorMessage(error, "Screen capture stopped"));
    }
  }
}
@end
