#pragma once
#include "core/audio-source.hpp"
#include <memory>

namespace relay {
namespace windows {
/// Creates the WASAPI loopback audio backend that captures this session's default playback device.
std::unique_ptr<AudioBackend> makeAudioBackend(const AudioBackendConfig& config);
}
}
