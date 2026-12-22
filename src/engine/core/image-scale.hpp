#pragma once

#include "capture-source.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace relay {

namespace detail {

/** Rounded area average of one destination pixel, matching the scalar box filter bit for bit. */
inline void averagePixel(const uint8_t* src, int src_stride, int sx0, int sx1, int sy0, int sy1, uint8_t* out) {
  uint32_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
  uint32_t count = 0;
  for (int sy = sy0; sy < sy1; ++sy) {
    const uint8_t* in_row = src + size_t(sy) * size_t(src_stride) + size_t(sx0) * 4u;
    for (int sx = sx0; sx < sx1; ++sx, in_row += 4) {
      c0 += in_row[0];
      c1 += in_row[1];
      c2 += in_row[2];
      c3 += in_row[3];
      ++count;
    }
  }
  if (!count) return;
  const uint32_t half = count / 2u;
  out[0] = uint8_t((c0 + half) / count);
  out[1] = uint8_t((c1 + half) / count);
  out[2] = uint8_t((c2 + half) / count);
  out[3] = uint8_t((c3 + half) / count);
}

/** Fixed-point multiplier that turns a 16-bit channel sum into its rounded average over count pixels. */
inline uint16_t averageMul(uint32_t count) {
  return count == 1u ? uint16_t(65535) : uint16_t((65536u + count - 1u) / count);
}

/** Addend that pairs with averageMul: the rounding half, plus the correction that keeps count 1 exact. */
inline uint16_t averageAdd(uint32_t count) {
  return count == 1u ? uint16_t(1) : uint16_t(count / 2u);
}

/** Per-thread scratch rows, kept between calls so a scaler never allocates on the hot path or shares state. */
template <typename T>
struct RowCache {
  std::vector<T> cells;
  int first = 0;
  int count = 0;

  /** Sections the cache for one destination row of row_stride values and invalidates its contents. */
  T* reset(int row_stride, int capacity_rows) {
    first = 0;
    count = 0;
    const size_t needed = size_t(row_stride) * size_t(capacity_rows);
    if (cells.size() < needed) cells.resize(needed);
    return cells.data();
  }
};

/** 16-bit row cache for area filters of at most small_count_limit source pixels per destination pixel. */
inline RowCache<uint16_t>& rowCache16() {
  thread_local RowCache<uint16_t> cache;
  return cache;
}

/** 64-bit row cache for area filters whose pixel count exceeds the 16-bit range. */
inline RowCache<uint64_t>& rowCache64() {
  thread_local RowCache<uint64_t> cache;
  return cache;
}

}

/** Precomputed integer box-filter source pixel ranges for scaling one 4-byte-per-pixel surface. */
struct RgbaScaleTable {
  /** Kernel the table selects: an exact row copy, an exact 2x2 box average, or the general area filter. */
  enum class Mode : uint8_t { general, identity, box2x2 };

  /** Fixed-point divide coefficients for one vertical span, one entry per destination channel value. */
  struct SpanCoeffs {
    std::vector<uint16_t> mul;
    std::vector<uint16_t> add;
  };

  static constexpr int small_count_limit = 16;

  int src_width = 0;
  int src_height = 0;
  int dst_width = 0;
  int dst_height = 0;
  std::vector<int> x0;
  std::vector<int> x1;
  std::vector<int> y0;
  std::vector<int> y1;
  std::vector<int> x_span;
  std::vector<int> y_span;
  std::vector<uint8_t> y_slot;
  std::vector<SpanCoeffs> coeffs;
  Mode mode = Mode::general;
  bool small = false;
  int max_x_span = 0;
  int max_y_span = 0;
  int64_t max_count = 0;

  void build(int sw, int sh, int dw, int dh) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) {
      *this = RgbaScaleTable();
      return;
    }
    if (src_width == sw && src_height == sh && dst_width == dw && dst_height == dh) return;
    src_width = sw;
    src_height = sh;
    dst_width = dw;
    dst_height = dh;
    x0.resize(size_t(dw));
    x1.resize(size_t(dw));
    y0.resize(size_t(dh));
    y1.resize(size_t(dh));
    x_span.resize(size_t(dw));
    y_span.resize(size_t(dh));
    max_x_span = 0;
    max_y_span = 0;
    for (int dx = 0; dx < dw; ++dx) {
      const int start = int(int64_t(dx) * sw / dw);
      const int end = std::min(sw, std::max(start + 1, int((int64_t(dx + 1) * sw + dw - 1) / dw)));
      x0[size_t(dx)] = start;
      x1[size_t(dx)] = end;
      x_span[size_t(dx)] = end - start;
      max_x_span = std::max(max_x_span, end - start);
    }
    for (int dy = 0; dy < dh; ++dy) {
      const int start = int(int64_t(dy) * sh / dh);
      const int end = std::min(sh, std::max(start + 1, int((int64_t(dy + 1) * sh + dh - 1) / dh)));
      y0[size_t(dy)] = start;
      y1[size_t(dy)] = end;
      y_span[size_t(dy)] = end - start;
      max_y_span = std::max(max_y_span, end - start);
    }
    max_count = int64_t(max_x_span) * int64_t(max_y_span);
    y_slot.clear();
    coeffs.clear();
    mode = Mode::general;
    small = false;
    if (sw == dw && sh == dh) {
      mode = Mode::identity;
      return;
    }
    if (int64_t(dw) * 2 == sw && int64_t(dh) * 2 == sh) {
      mode = Mode::box2x2;
      return;
    }
    if (max_count > small_count_limit) return;
    small = true;
    std::array<int, small_count_limit + 1> slots;
    slots.fill(-1);
    y_slot.assign(size_t(dh), 0);
    for (int dy = 0; dy < dh; ++dy) {
      const int span = y_span[size_t(dy)];
      int slot = slots[size_t(span)];
      if (slot < 0) {
        slot = int(coeffs.size());
        slots[size_t(span)] = slot;
        coeffs.push_back(SpanCoeffs{});
        coeffs.back().mul.resize(size_t(dw) * 4u);
        coeffs.back().add.resize(size_t(dw) * 4u);
        for (int dx = 0; dx < dw; ++dx) {
          const uint32_t count = uint32_t(x_span[size_t(dx)]) * uint32_t(span);
          const uint16_t mul = detail::averageMul(count);
          const uint16_t add = detail::averageAdd(count);
          for (int c = 0; c < 4; ++c) {
            coeffs.back().mul[size_t(dx) * 4u + size_t(c)] = mul;
            coeffs.back().add[size_t(dx) * 4u + size_t(c)] = add;
          }
        }
      }
      y_slot[size_t(dy)] = uint8_t(slot);
    }
  }
};

namespace detail {

/** Sums a run of destination columns sharing one source span, widening each channel to the accumulator width. */
template <typename Acc, int Span>
inline void horizontalSpan(const uint8_t* row, const int* columns, Acc* out, int count) {
  static_assert(Span >= 1 && Span <= 4, "specialized spans cover up to 4 source pixels");
  for (int i = 0; i < count; ++i) {
    const uint8_t* p = row + size_t(columns[i]) * 4u;
    Acc values[4] = {p[0], p[1], p[2], p[3]};
    for (int j = 1; j < Span; ++j) {
      const uint8_t* q = p + size_t(j) * 4u;
      values[0] += q[0];
      values[1] += q[1];
      values[2] += q[2];
      values[3] += q[3];
    }
    std::memcpy(out + size_t(i) * 4u, values, sizeof values);
  }
}

/** Sums destination columns with arbitrary source spans into channel sums of the accumulator width. */
template <typename Acc>
inline void horizontalAny(const uint8_t* row, const int* x0, const int* x1, int first, int count, Acc* out) {
  for (int i = 0; i < count; ++i) {
    const int dx = first + i;
    const uint8_t* p = row + size_t(x0[dx]) * 4u;
    const uint8_t* stop = row + size_t(x1[dx]) * 4u;
    Acc values[4] = {0, 0, 0, 0};
    for (; p < stop; p += 4) {
      values[0] += p[0];
      values[1] += p[1];
      values[2] += p[2];
      values[3] += p[3];
    }
    std::memcpy(out + size_t(i) * 4u, values, sizeof values);
  }
}

/** Sums one source row into channel sums for the destination columns in [dx0, dx1). */
template <typename Acc>
inline void horizontalRow(const uint8_t* row, const RgbaScaleTable& table, int dx0, int dx1, Acc* out) {
  int dx = dx0;
  while (dx < dx1) {
    const int span = table.x_span[size_t(dx)];
    int end = dx + 1;
    while (end < dx1 && table.x_span[size_t(end)] == span) ++end;
    Acc* target = out + size_t(dx - dx0) * 4u;
    switch (span) {
      case 1: horizontalSpan<Acc, 1>(row, table.x0.data() + dx, target, end - dx); break;
      case 2: horizontalSpan<Acc, 2>(row, table.x0.data() + dx, target, end - dx); break;
      case 3: horizontalSpan<Acc, 3>(row, table.x0.data() + dx, target, end - dx); break;
      case 4: horizontalSpan<Acc, 4>(row, table.x0.data() + dx, target, end - dx); break;
      default: horizontalAny<Acc>(row, table.x0.data(), table.x1.data(), dx, end - dx, target); break;
    }
    dx = end;
  }
}

/** Applies the fixed-point reciprocal to summed wide rows and stores rounded 8-bit channels. */
inline void finalizeRows16(const uint16_t* const* rows, int row_count, const uint16_t* mul, const uint16_t* add,
                           uint8_t* out, int pixels) {
  int i = 0;
#if defined(__aarch64__)
  for (; i + 4 <= pixels; i += 4) {
    const size_t offset = size_t(i) * 4u;
    uint16x8_t acc0 = vld1q_u16(rows[0] + offset);
    uint16x8_t acc1 = vld1q_u16(rows[0] + offset + 8);
    for (int r = 1; r < row_count; ++r) {
      acc0 = vaddq_u16(acc0, vld1q_u16(rows[r] + offset));
      acc1 = vaddq_u16(acc1, vld1q_u16(rows[r] + offset + 8));
    }
    const uint16x8_t add0 = vld1q_u16(add + offset);
    const uint16x8_t add1 = vld1q_u16(add + offset + 8);
    const uint16x8_t mul0 = vld1q_u16(mul + offset);
    const uint16x8_t mul1 = vld1q_u16(mul + offset + 8);
    acc0 = vaddq_u16(acc0, add0);
    acc1 = vaddq_u16(acc1, add1);
    const uint16x8_t res0 = vcombine_u16(vshrn_n_u32(vmull_u16(vget_low_u16(acc0), vget_low_u16(mul0)), 16),
                                         vshrn_n_u32(vmull_u16(vget_high_u16(acc0), vget_high_u16(mul0)), 16));
    const uint16x8_t res1 = vcombine_u16(vshrn_n_u32(vmull_u16(vget_low_u16(acc1), vget_low_u16(mul1)), 16),
                                         vshrn_n_u32(vmull_u16(vget_high_u16(acc1), vget_high_u16(mul1)), 16));
    vst1q_u8(out + size_t(i) * 4u, vcombine_u8(vqmovn_u16(res0), vqmovn_u16(res1)));
  }
#elif defined(__SSE2__)
  for (; i + 4 <= pixels; i += 4) {
    const size_t offset = size_t(i) * 4u;
    __m128i acc0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[0] + offset));
    __m128i acc1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[0] + offset + 8));
    for (int r = 1; r < row_count; ++r) {
      acc0 = _mm_add_epi16(acc0, _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[r] + offset)));
      acc1 = _mm_add_epi16(acc1, _mm_loadu_si128(reinterpret_cast<const __m128i*>(rows[r] + offset + 8)));
    }
    acc0 = _mm_mulhi_epu16(_mm_add_epi16(acc0, _mm_loadu_si128(reinterpret_cast<const __m128i*>(add + offset))),
                           _mm_loadu_si128(reinterpret_cast<const __m128i*>(mul + offset)));
    acc1 = _mm_mulhi_epu16(_mm_add_epi16(acc1, _mm_loadu_si128(reinterpret_cast<const __m128i*>(add + offset + 8))),
                           _mm_loadu_si128(reinterpret_cast<const __m128i*>(mul + offset + 8)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + size_t(i) * 4u), _mm_packus_epi16(acc0, acc1));
  }
#endif
  for (; i < pixels; ++i) {
    const size_t offset = size_t(i) * 4u;
    for (int c = 0; c < 4; ++c) {
      uint32_t sum = 0;
      for (int r = 0; r < row_count; ++r) sum += rows[r][offset + size_t(c)];
      out[offset + size_t(c)] = uint8_t(((sum + add[offset + size_t(c)]) * mul[offset + size_t(c)]) >> 16);
    }
  }
}

#if defined(__aarch64__)
/** Averages eight aligned 2x2 source blocks into eight destination pixels, rounding to nearest. */
inline void box2x2Neon8(const uint8_t* top, const uint8_t* bottom, uint8_t* out) {
  const uint8x16x4_t t = vld4q_u8(top);
  const uint8x16x4_t b = vld4q_u8(bottom);
  uint8x8x4_t result;
  for (int c = 0; c < 4; ++c) {
    const uint16x8_t sum = vaddq_u16(vpaddlq_u8(t.val[c]), vpaddlq_u8(b.val[c]));
    result.val[c] = vrshrn_n_u16(sum, 2);
  }
  vst4_u8(out, result);
}
#endif

#if defined(__SSE2__)
/** Averages four aligned 2x2 source blocks into four destination pixels, rounding to nearest. */
inline void box2x2Sse4(const uint8_t* top, const uint8_t* bottom, uint8_t* out) {
  const __m128i zero = _mm_setzero_si128();
  const __m128i half = _mm_set1_epi16(2);
  const __m128i t0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(top));
  const __m128i t1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(top + 16));
  const __m128i b0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(bottom));
  const __m128i b1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(bottom + 16));
  const __m128i first_pair = _mm_add_epi16(_mm_unpacklo_epi8(t0, zero), _mm_unpacklo_epi8(b0, zero));
  const __m128i second_pair = _mm_add_epi16(_mm_unpackhi_epi8(t0, zero), _mm_unpackhi_epi8(b0, zero));
  const __m128i third_pair = _mm_add_epi16(_mm_unpacklo_epi8(t1, zero), _mm_unpacklo_epi8(b1, zero));
  const __m128i fourth_pair = _mm_add_epi16(_mm_unpackhi_epi8(t1, zero), _mm_unpackhi_epi8(b1, zero));
  const __m128i s0 = _mm_add_epi16(first_pair, _mm_srli_si128(first_pair, 8));
  const __m128i s1 = _mm_add_epi16(second_pair, _mm_srli_si128(second_pair, 8));
  const __m128i s2 = _mm_add_epi16(third_pair, _mm_srli_si128(third_pair, 8));
  const __m128i s3 = _mm_add_epi16(fourth_pair, _mm_srli_si128(fourth_pair, 8));
  const __m128i lo = _mm_srli_epi16(_mm_add_epi16(_mm_unpacklo_epi64(s0, s1), half), 2);
  const __m128i hi = _mm_srli_epi16(_mm_add_epi16(_mm_unpacklo_epi64(s2, s3), half), 2);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm_packus_epi16(lo, hi));
}
#endif

/** Scales a destination rectangle by separable 16-bit accumulation and one exact fixed-point divide. */
inline void scaleSmallRect(const uint8_t* src, int src_stride, const RgbaScaleTable& table, uint8_t* dst,
                           int dst_stride, int dx0, int dy0, int dx1, int dy1) {
  const int row_values = (dx1 - dx0) * 4;
  RowCache<uint16_t>& cache = rowCache16();
  uint16_t* rows = cache.reset(row_values, table.max_y_span);
  for (int dy = dy0; dy < dy1; ++dy) {
    const int sy0 = table.y0[size_t(dy)];
    const int sy1 = table.y1[size_t(dy)];
    int cached = 0;
    if (cache.count > 0) {
      const int drop = sy0 - cache.first;
      if (drop >= 0 && drop < cache.count) {
        cached = std::min(cache.count - drop, sy1 - sy0);
        if (drop > 0) {
          std::memmove(rows, rows + size_t(drop) * size_t(row_values),
                       size_t(cached) * size_t(row_values) * sizeof(uint16_t));
        }
      }
    }
    for (int sy = sy0 + cached; sy < sy1; ++sy) {
      horizontalRow<uint16_t>(src + size_t(sy) * size_t(src_stride), table, dx0, dx1,
                              rows + size_t(sy - sy0) * size_t(row_values));
    }
    cache.first = sy0;
    cache.count = sy1 - sy0;
    const RgbaScaleTable::SpanCoeffs& entry = table.coeffs[table.y_slot[size_t(dy)]];
    const uint16_t* stacked[RgbaScaleTable::small_count_limit];
    for (int r = 0; r < cache.count; ++r) stacked[r] = rows + size_t(r) * size_t(row_values);
    finalizeRows16(stacked, cache.count, entry.mul.data() + size_t(dx0) * 4u,
                   entry.add.data() + size_t(dx0) * 4u,
                   dst + size_t(dy) * size_t(dst_stride) + size_t(dx0) * 4u, dx1 - dx0);
  }
}

/** Scales a destination rectangle by separable 64-bit accumulation and the exact integer divide. */
inline void scaleLargeRect(const uint8_t* src, int src_stride, const RgbaScaleTable& table, uint8_t* dst,
                           int dst_stride, int dx0, int dy0, int dx1, int dy1) {
  const int row_values = (dx1 - dx0) * 4;
  RowCache<uint64_t>& cache = rowCache64();
  uint64_t* rows = cache.reset(row_values, table.max_y_span);
  for (int dy = dy0; dy < dy1; ++dy) {
    const int sy0 = table.y0[size_t(dy)];
    const int sy1 = table.y1[size_t(dy)];
    const int span = sy1 - sy0;
    int cached = 0;
    if (cache.count > 0) {
      const int drop = sy0 - cache.first;
      if (drop >= 0 && drop < cache.count) {
        cached = std::min(cache.count - drop, span);
        if (drop > 0) {
          std::memmove(rows, rows + size_t(drop) * size_t(row_values),
                       size_t(cached) * size_t(row_values) * sizeof(uint64_t));
        }
      }
    }
    for (int sy = sy0 + cached; sy < sy1; ++sy) {
      horizontalRow<uint64_t>(src + size_t(sy) * size_t(src_stride), table, dx0, dx1,
                              rows + size_t(sy - sy0) * size_t(row_values));
    }
    cache.first = sy0;
    cache.count = span;
    uint8_t* out_row = dst + size_t(dy) * size_t(dst_stride) + size_t(dx0) * 4u;
    for (int dx = dx0; dx < dx1; ++dx) {
      const uint64_t count = uint64_t(table.x_span[size_t(dx)]) * uint64_t(span);
      if (count == 0) continue;
      const uint64_t half = count / 2u;
      const size_t offset = size_t(dx - dx0) * 4u;
      uint8_t* out = out_row + offset;
      for (int c = 0; c < 4; ++c) {
        uint64_t sum = 0;
        for (int r = 0; r < span; ++r) sum += rows[size_t(r) * size_t(row_values) + offset + size_t(c)];
        out[c] = uint8_t((sum + half) / count);
      }
    }
  }
}

/** Scales a destination rectangle by the exact 2x2 box average, with a vector block and a scalar tail. */
inline void scaleBox2x2Rect(const uint8_t* src, int src_stride, const RgbaScaleTable& table, uint8_t* dst,
                            int dst_stride, int dx0, int dy0, int dx1, int dy1) {
  for (int dy = dy0; dy < dy1; ++dy) {
    int dx = dx0;
    uint8_t* out_row = dst + size_t(dy) * size_t(dst_stride);
#if defined(__aarch64__)
    const uint8_t* top = src + size_t(2 * dy) * size_t(src_stride) + size_t(2 * dx0) * 4u;
    const uint8_t* bottom = top + src_stride;
    for (; dx + 8 <= dx1; dx += 8) {
      box2x2Neon8(top, bottom, out_row + size_t(dx) * 4u);
      top += 64;
      bottom += 64;
    }
#elif defined(__SSE2__)
    const uint8_t* top = src + size_t(2 * dy) * size_t(src_stride) + size_t(2 * dx0) * 4u;
    const uint8_t* bottom = top + src_stride;
    for (; dx + 4 <= dx1; dx += 4) {
      box2x2Sse4(top, bottom, out_row + size_t(dx) * 4u);
      top += 32;
      bottom += 32;
    }
#endif
    for (; dx < dx1; ++dx) {
      averagePixel(src, src_stride, table.x0[size_t(dx)], table.x1[size_t(dx)], table.y0[size_t(dy)],
                   table.y1[size_t(dy)], out_row + size_t(dx) * 4u);
    }
  }
}

}

/** Area-averages a rectangular destination region of a 4-byte-per-pixel BGRA/ARGB surface. */
inline void scaleRgbaRect(const uint8_t* src, int src_stride, const RgbaScaleTable& table,
                          uint8_t* dst, int dst_stride, const DamageRect& rect) {
  if (table.src_width <= 0 || table.src_height <= 0 || table.dst_width <= 0 || table.dst_height <= 0) return;
  const int dx0 = std::clamp(rect.x, 0, table.dst_width);
  const int dy0 = std::clamp(rect.y, 0, table.dst_height);
  const int dx1 = std::clamp(rect.x + rect.width, dx0, table.dst_width);
  const int dy1 = std::clamp(rect.y + rect.height, dy0, table.dst_height);
  if (dx1 <= dx0 || dy1 <= dy0) return;
  switch (table.mode) {
    case RgbaScaleTable::Mode::identity: {
      const size_t bytes = size_t(dx1 - dx0) * 4u;
      const size_t offset = size_t(dx0) * 4u;
      const size_t rows = size_t(dy1 - dy0);
      const uint8_t* first_src = src + size_t(dy0) * size_t(src_stride) + offset;
      const uint8_t* first_dst = dst + size_t(dy0) * size_t(dst_stride) + offset;
      const uintptr_t src_lo = uintptr_t(first_src);
      const uintptr_t dst_lo = uintptr_t(first_dst);
      const uintptr_t src_hi = src_lo + (rows - 1u) * size_t(src_stride) + bytes;
      const uintptr_t dst_hi = dst_lo + (rows - 1u) * size_t(dst_stride) + bytes;
      const bool overlaps = src_lo < dst_hi && dst_lo < src_hi;
      if (overlaps && (src_stride != dst_stride || size_t(src_stride) < bytes)) {
        std::vector<uint8_t> scratch(rows * bytes);
        for (int dy = dy0; dy < dy1; ++dy) {
          std::memcpy(scratch.data() + size_t(dy - dy0) * bytes,
                      src + size_t(dy) * size_t(src_stride) + offset, bytes);
        }
        for (int dy = dy0; dy < dy1; ++dy) {
          std::memcpy(dst + size_t(dy) * size_t(dst_stride) + offset,
                      scratch.data() + size_t(dy - dy0) * bytes, bytes);
        }
      } else if (dst_lo > src_lo) {
        for (int dy = dy1 - 1; dy >= dy0; --dy) {
          std::memmove(dst + size_t(dy) * size_t(dst_stride) + offset,
                       src + size_t(dy) * size_t(src_stride) + offset, bytes);
        }
      } else {
        for (int dy = dy0; dy < dy1; ++dy) {
          std::memmove(dst + size_t(dy) * size_t(dst_stride) + offset,
                       src + size_t(dy) * size_t(src_stride) + offset, bytes);
        }
      }
      return;
    }
    case RgbaScaleTable::Mode::box2x2:
      detail::scaleBox2x2Rect(src, src_stride, table, dst, dst_stride, dx0, dy0, dx1, dy1);
      return;
    case RgbaScaleTable::Mode::general:
      if (table.small) {
        detail::scaleSmallRect(src, src_stride, table, dst, dst_stride, dx0, dy0, dx1, dy1);
      } else {
        detail::scaleLargeRect(src, src_stride, table, dst, dst_stride, dx0, dy0, dx1, dy1);
      }
      return;
  }
}

/** Returns the slice of a scale table covering a destination rectangle, so only those pixels are scaled. */
inline RgbaScaleTable scaleTableForRect(const RgbaScaleTable& table, const DamageRect& rect) {
  const int64_t left = std::clamp<int64_t>(int64_t(rect.x), 0, int64_t(table.dst_width));
  const int64_t top = std::clamp<int64_t>(int64_t(rect.y), 0, int64_t(table.dst_height));
  const int64_t right = std::clamp<int64_t>(int64_t(rect.x) + int64_t(rect.width), left, int64_t(table.dst_width));
  const int64_t bottom = std::clamp<int64_t>(int64_t(rect.y) + int64_t(rect.height), top, int64_t(table.dst_height));
  RgbaScaleTable slice;
  slice.src_width = table.src_width;
  slice.src_height = table.src_height;
  slice.dst_width = int(right - left);
  slice.dst_height = int(bottom - top);
  slice.max_y_span = table.max_y_span;
  slice.x0.assign(table.x0.begin() + ptrdiff_t(left), table.x0.begin() + ptrdiff_t(right));
  slice.x1.assign(table.x1.begin() + ptrdiff_t(left), table.x1.begin() + ptrdiff_t(right));
  slice.x_span.assign(table.x_span.begin() + ptrdiff_t(left), table.x_span.begin() + ptrdiff_t(right));
  slice.y0.assign(table.y0.begin() + ptrdiff_t(top), table.y0.begin() + ptrdiff_t(bottom));
  slice.y1.assign(table.y1.begin() + ptrdiff_t(top), table.y1.begin() + ptrdiff_t(bottom));
  return slice;
}

/** Scales an entire 4-byte-per-pixel BGRA/ARGB frame into dst using exact area averaging. */
inline void scaleRgbaFrame(const uint8_t* src, int src_stride, int src_w, int src_h,
                           uint8_t* dst, int dst_stride, int dst_w, int dst_h) {
  RgbaScaleTable table;
  table.build(src_w, src_h, dst_w, dst_h);
  scaleRgbaRect(src, src_stride, table, dst, dst_stride, {0, 0, dst_w, dst_h});
}

inline void scaleWeightedRgbaFrame(const uint8_t* src, int src_stride, int sw, int sh,
                                   uint8_t* dst, int dst_stride, int dw, int dh) {
  if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
  RgbaScaleTable table;
  table.build(sw, sh, dw, dh);
  const uint64_t total = uint64_t(sw) * uint64_t(sh);
  for (int dy = 0; dy < dh; ++dy) {
    const int sy0 = table.y0[size_t(dy)];
    const int sy1 = table.y1[size_t(dy)];
    const int64_t full_y = dy;
    uint8_t* out_row = dst + size_t(dy) * size_t(dst_stride);
    for (int dx = 0; dx < dw; ++dx) {
      const int sx0 = table.x0[size_t(dx)];
      const int sx1 = table.x1[size_t(dx)];
      const int64_t full_x = dx;
      uint64_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
      for (int sy = sy0; sy < sy1; ++sy) {
        const int64_t wy = std::min((full_y + 1) * sh, int64_t(sy + 1) * dh) -
                           std::max(full_y * sh, int64_t(sy) * dh);
        uint32_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
        const uint8_t* in_row = src + size_t(sy) * size_t(src_stride) + size_t(sx0) * 4u;
        for (int sx = sx0; sx < sx1; ++sx, in_row += 4) {
          const int64_t wx = std::min((full_x + 1) * sw, int64_t(sx + 1) * dw) -
                             std::max(full_x * sw, int64_t(sx) * dw);
          r0 += uint32_t(wx) * in_row[0];
          r1 += uint32_t(wx) * in_row[1];
          r2 += uint32_t(wx) * in_row[2];
          r3 += uint32_t(wx) * in_row[3];
        }
        c0 += uint64_t(r0) * uint64_t(wy);
        c1 += uint64_t(r1) * uint64_t(wy);
        c2 += uint64_t(r2) * uint64_t(wy);
        c3 += uint64_t(r3) * uint64_t(wy);
      }
      uint8_t* out = out_row + size_t(dx) * 4u;
      out[0] = uint8_t((c0 + total / 2u) / total);
      out[1] = uint8_t((c1 + total / 2u) / total);
      out[2] = uint8_t((c2 + total / 2u) / total);
      out[3] = uint8_t((c3 + total / 2u) / total);
    }
  }
}

/** Area-averages a tightly packed straight-alpha RGBA image, weighting color by alpha so transparent pixels do not darken edges. */
inline void scaleStraightAlphaRgba(const uint8_t* src, int src_w, int src_h, uint8_t* dst, int dst_w, int dst_h) {
  if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return;
  RgbaScaleTable table;
  table.build(src_w, src_h, dst_w, dst_h);
  if (table.dst_width <= 0 || table.dst_height <= 0) return;
  for (int dy = 0; dy < dst_h; ++dy) {
    for (int dx = 0; dx < dst_w; ++dx) {
      uint32_t c0 = 0, c1 = 0, c2 = 0, alpha = 0, count = 0;
      for (int sy = table.y0[size_t(dy)]; sy < table.y1[size_t(dy)]; ++sy) {
        const uint8_t* in = src + (size_t(sy) * size_t(src_w) + size_t(table.x0[size_t(dx)])) * 4u;
        for (int sx = table.x0[size_t(dx)]; sx < table.x1[size_t(dx)]; ++sx, in += 4) {
          c0 += uint32_t(in[0]) * in[3];
          c1 += uint32_t(in[1]) * in[3];
          c2 += uint32_t(in[2]) * in[3];
          alpha += in[3];
          ++count;
        }
      }
      uint8_t* out = dst + (size_t(dy) * size_t(dst_w) + size_t(dx)) * 4u;
      out[0] = alpha ? uint8_t((c0 + alpha / 2u) / alpha) : 0;
      out[1] = alpha ? uint8_t((c1 + alpha / 2u) / alpha) : 0;
      out[2] = alpha ? uint8_t((c2 + alpha / 2u) / alpha) : 0;
      out[3] = uint8_t((alpha + count / 2u) / count);
    }
  }
}

/** Maps a source-space damage rectangle into an even-aligned destination rectangle covering all affected pixels. */
inline DamageRect mapDamageRect(const DamageRect& src_rect, int src_w, int src_h, int dst_w, int dst_h) {
  const int sx0 = std::clamp(src_rect.x, 0, src_w);
  const int sy0 = std::clamp(src_rect.y, 0, src_h);
  const int sx1 = std::clamp(src_rect.x + src_rect.width, sx0, src_w);
  const int sy1 = std::clamp(src_rect.y + src_rect.height, sy0, src_h);
  if (sx1 <= sx0 || sy1 <= sy0) return {0, 0, 0, 0};
  const int dx0 = std::max(0, (int(int64_t(sx0) * dst_w / src_w)) & ~1);
  const int dy0 = std::max(0, (int(int64_t(sy0) * dst_h / src_h)) & ~1);
  const int dx1 = std::min(dst_w, (int((int64_t(sx1) * dst_w + src_w - 1) / src_w) + 1) & ~1);
  const int dy1 = std::min(dst_h, (int((int64_t(sy1) * dst_h + src_h - 1) / src_h) + 1) & ~1);
  return {dx0, dy0, std::max(0, dx1 - dx0), std::max(0, dy1 - dy0)};
}

}  // namespace relay
