#include "backends/macos/clip-recorder.hpp"
#include "backends/macos/frame-tap.hpp"
#include "core/clip-id.hpp"
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

@interface RelayClip : NSObject
@property(nonatomic, strong) AVAssetWriter* writer;
@property(nonatomic, strong) AVAssetWriterInput* input;
@property(nonatomic, strong) AVAssetWriterInputPixelBufferAdaptor* adaptor;
@property(nonatomic, strong) dispatch_queue_t queue;
@property(nonatomic, copy) NSString* path;
@end

@implementation RelayClip
@end

namespace relay {
namespace macos {
namespace {
constexpr size_t max_clips = 2;
constexpr int max_in_flight_frames = 4;
constexpr uint64_t max_clip_bytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t min_free_bytes = 2ull * 1024ull * 1024ull * 1024ull;

struct Clip {
  std::string id, path, codec, state = "recording", error;
  int width = 0, height = 0, duration_ms = 0, bitrate_bps = 0;
  std::atomic<int> tap{0};
  __strong RelayClip* relay = nil;
  std::atomic<long long> frames{0}, dropped{0};
  std::atomic<int> in_flight{0};
  std::atomic<bool> finishing{false};
  std::atomic<bool> remove_on_finish{false};
  std::mutex mutex;
  std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  CMTime first_pts = kCMTimeInvalid;
  CMTime last_pts = kCMTimeInvalid;
  std::mutex done_mutex;
  std::condition_variable done_cv;
  bool done = false;
};

std::mutex registryMutex;
std::map<std::string, std::shared_ptr<Clip>> clips;

std::mutex directoryMutex;
std::string sessionDirectory;
bool directoryClosed = false;

/// A private directory for this process's clips; mkdtemp creates it with mode 0700.
std::string clipDirectory() {
  std::lock_guard<std::mutex> lock(directoryMutex);
  if (directoryClosed) return {};
  if (!sessionDirectory.empty()) return sessionDirectory;
  std::error_code error;
  const auto base = std::filesystem::temp_directory_path(error);
  if (error) return {};
  std::string pattern = (base / "screen-relay-clips.XXXXXX").string();
  std::vector<char> buffer(pattern.begin(), pattern.end());
  buffer.push_back('\0');
  if (!mkdtemp(buffer.data())) return {};
  sessionDirectory.assign(buffer.data());
  return sessionDirectory;
}

size_t recordingClips() {
  size_t count = 0;
  std::vector<std::shared_ptr<Clip>> all;
  {
    std::lock_guard<std::mutex> lock(registryMutex);
    for (const auto& entry : clips) all.push_back(entry.second);
  }
  for (const auto& clip : all) {
    std::lock_guard<std::mutex> lock(clip->mutex);
    if (clip->state == "recording") ++count;
  }
  return count;
}

/// Records one crop of the shared capture into an MP4 through VideoToolbox.
void deliver(const std::shared_ptr<Clip>& clip, const uint8_t* pixels, int stride, int width, int height, CMTime pts) {
  if (clip->finishing.load()) return;
  struct PendingFrame {
    std::shared_ptr<Clip> clip;
    CVPixelBufferRef buffer = nullptr;
    ~PendingFrame() {
      if (buffer) CVPixelBufferRelease(buffer);
      if (clip) clip->in_flight.fetch_sub(1);
    }
  };
  if (clip->in_flight.load(std::memory_order_relaxed) >= max_in_flight_frames) {
    ++clip->dropped;
    return;
  }
  auto frame = std::make_shared<PendingFrame>();
  int slots = clip->in_flight.load(std::memory_order_relaxed);
  while (slots < max_in_flight_frames &&
         !clip->in_flight.compare_exchange_weak(slots, slots + 1, std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
  }
  if (slots >= max_in_flight_frames) {
    ++clip->dropped;
    return;
  }
  frame->clip = clip;
  @autoreleasepool {
    if (!clip->relay.adaptor.pixelBufferPool ||
        CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, clip->relay.adaptor.pixelBufferPool, &frame->buffer) !=
            kCVReturnSuccess ||
        !frame->buffer) {
      ++clip->dropped;
      return;
    }
    if (CVPixelBufferLockBaseAddress(frame->buffer, 0) != kCVReturnSuccess) {
      ++clip->dropped;
      return;
    }
    auto* destination = static_cast<uint8_t*>(CVPixelBufferGetBaseAddress(frame->buffer));
    const size_t destination_stride = CVPixelBufferGetBytesPerRow(frame->buffer);
    const bool copied = destination && destination_stride >= size_t(width) * 4;
    if (copied) {
      for (int row = 0; row < height; ++row)
        std::memcpy(destination + size_t(row) * destination_stride, pixels + size_t(row) * stride, size_t(width) * 4);
    }
    CVPixelBufferUnlockBaseAddress(frame->buffer, 0);
    if (!copied) {
      ++clip->dropped;
      return;
    }

    CMTime relative = kCMTimeInvalid;
    {
      std::lock_guard<std::mutex> lock(clip->mutex);
      if (!CMTIME_IS_VALID(clip->first_pts)) clip->first_pts = pts;
      if (!CMTIME_IS_VALID(clip->last_pts) || CMTimeCompare(pts, clip->last_pts) > 0) clip->last_pts = pts;
      relative = CMTimeSubtract(pts, clip->first_pts);
    }
    AVAssetWriterInputPixelBufferAdaptor* adaptor = clip->relay.adaptor;
    dispatch_async(clip->relay.queue, ^{
      if (!frame->clip->finishing.load() && CMTIME_IS_VALID(relative) && adaptor.assetWriterInput.readyForMoreMediaData &&
          [adaptor appendPixelBuffer:frame->buffer withPresentationTime:relative]) {
        ++frame->clip->frames;
      } else {
        ++frame->clip->dropped;
      }
    });
  }
}

void finish(const std::shared_ptr<Clip>& clip) {
  bool expected = false;
  if (!clip->finishing.compare_exchange_strong(expected, true)) return;
  const int id = clip->tap.exchange(0);
  if (id) removeFrameTap(id);
  const std::shared_ptr<Clip> held = clip;
  AVAssetWriter* writer = held->relay.writer;
  AVAssetWriterInput* input = held->relay.input;
  dispatch_async(held->relay.queue, ^{
    @autoreleasepool {
      if (held->frames.load() > 0) {
        CMTime end = kCMTimeInvalid;
        {
          std::lock_guard<std::mutex> lock(held->mutex);
          if (CMTIME_IS_VALID(held->first_pts) && CMTIME_IS_VALID(held->last_pts)) {
            const CMTime last = CMTimeSubtract(held->last_pts, held->first_pts);
            const CMTime elapsed = CMTimeSubtract(CMClockGetTime(CMClockGetHostTimeClock()), held->first_pts);
            const CMTime requested = CMTimeMake(held->duration_ms, 1000);
            if (CMTIME_IS_VALID(elapsed)) {
              const CMTime target = CMTimeCompare(elapsed, requested) < 0 ? elapsed : requested;
              if (CMTimeCompare(target, last) > 0) end = target;
            }
          }
        }
        if (CMTIME_IS_VALID(end)) [writer endSessionAtSourceTime:end];
      }
      [input markAsFinished];
      [writer finishWritingWithCompletionHandler:^{
        @autoreleasepool {
          bool completed = false;
          {
            std::lock_guard<std::mutex> lock(held->mutex);
            completed = writer.status == AVAssetWriterStatusCompleted;
            if (completed) {
              held->state = "complete";
            } else {
              held->state = "failed";
              held->error = writer.error ? writer.error.localizedDescription.UTF8String : "recording failed";
            }
          }
          if (!completed || held->remove_on_finish.load()) {
            std::error_code removeError;
            std::filesystem::remove(held->path, removeError);
          }
          {
            std::lock_guard<std::mutex> lock(held->done_mutex);
            held->done = true;
          }
          held->done_cv.notify_all();
        }
      }];
    }
  });
}

std::string escape(const std::string& value) {
  std::string out;
  for (const char c : value) {
    if (c == '"' || c == '\\') out += '\\';
    if (c == '\n') { out += "\\n"; continue; }
    if (c == '\r') continue;
    out += c;
  }
  return out;
}
}  // namespace

std::string startClip(const ClipRequest& request, std::string& error) {
  if (request.rect.empty() || request.rect.x < 0 || request.rect.y < 0 || request.rect.width % 2 ||
      request.rect.height % 2) {
    error = "rect must be a non-empty, even rectangle";
    return {};
  }
  if (recordingClips() >= max_clips) {
    error = "clip_busy";
    return {};
  }
  const std::string directory = clipDirectory();
  if (directory.empty()) {
    error = "clip directory is unavailable";
    return {};
  }
  std::error_code spaceError;
  const auto space = std::filesystem::space(directory, spaceError);
  if (spaceError || space.available < min_free_bytes) {
    error = "not enough free disk space";
    return {};
  }
  const auto estimated = uint64_t(request.bitrate_bps) * uint64_t(request.duration_ms) / 8000ull;
  if (estimated > max_clip_bytes) {
    error = "clip would exceed 256 MiB";
    return {};
  }

  @autoreleasepool {
    std::string id;
    {
      std::lock_guard<std::mutex> lock(registryMutex);
      do {
        uint8_t bytes[16] = {};
        arc4random_buf(bytes, sizeof(bytes));
        id = clipId(bytes, sizeof(bytes));
      } while (clips.count(id));
    }
    const std::string path = directory + "/" + id + ".mp4";
    std::error_code removeError;
    std::filesystem::remove(path, removeError);
    NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
    NSError* writerError = nil;
    AVAssetWriter* writer = [[AVAssetWriter alloc] initWithURL:url fileType:AVFileTypeMPEG4 error:&writerError];
    if (!writer) {
      error = writerError ? writerError.localizedDescription.UTF8String : "cannot create the clip writer";
      return {};
    }
    NSString* codec = request.codec == "hevc" ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264;
    NSDictionary* settings = @{
      AVVideoCodecKey : codec,
      AVVideoWidthKey : @(request.rect.width),
      AVVideoHeightKey : @(request.rect.height),
      AVVideoCompressionPropertiesKey : @{
        AVVideoAverageBitRateKey : @(request.bitrate_bps),
        AVVideoMaxKeyFrameIntervalKey : @(60),
      },
    };
    AVAssetWriterInput* input =
        [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings sourceFormatHint:nil];
    input.expectsMediaDataInRealTime = YES;
    NSDictionary* attributes = @{
      (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
      (__bridge NSString*)kCVPixelBufferWidthKey : @(request.rect.width),
      (__bridge NSString*)kCVPixelBufferHeightKey : @(request.rect.height),
      (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    AVAssetWriterInputPixelBufferAdaptor* adaptor =
        [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
                                                                          sourcePixelBufferAttributes:attributes];
    if (![writer canAddInput:input]) {
      error = "the clip writer rejected the video input";
      return {};
    }
    [writer addInput:input];
    if (![writer startWriting]) {
      error = writer.error ? writer.error.localizedDescription.UTF8String : "cannot start the clip writer";
      return {};
    }
    [writer startSessionAtSourceTime:kCMTimeZero];

    RelayClip* relay = [[RelayClip alloc] init];
    relay.writer = writer;
    relay.input = input;
    relay.adaptor = adaptor;
    relay.queue = dispatch_queue_create("relay.macos.clip", DISPATCH_QUEUE_SERIAL);
    relay.path = [NSString stringWithUTF8String:path.c_str()];

    auto clip = std::make_shared<Clip>();
    clip->id = id;
    clip->path = path;
    clip->codec = request.codec;
    clip->width = request.rect.width;
    clip->height = request.rect.height;
    clip->duration_ms = request.duration_ms;
    clip->bitrate_bps = request.bitrate_bps;
    clip->relay = relay;
    std::weak_ptr<Clip> weak = clip;
    const int tap_id = addFrameTap({request.rect.x, request.rect.y, request.rect.width, request.rect.height},
                                   [weak](const uint8_t* pixels, int stride, int width, int height, CMTime pts) {
                                     if (auto current = weak.lock()) deliver(current, pixels, stride, width, height, pts);
                                   });
    if (!tap_id) {
      [writer cancelWriting];
      error = "screen capture is not available for clips";
      return {};
    }
    clip->tap.store(tap_id);
    // Finalize on schedule even when the desktop goes idle and no more frames arrive.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, int64_t(request.duration_ms) * NSEC_PER_MSEC), relay.queue, ^{
      finish(clip);
    });
    {
      std::lock_guard<std::mutex> lock(registryMutex);
      clips[id] = clip;
    }
    return id;
  }
}

std::string clipStatusJson(const std::string& id) {
  std::shared_ptr<Clip> clip;
  {
    std::lock_guard<std::mutex> lock(registryMutex);
    const auto found = clips.find(id);
    if (found == clips.end()) return {};
    clip = found->second;
  }
  std::string state, error;
  {
    std::lock_guard<std::mutex> lock(clip->mutex);
    state = clip->state;
    error = clip->error;
  }
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                            clip->started);
  const double seconds = std::max(0.001, elapsed.count() / 1000.0);
  uint64_t bytes = 0;
  std::error_code sizeError;
  const auto size = std::filesystem::file_size(clip->path, sizeError);
  if (!sizeError) bytes = size;
  std::string json = "{\"id\":\"" + clip->id + "\",\"state\":\"" + state + "\",\"width_px\":" +
                     std::to_string(clip->width) + ",\"height_px\":" + std::to_string(clip->height) +
                     ",\"duration_ms\":" + std::to_string(clip->duration_ms) +
                     ",\"codec\":\"" + clip->codec + "\",\"frames_captured\":" + std::to_string(clip->frames.load()) +
                     ",\"frames_dropped\":" + std::to_string(clip->dropped.load()) +
                     ",\"delivered_fps\":" + std::to_string(double(clip->frames.load()) / seconds) +
                     ",\"bytes\":" + std::to_string(bytes);
  if (!error.empty()) json += ",\"error\":\"" + escape(error) + "\"";
  return json + "}";
}

bool stopClip(const std::string& id, std::string& error) {
  std::shared_ptr<Clip> clip;
  {
    std::lock_guard<std::mutex> lock(registryMutex);
    const auto found = clips.find(id);
    if (found == clips.end()) {
      error = "not_found";
      return false;
    }
    clip = found->second;
  }
  finish(clip);
  return true;
}

std::string clipFilePath(const std::string& id) {
  std::shared_ptr<Clip> clip;
  {
    std::lock_guard<std::mutex> lock(registryMutex);
    const auto found = clips.find(id);
    if (found == clips.end()) return {};
    clip = found->second;
  }
  std::lock_guard<std::mutex> lock(clip->mutex);
  return clip->state == "complete" ? clip->path : std::string{};
}

bool deleteClip(const std::string& id) {
  std::shared_ptr<Clip> clip;
  {
    std::lock_guard<std::mutex> lock(registryMutex);
    const auto found = clips.find(id);
    if (found == clips.end()) return false;
    clip = found->second;
    clips.erase(found);
  }
  clip->remove_on_finish = true;
  finish(clip);
  bool settled = false;
  {
    std::lock_guard<std::mutex> lock(clip->mutex);
    settled = clip->state != "recording";
  }
  if (settled) {
    std::error_code error;
    std::filesystem::remove(clip->path, error);
  }
  return true;
}

void stopAllClips() {
  std::vector<std::shared_ptr<Clip>> all;
  {
    std::lock_guard<std::mutex> lock(registryMutex);
    for (auto& entry : clips) all.push_back(entry.second);
    clips.clear();
  }
  for (auto& clip : all) finish(clip);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (auto& clip : all) {
    std::unique_lock<std::mutex> lock(clip->done_mutex);
    clip->done_cv.wait_until(lock, deadline, [&clip] { return clip->done; });
  }
  std::lock_guard<std::mutex> lock(directoryMutex);
  if (!sessionDirectory.empty()) {
    std::error_code error;
    std::filesystem::remove_all(sessionDirectory, error);
    sessionDirectory.clear();
  }
  directoryClosed = true;
}
}  // namespace macos
}  // namespace relay
