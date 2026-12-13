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
  /// Pixels per logical point of the selected display on each axis, 1 when the backend cannot tell.
  double point_scale_x = 1.0;
  double point_scale_y = 1.0;
  /// Requested stream scale from 0.1 to 1.0; the backend sizes its capture surface by this factor.
  double stream_scale = 1.0;
};
}  // namespace relay
