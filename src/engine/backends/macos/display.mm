#include "backends/macos/display.hpp"
#include "backends/macos/virtual-display.hpp"
#include "core/capture-source.hpp"
#include "core/native-options.hpp"
#include "core/surface-budget.hpp"
#include <atomic>
#include <charconv>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace relay {
namespace macos {
namespace {
std::mutex displayMutex;
std::string chosen;
unsigned target_fps = 60;
// The display the user consented to share. Pinned on the first lookup so a change of the main display
// cannot silently move sharing onto a different physical display.
bool pinned = false;
CGDirectDisplayID pinned_id = 0;
std::atomic<uint64_t> epoch{0};
}
Display findDisplay() {
  std::lock_guard<std::mutex> lock(displayMutex);
  uint32_t count = 0;
  if (CGGetOnlineDisplayList(0, nullptr, &count) != kCGErrorSuccess)
    throw std::runtime_error("Cannot list online displays");
  std::vector<CGDirectDisplayID> displays(count);
  if (count && CGGetOnlineDisplayList(count, displays.data(), &count) != kCGErrorSuccess)
    throw std::runtime_error("Cannot list online displays");
  displays.resize(count);
  CGDirectDisplayID selected = CGMainDisplayID();
  bool valid = true;
  if (pinned) {
    selected = pinned_id;
  } else if (!chosen.empty()) {
    const auto result = std::from_chars(chosen.data(), chosen.data() + chosen.size(), selected);
    valid = result.ec == std::errc{} && result.ptr == chosen.data() + chosen.size();
  }
  std::string names;
  for (const auto id : displays) {
    const CGRect bounds = CGDisplayBounds(id);
    names += (names.empty() ? "" : ", ") + std::to_string(id) + " (" +
             std::to_string(int(bounds.size.width)) + "x" + std::to_string(int(bounds.size.height)) + " points)";
    if (valid && id == selected) {
      int width = int(bounds.size.width), height = int(bounds.size.height);
      if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id)) {
        width = int(CGDisplayModeGetPixelWidth(mode));
        height = int(CGDisplayModeGetPixelHeight(mode));
        CGDisplayModeRelease(mode);
      }
      const SurfacePlan plan = planSurface(width, height, SurfaceBudget::forFps(target_fps), SurfaceScaleMode::exact);
      if (!plan.ok()) {
        throw std::runtime_error("Unsupported display size " + std::to_string(width) + "x" +
                                 std::to_string(height) + " for H.264 level 5.2 at " +
                                 std::to_string(target_fps) + " fps");
      }
      if (!pinned) {
        pinned = true;
        pinned_id = id;
      }
      return {id, bounds, width, height, plan.stream_width, plan.stream_height};
    }
  }
  if (names.empty()) names = "none";
  const std::string wanted = !chosen.empty() ? chosen : (pinned ? std::to_string(pinned_id) : std::string{});
  throw std::runtime_error((wanted.empty() ? "Main display not found" : "Display " + wanted + " not found") +
                           "; online displays: " + names);
}
void selectDisplay(uint32_t id) {
  {
    std::lock_guard<std::mutex> lock(displayMutex);
    chosen = std::to_string(id);
    pinned = true;
    pinned_id = id;
  }
  epoch.fetch_add(1, std::memory_order_release);
}
uint64_t displayEpoch() { return epoch.load(std::memory_order_acquire); }
/// Checks screen capture and event posting permissions, requests each missing one once, and validates --output.
bool initializeNativeBackend(NativeOptions& options) {
  {
    std::lock_guard<std::mutex> lock(displayMutex);
    chosen = options.output;
    target_fps = options.fps ? options.fps : 60u;
  }
  const bool screen = CGPreflightScreenCaptureAccess();
  const bool input = CGPreflightPostEventAccess();
  if (!screen) {
    static std::once_flag once;
    std::call_once(once, [] { CGRequestScreenCaptureAccess(); });
    std::cerr << "Screen capture permission is missing. In System Settings > Privacy & Security > Screen & System Audio Recording, "
                 "enable the app that started relay (for example, your terminal), then restart it.\n";
  }
  if (!input) {
    static std::once_flag once;
    std::call_once(once, [] { CGRequestPostEventAccess(); });
    std::cerr << "Accessibility permission is missing. In System Settings > Privacy & Security > Accessibility, "
                 "enable the app that started relay (for example, your terminal), then restart it.\n";
  }
  if (!screen || !input) return false;
  if (options.virtual_display) {
    std::string error;
    const uint32_t id = createVirtualDisplay(options.virtual_spec, error);
    if (!id) { std::cerr << error << '\n'; return false; }
    {
      std::lock_guard<std::mutex> lock(displayMutex);
      chosen = std::to_string(id);
    }
    std::cerr << "Owned virtual display " << id << " (" << options.virtual_spec.width << 'x' << options.virtual_spec.height
              << " points at " << options.virtual_spec.scale << "x, 60 Hz)\n";
  }
  try {
    const Display display = findDisplay();
    if (display.bounds.size.width > 0) options.point_scale_x = double(display.width) / display.bounds.size.width;
    if (display.bounds.size.height > 0) options.point_scale_y = double(display.height) / display.bounds.size.height;
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return false; }
  return true;
}
}
}
