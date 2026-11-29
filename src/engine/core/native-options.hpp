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
  /// Pixels per logical point of the selected display, 1 when the backend cannot tell.
  double point_scale = 1.0;
};
}  // namespace relay
