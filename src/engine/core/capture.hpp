#pragma once

#include "capture-source.hpp"
#include "encoder.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace relay {

/** Immutable encoded H.264 Annex B frame shared across all active viewers without copying bytes. */
struct EncodedFrame {
  uint32_t generation = 0;
  uint32_t sequence = 0;
  int64_t pts_us = 0;
  uint16_t width = 0;
  uint16_t height = 0;
  bool keyframe = false;
  std::vector<uint8_t> annex_b;
};

/** Runtime counters and active encoder metadata exposed by CaptureEncoder. */
struct CaptureStats {
  bool cursor_supported = false;
  bool hardware_encoder = false;
  TransferTier transfer_tier = TransferTier::software;
  std::string encoder;
  std::string encoder_state;
  std::string profile_level_id;
  uint64_t captures = 0;
  uint64_t encoded = 0;
  uint64_t dropped_frames = 0;
  uint64_t fallback_count = 0;
  uint64_t capture_ns = 0;
  uint64_t convert_ns = 0;
  uint64_t encode_ns = 0;
};

struct CaptureSettings {
  unsigned fps = 60;
  uint64_t min_bitrate = 1000000;
  uint64_t start_bitrate = 8000000;
  uint64_t max_bitrate = 40000000;
  std::string encoder = "auto";
  double stream_scale = 1.0;
};

/** Runs screen capture and H.264 encoding on a worker thread, publishing immutable frames to a callback. */
class CaptureEncoder {
 public:
  using Publish = std::function<bool(std::shared_ptr<const EncodedFrame>)>;
  using PublishCursor = std::function<void(uint32_t, CursorImage&&)>;
  using OnResize = std::function<void(int width, int height)>;

  CaptureEncoder(Publish publish, CaptureSettings settings, CaptureSourceFactory factory,
                 PublishCursor publish_cursor = {}, EncoderFactories encoder_factories = {}, OnResize on_resize = {});
  ~CaptureEncoder();
  CaptureEncoder(const CaptureEncoder&) = delete;
  CaptureEncoder& operator=(const CaptureEncoder&) = delete;

  bool start(std::string& error);
  /** Stops the capture worker and starts a fresh source from the same factory, for recovery. */
  bool restart(std::string& error);
  void beginSession(uint32_t generation);
  void endSession(uint32_t generation);
  void acknowledge(uint32_t generation, uint32_t sequence);
  void setFlowControl(uint32_t generation, unsigned window, uint64_t bitrate, bool paused, uint64_t admit_until_us);
  /** Forces the next encoded frame to be an IDR and republishes the cursor for a joining or recovering viewer. */
  void requestKeyframe();
  /// Installs the callback that receives metadata-only damage events while damage observation is active.
  /// Runs on the capture thread, must not call stop(), restart(), or setter methods, and replacing or clearing it waits for any in-flight call to finish.
  void setDamageCallback(DamageCallback on_damage);
  /// Installs the callback that fires with the committed stream size when damage observation arms and stale damage has been discarded.
  /// Runs on the capture thread, must not call stop(), restart(), or setter methods, and replacing or clearing it waits for any in-flight call to finish.
  void setDamageReadyCallback(DamageReadyCallback on_ready);
  /// Enables or disables metadata-only damage observation when no video session is encoding; a nonzero generation identifies the observation epoch.
  void setDamageObserver(bool enabled, uint64_t generation = 0);
  CaptureStats stats() const;
  /** Returns the stream width and height after fitting the capture surface to the H.264 budget. */
  std::pair<int, int> dimensions() const;
  std::string error() const;
  void stop();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace relay
