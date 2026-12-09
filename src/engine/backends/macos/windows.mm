#include "backends/macos/windows.hpp"
#include "backends/macos/display.hpp"
#include "core/image-crop.hpp"
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace relay {
namespace macos {
namespace {
/// Escapes a window title or owner name for a JSON string.
std::string escape(NSString* value) {
  if (!value) return {};
  const char* text = value.UTF8String;
  if (!text) return {};
  std::string out;
  for (const char* p = text; *p; ++p) {
    switch (*p) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(*p) < 0x20) {
          char escaped[8];
          std::snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned char>(*p));
          out += escaped;
        } else {
          out += *p;
        }
    }
  }
  return out;
}

struct Window {
  uint32_t id = 0;
  int pid = 0;
  int layer = 0;
  CGRect bounds = CGRectZero;
  std::string owner, title;
};

/// Copies the on-screen windows that intersect the display; when `wanted` is set, only that window.
std::vector<Window> windowsOnDisplay(const Display& display, uint32_t wanted = 0) {
  std::vector<Window> windows;
  CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                                               kCGNullWindowID);
  if (!list) return windows;
  for (NSDictionary* info in (__bridge NSArray*)list) {
    Window window;
    window.id = [info[(__bridge NSString*)kCGWindowNumber] unsignedIntValue];
    if (wanted && window.id != wanted) continue;
    CGRectMakeWithDictionaryRepresentation(
        (__bridge CFDictionaryRef)info[(__bridge NSString*)kCGWindowBounds], &window.bounds);
    if (window.bounds.size.width <= 0 || window.bounds.size.height <= 0) continue;
    if (!CGRectIntersectsRect(window.bounds, display.bounds)) continue;
    window.pid = [info[(__bridge NSString*)kCGWindowOwnerPID] intValue];
    window.layer = [info[(__bridge NSString*)kCGWindowLayer] intValue];
    window.owner = escape(info[(__bridge NSString*)kCGWindowOwnerName]);
    window.title = escape(info[(__bridge NSString*)kCGWindowName]);
    windows.push_back(std::move(window));
  }
  CFRelease(list);
  return windows;
}

/// A window's rectangle relative to the display, in frame pixels, clipped to the frame and aligned to even pixels.
CropRect windowPixels(const Display& display, const CGRect& bounds, double scale_x, double scale_y,
                      int frame_width, int frame_height) {
  const int left = int(std::lround((bounds.origin.x - display.bounds.origin.x) * scale_x));
  const int top = int(std::lround((bounds.origin.y - display.bounds.origin.y) * scale_y));
  const int right = int(std::lround((CGRectGetMaxX(bounds) - display.bounds.origin.x) * scale_x));
  const int bottom = int(std::lround((CGRectGetMaxY(bounds) - display.bounds.origin.y) * scale_y));
  const int x0 = std::max(0, std::min(frame_width, left));
  const int y0 = std::max(0, std::min(frame_height, top));
  const int x1 = std::max(0, std::min(frame_width, right));
  const int y1 = std::max(0, std::min(frame_height, bottom));
  return {x0, y0, (x1 - x0) & ~1, (y1 - y0) & ~1};
}

std::string jsonNumber(double value) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.1f", value);
  return text;
}
}  // namespace

std::string windowsJson(double scale_x, double scale_y) {
  std::string json = "[";
  @autoreleasepool {
    const Display display = findDisplay();
    bool first = true;
    for (const auto& window : windowsOnDisplay(display)) {
      const CropRect px = windowPixels(display, window.bounds, scale_x, scale_y, display.width, display.height);
      if (px.empty()) continue;
      if (!first) json += ',';
      first = false;
      const double x_pt = window.bounds.origin.x - display.bounds.origin.x;
      const double y_pt = window.bounds.origin.y - display.bounds.origin.y;
      json += "{\"id\":" + std::to_string(window.id) + ",\"pid\":" + std::to_string(window.pid) +
              ",\"owner\":\"" + window.owner + "\",\"title\":\"" + window.title +
              "\",\"layer\":" + std::to_string(window.layer) + ",\"bounds_pt\":{\"x\":" + jsonNumber(x_pt) +
              ",\"y\":" + jsonNumber(y_pt) + ",\"w\":" + jsonNumber(window.bounds.size.width) + ",\"h\":" +
              jsonNumber(window.bounds.size.height) + "},\"bounds_px\":{\"x\":" + std::to_string(px.x) +
              ",\"y\":" + std::to_string(px.y) + ",\"w\":" + std::to_string(px.width) + ",\"h\":" +
              std::to_string(px.height) + "}}";
    }
  }
  return json + "]";
}

bool windowRect(uint32_t window_id, double scale_x, double scale_y, int frame_width, int frame_height, int& x, int& y,
                int& width, int& height) {
  @autoreleasepool {
    const Display display = findDisplay();
    for (const auto& window : windowsOnDisplay(display, window_id)) {
      const CropRect px = windowPixels(display, window.bounds, scale_x, scale_y, frame_width, frame_height);
      if (px.empty()) return false;
      x = px.x;
      y = px.y;
      width = px.width;
      height = px.height;
      return true;
    }
  }
  return false;
}
}  // namespace macos
}  // namespace relay
