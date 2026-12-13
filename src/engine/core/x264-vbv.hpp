#pragma once

#include <algorithm>

namespace relay {

/// Decides whether the applied VBV limits need reconfiguring, ignoring jitter below 5 percent cuts and 10 percent raises.
constexpr bool shouldReconfigVbv(int cur_max_kbit, int want_max_kbit, int cur_buf_kbit, int want_buf_kbit,
                                 bool cur_wide, bool want_wide) {
  if (cur_wide != want_wide) return true;
  if (want_max_kbit < cur_max_kbit && (cur_max_kbit - want_max_kbit) * 20 >= std::max(1, cur_max_kbit)) return true;
  if (want_max_kbit > cur_max_kbit && (want_max_kbit - cur_max_kbit) * 10 >= std::max(1, cur_max_kbit)) return true;
  const int buffer_delta = want_buf_kbit > cur_buf_kbit ? want_buf_kbit - cur_buf_kbit : cur_buf_kbit - want_buf_kbit;
  return buffer_delta * 10 >= std::max(1, cur_buf_kbit);
}

/// The VBV limits x264 is running with, so jitter is measured against what was applied, not the last request.
struct X264VbvLimits {
  int max_kbit = 0, buf_kbit = 0;
  bool wide = true;

  /// Records the limits x264 now runs with, after opening the codec or accepting a reconfigure.
  void apply(int maxKbit, int bufKbit, bool wideVbv) {
    max_kbit = maxKbit;
    buf_kbit = bufKbit;
    wide = wideVbv;
  }

  /// Reports whether the wanted limits differ enough from the applied ones to be worth a reconfigure call.
  bool shouldReconfigure(int wantMaxKbit, int wantBufKbit, bool wantWide) const {
    return shouldReconfigVbv(max_kbit, wantMaxKbit, buf_kbit, wantBufKbit, wide, wantWide);
  }
};

}
