#pragma once

#include <cstdint>
#include <string>

namespace relay {
namespace macos {
/** A JSON array of the on-screen windows that intersect the engine's display. */
std::string windowsJson(double point_scale);
/**
 * Finds one window's rectangle in captured-frame pixels. Returns false when the window is not on the
 * engine's display or has no area.
 */
bool windowRect(uint32_t window_id, double point_scale, int frame_width, int frame_height, int& x, int& y, int& width,
                int& height);
}  // namespace macos
}  // namespace relay
