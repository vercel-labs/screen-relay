#include "backend.hpp"
#ifdef RELAY_AUDIO
#if defined(RELAY_BACKEND_x11) || defined(RELAY_BACKEND_wayland)
#include "backends/linux/audio.hpp"
#endif
#ifdef RELAY_BACKEND_macos
#include "backends/macos/audio.hpp"
#endif
#ifdef RELAY_BACKEND_windows
#include "backends/windows/audio.hpp"
#endif
#endif
#include <stdexcept>

namespace relay {
#ifdef RELAY_BACKEND_x11
namespace x11 {
bool initializeNativeBackend(const std::string& output, unsigned fps);
std::unique_ptr<CaptureSource> makeCaptureSource();
std::unique_ptr<InputBackend> makeInputBackend();
std::unique_ptr<ClipboardBackend> makeClipboard(ClipboardChanged changed);
}
#endif
#ifdef RELAY_BACKEND_wayland
namespace wayland {
bool initializeNativeBackend(const std::string& output, unsigned fps);
std::unique_ptr<CaptureSource> makeCaptureSource();
std::unique_ptr<InputBackend> makeInputBackend();
std::unique_ptr<ClipboardBackend> makeClipboard(ClipboardChanged changed);
}
#endif
#ifdef RELAY_BACKEND_windows
namespace windows {
bool initializeNativeBackend(const std::string& output, unsigned fps);
std::unique_ptr<CaptureSource> makeCaptureSource();
std::unique_ptr<InputBackend> makeInputBackend();
std::unique_ptr<ClipboardBackend> makeClipboard(ClipboardChanged changed);
}
#endif
#ifdef RELAY_BACKEND_macos
namespace macos {
bool initializeNativeBackend(const std::string& output, unsigned fps);
std::unique_ptr<CaptureSource> makeCaptureSource();
std::unique_ptr<InputBackend> makeInputBackend();
std::unique_ptr<ClipboardBackend> makeClipboard(ClipboardChanged changed);
}
#endif
#ifdef RELAY_BACKEND_android
namespace android {
bool initializeNativeBackend(const std::string& output, unsigned fps);
std::unique_ptr<CaptureSource> makeCaptureSource();
std::unique_ptr<InputBackend> makeInputBackend();
std::unique_ptr<ClipboardBackend> makeClipboard(ClipboardChanged changed);
}
#endif

namespace {
#ifdef RELAY_AUDIO
#define RELAY_AUDIO_FACTORY(factory) factory
#else
#define RELAY_AUDIO_FACTORY(factory) nullptr
#endif
const Backend backends[] = {
#ifdef RELAY_BACKEND_x11
  {"x11", x11::initializeNativeBackend, x11::makeCaptureSource, x11::makeInputBackend, x11::makeClipboard,
   RELAY_AUDIO_FACTORY(linux_audio::makeAudioBackend)},
#endif
#ifdef RELAY_BACKEND_wayland
  {"wayland", wayland::initializeNativeBackend, wayland::makeCaptureSource, wayland::makeInputBackend, wayland::makeClipboard,
   RELAY_AUDIO_FACTORY(linux_audio::makeAudioBackend)},
#endif
#ifdef RELAY_BACKEND_windows
  {"windows", windows::initializeNativeBackend, windows::makeCaptureSource, windows::makeInputBackend, windows::makeClipboard,
   RELAY_AUDIO_FACTORY(windows::makeAudioBackend)},
#endif
#ifdef RELAY_BACKEND_macos
  {"macos", macos::initializeNativeBackend, macos::makeCaptureSource, macos::makeInputBackend, macos::makeClipboard,
   RELAY_AUDIO_FACTORY(macos::makeAudioBackend)},
#endif
#ifdef RELAY_BACKEND_android
  {"android", android::initializeNativeBackend, android::makeCaptureSource, android::makeInputBackend, android::makeClipboard},
#endif
};
#undef RELAY_AUDIO_FACTORY
}

const Backend& defaultBackend() { return backends[0]; }
std::string backendNames() {
  std::string names;
  for (const auto& backend : backends) {
    if (!names.empty()) names += ", ";
    names += backend.name;
  }
  return names;
}
const Backend& backendFor(const std::string& name) {
  for (const auto& backend : backends)
    if (name == backend.name) return backend;
  throw std::runtime_error("Unknown backend '" + name + "'; compiled backends: " + backendNames());
}
}
