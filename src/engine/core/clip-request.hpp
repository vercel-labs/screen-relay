#pragma once

#include "core/image-crop.hpp"
#include <charconv>
#include <cstdint>
#include <string>

namespace relay {
/** A parsed `POST /clips` body. A window request leaves `rect` empty until the server resolves it. */
struct ClipRequest {
  CropRect rect;
  uint32_t window = 0;  // 0 when the body names a rectangle
  int duration_ms = 10000;
  std::string codec = "h264";
  int bitrate_bps = 20000000;
};

namespace detail {
inline bool jsonValue(const std::string& body, const char* key, std::string& value) {
  const std::string quoted = std::string("\"") + key + "\"";
  const auto at = body.find(quoted);
  if (at == std::string::npos) return false;
  auto colon = body.find(':', at + quoted.size());
  if (colon == std::string::npos) return false;
  size_t start = colon + 1;
  while (start < body.size() && (body[start] == ' ' || body[start] == '\t')) ++start;
  if (start >= body.size()) return false;
  if (body[start] == '"') {
    const auto end = body.find('"', start + 1);
    if (end == std::string::npos) return false;
    value = body.substr(start + 1, end - start - 1);
    return true;
  }
  size_t end = start;
  while (end < body.size() && body[end] != ',' && body[end] != '}' && body[end] != ' ' && body[end] != '\n') ++end;
  value = body.substr(start, end - start);
  return !value.empty();
}

inline bool jsonInt(const std::string& body, const char* key, int& value) {
  std::string text;
  if (!jsonValue(body, key, text)) return false;
  int parsed = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) return false;
  value = parsed;
  return true;
}
}  // namespace detail

/**
 * Parses a clip request. Defaults are 10 s, h264, 20 Mbit/s. A request names either `rect`
 * (`x`, `y`, `w`, `h` in frame pixels) or `window`. Durations are 100 ms to 120 s, bitrates 250 kbit/s to
 * 100 Mbit/s, and codecs are h264 or hevc.
 */
inline bool parseClipRequest(const std::string& body, ClipRequest& request, std::string& error) {
  ClipRequest parsed;
  if (detail::jsonValue(body, "codec", parsed.codec)) {
    if (parsed.codec != "h264" && parsed.codec != "hevc") {
      error = "codec must be h264 or hevc";
      return false;
    }
  }
  detail::jsonInt(body, "duration_ms", parsed.duration_ms);
  detail::jsonInt(body, "bitrate_bps", parsed.bitrate_bps);
  if (parsed.duration_ms < 100 || parsed.duration_ms > 120000) {
    error = "duration_ms must be between 100 and 120000";
    return false;
  }
  if (parsed.bitrate_bps < 250000 || parsed.bitrate_bps > 100000000) {
    error = "bitrate_bps must be between 250000 and 100000000";
    return false;
  }
  int window = 0;
  const bool hasWindow = detail::jsonInt(body, "window", window);
  int x = 0, y = 0, w = 0, h = 0;
  const bool hasX = detail::jsonInt(body, "x", x), hasY = detail::jsonInt(body, "y", y);
  const bool hasW = detail::jsonInt(body, "w", w), hasH = detail::jsonInt(body, "h", h);
  if (hasWindow) {
    if (hasX || hasY || hasW || hasH) {
      error = "choose a window or a rect, not both";
      return false;
    }
    if (window <= 0 || uint64_t(window) > uint64_t(UINT32_MAX)) {
      error = "window must be a positive window id";
      return false;
    }
    parsed.window = uint32_t(window);
    request = parsed;
    return true;
  }
  if (!hasX || !hasY || !hasW || !hasH) {
    error = "rect needs x, y, w and h";
    return false;
  }
  parsed.rect = {x, y, w, h};
  if (parsed.rect.empty() || parsed.rect.x < 0 || parsed.rect.y < 0) {
    error = "rect must be a positive size";
    return false;
  }
  request = parsed;
  return true;
}
}  // namespace relay
