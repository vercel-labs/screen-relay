#pragma once

#include "core/image-crop.hpp"
#include "jpeg-encode.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace relay {
/**
 * Reads x, y, w, h and units from a screenshot query. With none of the four size arguments the request is
 * the whole frame. With any of them, all four are required, units defaults to px, and the region must be
 * inside the frame with a non-zero, even size.
 */
inline bool parseRegionQuery(const std::vector<std::pair<std::string, std::string>>& args, double scale_x,
                             double scale_y, int frame_width, int frame_height, CropRect& rect,
                             std::string& error) {
  const auto find = [&](const char* name) -> const std::string* {
    for (const auto& arg : args)
      if (arg.first == name) return &arg.second;
    return nullptr;
  };
  const std::string* x = find("x");
  const std::string* y = find("y");
  const std::string* w = find("w");
  const std::string* h = find("h");
  if (!x && !y && !w && !h) {
    rect = {0, 0, frame_width, frame_height};
    return true;
  }
  if (!x || !y || !w || !h) {
    error = "x, y, w and h are required together";
    return false;
  }
  const auto number = [](const std::string& text, int& value) {
    if (text.empty() || text.size() > 6) return false;
    int parsed = 0;
    for (const char c : text) {
      if (c < '0' || c > '9') return false;
      parsed = parsed * 10 + (c - '0');
    }
    value = parsed;
    return true;
  };
  int left = 0, top = 0, width = 0, height = 0;
  if (!number(*x, left) || !number(*y, top) || !number(*w, width) || !number(*h, height)) {
    error = "x, y, w and h must be non-negative integers";
    return false;
  }
  const std::string* units = find("units");
  const std::string unit = units ? *units : "px";
  if (unit == "pt") {
    rect = pointsToPixels(left, top, width, height, scale_x, scale_y);
  } else if (unit == "px") {
    rect = {left, top, width, height};
  } else {
    error = "units must be px or pt";
    return false;
  }
  if (!validCrop(rect, frame_width, frame_height)) {
    error = "region must be inside the screen with a non-zero area";
    return false;
  }
  if ((rect.width & 1) || (rect.height & 1)) {
    error = "region width and height must be even";
    return false;
  }
  return true;
}

/// Screenshot output encoding chosen by the request.
enum class ScreenshotFormat : uint8_t { png, jpeg };

/// Parsed screenshot encoding, optional downscale width, and JPEG quality.
struct ScreenshotOptions {
  ScreenshotFormat format = ScreenshotFormat::png;
  int max_width = 0;
  int quality = default_jpeg_quality;
};

/// Return the MIME type for a screenshot format.
inline const char* screenshotContentType(ScreenshotFormat format) {
  return format == ScreenshotFormat::jpeg ? "image/jpeg" : "image/png";
}

/// Parse format, width, and quality from a screenshot query; absent keys keep their defaults.
inline bool parseScreenshotOptions(const std::vector<std::pair<std::string, std::string>>& args,
                                   ScreenshotOptions& options, std::string& error) {
  options = ScreenshotOptions{};
  error.clear();
  const auto digits = [](const std::string& text, size_t max_digits, int& value) {
    if (text.empty() || text.size() > max_digits) return false;
    int parsed = 0;
    for (const char c : text) {
      if (c < '0' || c > '9') return false;
      parsed = parsed * 10 + (c - '0');
    }
    value = parsed;
    return true;
  };
  bool has_format = false;
  bool has_width = false;
  bool has_quality = false;
  for (const auto& arg : args) {
    if (arg.first == "format") {
      if (has_format) {
        error = "duplicate format argument";
        return false;
      }
      has_format = true;
      if (arg.second == "png") {
        options.format = ScreenshotFormat::png;
      } else if (arg.second == "jpeg" || arg.second == "jpg") {
        options.format = ScreenshotFormat::jpeg;
      } else {
        error = "format must be png or jpeg";
        return false;
      }
    } else if (arg.first == "width") {
      if (has_width) {
        error = "duplicate width argument";
        return false;
      }
      has_width = true;
      int value = 0;
      if (!digits(arg.second, 5, value) || value < 1 || value > max_frame_width) {
        error = "width must be a positive integer";
        return false;
      }
      options.max_width = value;
    } else if (arg.first == "quality") {
      if (has_quality) {
        error = "duplicate quality argument";
        return false;
      }
      has_quality = true;
      int value = 0;
      if (!digits(arg.second, 3, value) || value < min_jpeg_quality || value > max_jpeg_quality) {
        error = "quality must be an integer between 1 and 100";
        return false;
      }
      options.quality = value;
    }
  }
  if (has_quality && options.format != ScreenshotFormat::jpeg) {
    error = "quality is only supported for jpeg";
    return false;
  }
  return true;
}

/// Compute the downscaled size for max_width, returning false when no scaling is needed.
inline bool scaledScreenshotSize(int src_width, int src_height, int max_width, int& dst_width,
                                 int& dst_height) {
  if (src_width <= 0 || src_height <= 0 || max_width <= 0 || max_width >= src_width) {
    dst_width = src_width;
    dst_height = src_height;
    return false;
  }
  dst_width = max_width;
  dst_height = std::max(1, static_cast<int>(std::lround(static_cast<double>(src_height) *
                                                       static_cast<double>(dst_width) /
                                                       static_cast<double>(src_width))));
  return true;
}
}  // namespace relay
