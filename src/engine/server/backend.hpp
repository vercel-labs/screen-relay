#pragma once

#include "core/audio-source.hpp"
#include "core/capture-source.hpp"
#include "core/clipboard.hpp"
#include "core/input.hpp"
#include "core/native-options.hpp"
#include <memory>
#include <string>

namespace relay {
struct Backend {
  const char* name;
  bool (*initialize)(const NativeOptions& options);
  std::unique_ptr<CaptureSource> (*capture)();
  std::unique_ptr<InputBackend> (*input)();
  /// The desktop clipboard, or null when this desktop has none the engine can use.
  std::unique_ptr<ClipboardBackend> (*clipboard)(ClipboardChanged changed);
  /// The desktop audio backend, or null when this platform has none; the factory may also return null or throw.
  std::unique_ptr<AudioBackend> (*audio)(const AudioBackendConfig& config);
};
const Backend& defaultBackend();
const Backend& backendFor(const std::string& name);
std::string backendNames();
}
