#pragma once

#include <algorithm>

namespace relay {

/// The VBV limits x264 runs with, so jitter is measured against what was applied, not the last request.
struct X264VbvLimits {
  int max_kbit = 0;
  int buf_kbit = 0;
  bool wide = false;

  /// Reports whether moving to `next` clears the 5 percent cut, 10 percent raise, and 10 percent buffer thresholds.
  constexpr bool needsReconfigure(const X264VbvLimits& next) const {
    if (wide != next.wide) return true;
    if (next.max_kbit < max_kbit && (max_kbit - next.max_kbit) * 20 >= std::max(1, max_kbit)) return true;
    if (next.max_kbit > max_kbit && (next.max_kbit - max_kbit) * 10 >= std::max(1, max_kbit)) return true;
    const int delta = next.buf_kbit > buf_kbit ? next.buf_kbit - buf_kbit : buf_kbit - next.buf_kbit;
    return delta * 10 >= std::max(1, buf_kbit);
  }
};

}
