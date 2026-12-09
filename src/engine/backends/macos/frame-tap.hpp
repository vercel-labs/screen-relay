#pragma once

#include <CoreMedia/CoreMedia.h>
#include <cstdint>
#include <functional>

namespace relay {
namespace macos {
/** A crop of the shared capture frame, in frame pixels. */
struct TapRect {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

/**
 * Receives the BGRA crop of every delivered frame on the capture queue. It must return quickly: copy or enqueue
 * the pixels, and never block or call back into the capture.
 */
using FrameTap = std::function<void(const uint8_t* pixels, int stride, int width, int height, CMTime pts)>;

/** Registers a tap and delivers the latest frame once when one exists; returns its id, or 0 when capture is unavailable. */
int addFrameTap(TapRect rect, FrameTap tap);
/** Unregisters a tap. A callback already copied for delivery may still run once. */
void removeFrameTap(int id);
}  // namespace macos
}  // namespace relay
