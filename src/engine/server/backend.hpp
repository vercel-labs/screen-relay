#pragma once

#include "core/audio-source.hpp"
#include "core/capture-source.hpp"
#include "core/clip-request.hpp"
#include "core/clipboard.hpp"
#include "core/input.hpp"
#include "core/native-options.hpp"
#include <cstdint>
#include <memory>
#include <string>

namespace relay {
/// Window enumeration and geometry a desktop exposes over HTTP.
struct WindowHooks {
  std::string (*json)(double scale_x, double scale_y);
  bool (*rect)(uint32_t window_id, double scale_x, double scale_y, int frame_width, int frame_height, int& x, int& y,
               int& width, int& height);
};
/// Clip recording and retrieval a desktop exposes over HTTP.
struct ClipHooks {
  std::string (*start)(const ClipRequest& request, std::string& error);
  std::string (*status)(const std::string& id);
  bool (*stop)(const std::string& id, std::string& error);
  std::string (*path)(const std::string& id);
  bool (*remove)(const std::string& id);
  void (*stopAll)();
};
struct Backend {
  const char* name;
  bool (*initialize)(NativeOptions& options);
  std::unique_ptr<CaptureSource> (*capture)();
  std::unique_ptr<InputBackend> (*input)();
  /// The desktop clipboard, or null when this desktop has none the engine can use.
  std::unique_ptr<ClipboardBackend> (*clipboard)(ClipboardChanged changed);
  /// The desktop audio backend, or null when this platform has none; the factory may also return null or throw.
  std::unique_ptr<AudioBackend> (*audio)(const AudioBackendConfig& config) = nullptr;
  /// Window routes, or null when the desktop cannot enumerate windows.
  const WindowHooks* windows = nullptr;
  /// Clip routes, or null when the desktop cannot record clips.
  const ClipHooks* clips = nullptr;
};
const Backend& defaultBackend();
const Backend& backendFor(const std::string& name);
std::string backendNames();
}
