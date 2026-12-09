#pragma once

#include "core/virtual-display-spec.hpp"
#include <string>

namespace relay {
/** What the engine asks a native backend to prepare before capture starts. */
struct NativeOptions {
  std::string output;
  unsigned fps = 60;
  bool virtual_display = false;
  VirtualDisplaySpec virtual_spec;
};
}  // namespace relay
