#pragma once
#include "core/audio-source.hpp"
#include <memory>

namespace relay::macos {
/// Returns the ScreenCaptureKit desktop audio backend. Throws std::runtime_error before macOS 13.
std::unique_ptr<AudioBackend> makeAudioBackend(const AudioBackendConfig& config);
}
