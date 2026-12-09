#pragma once

#include "core/image-crop.hpp"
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
}  // namespace relay
