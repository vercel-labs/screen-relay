#pragma once

#include "core/surface-budget.hpp"
#include <string>

namespace relay {
/** The virtual display an engine owns: a logical size, a backing scale, and where it sits. */
struct VirtualDisplaySpec {
  int width = 1512;
  int height = 982;
  int scale = 2;
  bool main = false;

  int pixelWidth() const { return width * scale; }
  int pixelHeight() const { return height * scale; }
};
/**
 * Parses a virtual display size such as `1512x982` or `1512x982@2x`. Width and height are logical points;
 * the scale is 1 or 2. The pixel size must be at most 4096 on each axis, even, and inside the H.264 Level 5.2
 * surface budget at 60 fps, and the logical size at least 320x240.
 */
bool parseVirtualDisplaySpec(const std::string& text, VirtualDisplaySpec& spec, std::string& error);

namespace detail {
inline bool decimal(const std::string& text, int& value) {
  if (text.empty()) return false;
  int parsed = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    parsed = parsed * 10 + (c - '0');
    if (parsed > 100000) return false;
  }
  value = parsed;
  return true;
}
}  // namespace detail

inline bool parseVirtualDisplaySpec(const std::string& text, VirtualDisplaySpec& spec, std::string& error) {
  const auto at = text.find('@');
  const std::string size = text.substr(0, at);
  VirtualDisplaySpec parsed;
  if (at != std::string::npos) {
    const std::string scale = text.substr(at + 1);
    if (scale != "1x" && scale != "1" && scale != "2x" && scale != "2") {
      error = "Virtual display scale must be @1x or @2x";
      return false;
    }
    parsed.scale = scale.front() == '1' ? 1 : 2;
  }
  const auto cross = size.find('x');
  if (cross == std::string::npos || !detail::decimal(size.substr(0, cross), parsed.width) ||
      !detail::decimal(size.substr(cross + 1), parsed.height)) {
    error = "Virtual display size must be WIDTHxHEIGHT, such as 1512x982@2x";
    return false;
  }
  if (parsed.width < 320 || parsed.height < 240) {
    error = "Virtual display must be at least 320x240 points";
    return false;
  }
  if (parsed.pixelWidth() > 4096 || parsed.pixelHeight() > 4096) {
    error = "Virtual display pixels must be at most 4096 on each axis";
    return false;
  }
  if (parsed.pixelWidth() % 2 || parsed.pixelHeight() % 2) {
    error = "Virtual display pixels must be even";
    return false;
  }
  if (!fitsSurfaceBudget(parsed.pixelWidth(), parsed.pixelHeight(), SurfaceBudget::forFps(60))) {
    error = "Virtual display pixels must fit the H.264 Level 5.2 surface budget at 60 fps";
    return false;
  }
  spec = parsed;
  return true;
}
}  // namespace relay
