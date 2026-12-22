#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "wait.hpp"

namespace relay {
constexpr int min_frame_width = 320, max_frame_width = 16384;
constexpr int min_frame_height = 240, max_frame_height = 16384;
constexpr unsigned min_fps = 10, max_fps = 240;

/** Throws unless width and height are even and inside the supported root size limits. */
inline void requireSurfaceSize(int width, int height) {
  if (width < min_frame_width || width > max_frame_width || height < min_frame_height ||
      height > max_frame_height || (width & 1) || (height & 1))
    throw std::runtime_error("Unsupported root size " + std::to_string(width) + "x" + std::to_string(height) +
                             ": width must be even and " + std::to_string(min_frame_width) + " to " +
                             std::to_string(max_frame_width) + ", height even and " +
                             std::to_string(min_frame_height) + " to " + std::to_string(max_frame_height));
}

enum class PixelFormat { BGRA, ARGB };

/** Frame returned by CaptureSource: CPU pixels and/or an OS GPU handle valid until the next capture. */
struct FrameView {
  const uint8_t* data;
  int stride, width, height;
  PixelFormat format;
  int x = 0, y = 0;
  void* native_handle = nullptr;
};

struct DamageRect { int x, y, width, height; };

/** Straight-alpha RGBA cursor image; empty dimensions explicitly restore the local arrow. */
struct CursorImage {
  static constexpr unsigned max_extent = 256;
  uint16_t width = 0, height = 0, xhot = 0, yhot = 0;
  std::vector<uint8_t> rgba;
};

/** What changed on a capture source since the caller last polled it. */
enum class SourceChange : uint8_t { none, rebind, replace };

/// Whether a capture source reported no change, specific dirty rectangles, or a full-surface change.
enum class DamageKind : uint8_t { none, rects, full };

/// Metadata-only damage consumed from a capture source without reading pixels.
struct DamageReport {
  DamageKind kind = DamageKind::none;
  std::vector<DamageRect> rects;
};

/// Frame-change event emitted when damage observation is active.
struct DamageEvent {
  uint64_t sequence = 0;
  int64_t timestamp_us = 0;
  int width = 0;
  int height = 0;
  DamageKind kind = DamageKind::none;
  std::vector<DamageRect> rects;
};

using DamageCallback = std::function<void(DamageEvent)>;
using DamageReadyCallback = std::function<void(uint64_t generation, int width, int height)>;

/** Platform capture source providing damage wakeups, pixels or native GPU surfaces, and optional cursor images. */
class CaptureSource {
 public:
  virtual ~CaptureSource() = default;
  /** Becomes ready when the source may have new damage; see WaitHandle. */
  virtual WaitHandle fd() const = 0;
  /** Pixel size of every full frame this source captures. */
  virtual std::pair<int, int> dimensions() const = 0;
  /** True when the captured surface already reflects the requested stream scale, so callers must not scale again. */
  virtual bool handlesStreamScale() const { return false; }
  virtual bool drainDamage() = 0;
  virtual PixelFormat pixelFormat() const = 0;
  virtual FrameView capture() = 0;
  /** Captures only the damage region when full is false; a view may still cover the whole frame. */
  virtual FrameView captureChanged(bool /*full*/) { return capture(); }
  /** Captures a frame preferring a zero-copy native handle when the source supports it. */
  virtual FrameView captureNative(bool full) { return captureChanged(full); }
  /** Releases a native handle returned by captureNative once the encoder has accepted or rejected it. */
  virtual void releaseNative(void* /*handle*/) {}
  /** Fills the pixel rectangles changed since the previous capture(); false means treat the whole frame as changed. */
  virtual bool changedRects(std::vector<DamageRect>& /*rects*/) { return false; }
  /** Opts a telemetry-owning source into publishing its stats; only the live capture stream enables it. */
  virtual void enableDamageTelemetry() {}
  virtual bool cursorSupported() const { return false; }
  /** Reports whether this source's geometry changed (rebind) or it was retired (replace). */
  virtual SourceChange pollChange() { return SourceChange::none; }
  /** Returns the latest cursor image when changed or forced; called on the capture owner thread. */
  virtual std::optional<CursorImage> cursor(bool /*force*/) { return std::nullopt; }
  /// Prepares the source to emit damage notifications without an active pixel capture session.
  virtual void setDamageObserve(bool /*enabled*/) {}
  /// Consumes pending damage metadata without reading pixels when observing without encoding.
  virtual DamageReport consumeDamage() { return {DamageKind::full, {}}; }
  /// Returns real source damage consumed by the most recent capture call, separate from forced full-frame requests.
  virtual DamageReport captureDamage() { return {DamageKind::none, {}}; }
};

using CaptureSourceFactory = std::function<std::unique_ptr<CaptureSource>()>;
}
