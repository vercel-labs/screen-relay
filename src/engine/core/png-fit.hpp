#pragma once

#include "capture-source.hpp"
#include "image-scale.hpp"
#include <zlib.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#if (defined(__aarch64__) && defined(__ARM_NEON)) || defined(__SSE2__)
#define RELAY_PNG_FILTER_VECTORS 1
#endif
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace relay {

/** Explicit outcome of fitting an RGB24 PNG screenshot into the wire size cap. */
enum class PngFitState : uint8_t {
  encoded_fast,
  encoded_compact,
  encoded_scaled,
  failed,
};

/** Result of encoding a frame into a valid PNG bounded by max_bytes. */
struct PngFitResult {
  PngFitState state = PngFitState::failed;
  int width = 0;
  int height = 0;
  std::vector<uint8_t> png;
  std::string error;

  bool ok() const { return state != PngFitState::failed; }
};

namespace png_detail {

/** PNG filter type bytes the encoder chooses between, one per row. */
enum class PngFilter : uint8_t { none = 0, sub = 1, up = 2, paeth = 4 };

/** Outcome of one PNG encode attempt. */
enum class PngEncodeOutcome : uint8_t { fit, oversized, failed };

inline constexpr int fast_zlib_level = Z_BEST_SPEED;

#if defined(RELAY_PNG_FILTER_VECTORS)
#if defined(__aarch64__) && defined(__ARM_NEON)
using FilterVector = uint8x16_t;

inline FilterVector loadBytes(const uint8_t* bytes) { return vld1q_u8(bytes); }
inline void storeBytes(uint8_t* bytes, FilterVector value) { vst1q_u8(bytes, value); }
inline FilterVector subtractBytes(FilterVector left, FilterVector right) { return vsubq_u8(left, right); }

/** Returns the magnitude of every byte read as a signed value. */
inline FilterVector absoluteBytes(FilterVector value) {
  return vreinterpretq_u8_s8(vabsq_s8(vreinterpretq_s8_u8(value)));
}

/** Sums absolute byte values, widening to 64 bits so any row width stays overflow-free. */
class AbsByteSum {
 public:
  void add(FilterVector absolute) {
    narrow_ = vpadalq_u8(narrow_, absolute);
    if (++pending_ == 64) fold();
  }
  uint64_t value() {
    fold();
    return vaddvq_u64(wide_);
  }

 private:
  void fold() {
    const uint32x4_t widened = vcombine_u32(vpaddl_u16(vget_low_u16(narrow_)), vpaddl_u16(vget_high_u16(narrow_)));
    wide_ = vaddq_u64(wide_, vpaddlq_u32(widened));
    narrow_ = vdupq_n_u16(0);
    pending_ = 0;
  }
  uint16x8_t narrow_ = vdupq_n_u16(0);
  uint64x2_t wide_ = vdupq_n_u64(0);
  int pending_ = 0;
};
#elif defined(__SSE2__)
using FilterVector = __m128i;

inline FilterVector loadBytes(const uint8_t* bytes) {
  return _mm_loadu_si128(reinterpret_cast<const __m128i*>(bytes));
}
inline void storeBytes(uint8_t* bytes, FilterVector value) {
  _mm_storeu_si128(reinterpret_cast<__m128i*>(bytes), value);
}
inline FilterVector subtractBytes(FilterVector left, FilterVector right) { return _mm_sub_epi8(left, right); }

/** Returns the magnitude of every byte read as a signed value. */
inline FilterVector absoluteBytes(FilterVector value) {
  const __m128i zero = _mm_setzero_si128();
  const __m128i negative = _mm_sub_epi8(zero, value);
  const __m128i mask = _mm_cmpgt_epi8(zero, value);
  return _mm_or_si128(_mm_and_si128(mask, negative), _mm_andnot_si128(mask, value));
}

/** Sums absolute byte values with one 64-bit sad per 16 bytes. */
class AbsByteSum {
 public:
  void add(FilterVector absolute) { total_ = _mm_add_epi64(total_, _mm_sad_epu8(absolute, _mm_setzero_si128())); }
  uint64_t value() const {
    uint64_t lanes[2];
    std::memcpy(lanes, &total_, sizeof(lanes));
    return lanes[0] + lanes[1];
  }

 private:
  __m128i total_ = _mm_setzero_si128();
};
#endif
#endif

/** Returns the PNG Paeth predictor for the left, above, and upper-left bytes. */
inline uint8_t paethPredictor(int a, int b, int c) {
  const int p = a + b - c;
  const int pa = std::abs(p - a);
  const int pb = std::abs(p - b);
  const int pc = std::abs(p - c);
  if (pa <= pb && pa <= pc) return uint8_t(a);
  return pb <= pc ? uint8_t(b) : uint8_t(c);
}

/** Copies one 4-byte-per-pixel row into tightly packed RGB24 bytes. */
inline void extractRgbRow(const uint8_t* src, int width, PixelFormat format, uint8_t* dst) {
#if defined(__aarch64__) && defined(__ARM_NEON)
  const int vector_end = width & ~15;
  int x = 0;
  if (format == PixelFormat::BGRA) {
    for (; x < vector_end; x += 16) {
      const uint8x16x4_t px = vld4q_u8(src + size_t(x) * 4u);
      uint8x16x3_t rgb;
      rgb.val[0] = px.val[2];
      rgb.val[1] = px.val[1];
      rgb.val[2] = px.val[0];
      vst3q_u8(dst + size_t(x) * 3u, rgb);
    }
  } else {
    for (; x < vector_end; x += 16) {
      const uint8x16x4_t px = vld4q_u8(src + size_t(x) * 4u);
      uint8x16x3_t rgb;
      rgb.val[0] = px.val[1];
      rgb.val[1] = px.val[2];
      rgb.val[2] = px.val[3];
      vst3q_u8(dst + size_t(x) * 3u, rgb);
    }
  }
  for (; x < width; ++x) {
    const uint8_t* pixel = src + size_t(x) * 4u;
    uint8_t* out = dst + size_t(x) * 3u;
    const bool bgra = format == PixelFormat::BGRA;
    out[0] = pixel[bgra ? 2 : 1];
    out[1] = pixel[bgra ? 1 : 2];
    out[2] = pixel[bgra ? 0 : 3];
  }
#else
  const bool bgra = format == PixelFormat::BGRA;
  const int r_off = bgra ? 2 : 1;
  const int g_off = bgra ? 1 : 2;
  const int b_off = bgra ? 0 : 3;
  for (int x = 0; x < width; ++x) {
    const uint8_t* pixel = src + size_t(x) * 4u;
    uint8_t* out = dst + size_t(x) * 3u;
    out[0] = pixel[r_off];
    out[1] = pixel[g_off];
    out[2] = pixel[b_off];
  }
#endif
}

/** Sums the magnitude of every byte of a row read as a signed value. */
inline uint64_t absSum(const uint8_t* values, size_t row) {
  size_t i = 0;
  uint64_t total = 0;
#if defined(RELAY_PNG_FILTER_VECTORS)
  AbsByteSum sum;
  for (; i + 16 <= row; i += 16) sum.add(absoluteBytes(loadBytes(values + i)));
  total = sum.value();
#endif
  for (; i < row; ++i) total += uint64_t(std::abs(int(int8_t(values[i]))));
  return total;
}

/** Writes the Sub-filtered row to dst and returns the magnitude sum of its bytes. */
inline uint64_t filterSubRow(const uint8_t* curr, size_t row, uint8_t* dst) {
  size_t i = 0;
  uint64_t total = 0;
  for (; i < row && i < 3; ++i) {
    const uint8_t value = curr[i];
    dst[i] = value;
    total += uint64_t(std::abs(int(int8_t(value))));
  }
#if defined(RELAY_PNG_FILTER_VECTORS)
  AbsByteSum sum;
  for (; i + 16 <= row; i += 16) {
    const FilterVector filtered = subtractBytes(loadBytes(curr + i), loadBytes(curr + i - 3));
    storeBytes(dst + i, filtered);
    sum.add(absoluteBytes(filtered));
  }
  total += sum.value();
#endif
  for (; i < row; ++i) {
    const uint8_t value = uint8_t(curr[i] - curr[i - 3]);
    dst[i] = value;
    total += uint64_t(std::abs(int(int8_t(value))));
  }
  return total;
}

/** Writes the Up-filtered row to dst and returns the magnitude sum of its bytes. */
inline uint64_t filterUpRow(const uint8_t* curr, const uint8_t* prev, size_t row, uint8_t* dst) {
  size_t i = 0;
  uint64_t total = 0;
#if defined(RELAY_PNG_FILTER_VECTORS)
  AbsByteSum sum;
  for (; i + 16 <= row; i += 16) {
    const FilterVector filtered = subtractBytes(loadBytes(curr + i), loadBytes(prev + i));
    storeBytes(dst + i, filtered);
    sum.add(absoluteBytes(filtered));
  }
  total = sum.value();
#endif
  for (; i < row; ++i) {
    const uint8_t value = uint8_t(curr[i] - prev[i]);
    dst[i] = value;
    total += uint64_t(std::abs(int(int8_t(value))));
  }
  return total;
}

/** Writes the Paeth-filtered row to dst and returns the magnitude sum of its bytes. */
inline uint64_t filterPaethRow(const uint8_t* curr, const uint8_t* prev, size_t row, uint8_t* dst) {
  uint64_t total = 0;
  for (size_t i = 0; i < row; ++i) {
    const uint8_t left = i >= 3 ? curr[i - 3] : 0;
    const uint8_t up_left = i >= 3 ? prev[i - 3] : 0;
    const uint8_t value = uint8_t((int(curr[i]) - int(paethPredictor(left, prev[i], up_left))) & 0xff);
    dst[i] = value;
    total += uint64_t(std::abs(int(int8_t(value))));
  }
  return total;
}

/** Per-row RGB and filter buffers reused so repeated encodes of one frame size allocate once. */
struct FilterWorkspace {
  std::vector<uint8_t> curr, prev, sub, up, paeth;

  void reset(size_t row, bool include_paeth) {
    curr.resize(row);
    prev.assign(row, 0);
    sub.resize(row);
    up.resize(row);
    if (include_paeth) paeth.resize(row);
  }
};

/** Extracts RGB24 rows from view and writes a filter byte plus filtered data for every row. */
inline void buildFilteredRgb(const FrameView& view, bool include_paeth, FilterWorkspace& work,
                             std::vector<uint8_t>& filtered) {
  const size_t row = size_t(view.width) * 3u;
  const size_t out_row = row + 1u;
  filtered.resize(size_t(view.height) * out_row);
  work.reset(row, include_paeth);
  for (int y = 0; y < view.height; ++y) {
    extractRgbRow(view.data + size_t(y) * size_t(view.stride), view.width, view.format, work.curr.data());
    const uint8_t* curr = work.curr.data();
    const uint8_t* prev = work.prev.data();
    PngFilter best = PngFilter::none;
    const uint8_t* best_bytes = curr;
    uint64_t best_sad = absSum(curr, row);
    uint64_t sad = filterSubRow(curr, row, work.sub.data());
    if (sad < best_sad) {
      best_sad = sad;
      best = PngFilter::sub;
      best_bytes = work.sub.data();
    }
    sad = filterUpRow(curr, prev, row, work.up.data());
    if (sad < best_sad) {
      best_sad = sad;
      best = PngFilter::up;
      best_bytes = work.up.data();
    }
    if (include_paeth) {
      sad = filterPaethRow(curr, prev, row, work.paeth.data());
      if (sad < best_sad) {
        best = PngFilter::paeth;
        best_bytes = work.paeth.data();
      }
    }
    uint8_t* out = filtered.data() + size_t(y) * out_row;
    out[0] = uint8_t(best);
    std::memcpy(out + 1, best_bytes, row);
    std::swap(work.curr, work.prev);
  }
}

/** Writes a big-endian 32-bit value. */
inline void write32(uint8_t* bytes, uint32_t value) {
  bytes[0] = uint8_t(value >> 24);
  bytes[1] = uint8_t(value >> 16);
  bytes[2] = uint8_t(value >> 8);
  bytes[3] = uint8_t(value);
}

/** Returns the PNG CRC-32 of a byte range of any size. */
inline uint32_t crcOf(const uint8_t* bytes, size_t size) {
  uLong crc = crc32(0, nullptr, 0);
  while (size) {
    const uInt chunk = uInt(std::min<size_t>(size, size_t(UINT_MAX)));
    crc = crc32(crc, bytes, chunk);
    bytes += chunk;
    size -= chunk;
  }
  return uint32_t(crc);
}

/**
 * Compresses filtered rows into a complete RGB24 PNG no larger than max_bytes, reusing out's capacity.
 * When measure_oversized is set the buffer holds the whole compressed stream and actual_bytes receives the
 * exact PNG size an oversized attempt would have produced.
 */
inline PngEncodeOutcome encodeFilteredPng(const std::vector<uint8_t>& filtered, int width, int height, int level,
                                          size_t max_bytes, std::vector<uint8_t>& out, std::string& error,
                                          bool measure_oversized = false, size_t* actual_bytes = nullptr) {
  constexpr size_t signature_size = 8;
  constexpr size_t ihdr_chunk = 25;
  constexpr size_t idat_header = 8;
  constexpr size_t crc_size = 4;
  constexpr size_t iend_chunk = 12;
  constexpr size_t overhead = signature_size + ihdr_chunk + idat_header + crc_size + iend_chunk;
  const size_t idat_data = signature_size + ihdr_chunk + idat_header;
  const size_t bound = size_t(compressBound(uLong(filtered.size())));
  const size_t capacity = measure_oversized ? bound : std::min<size_t>(bound, max_bytes - overhead + 1u);
  out.resize(idat_data + capacity + crc_size + iend_chunk);
  uint8_t* bytes = out.data();
  static const uint8_t signature[signature_size] = {137, 80, 78, 71, 13, 10, 26, 10};
  std::memcpy(bytes, signature, sizeof(signature));
  write32(bytes + 8, 13u);
  std::memcpy(bytes + 12, "IHDR", 4);
  write32(bytes + 16, uint32_t(width));
  write32(bytes + 20, uint32_t(height));
  bytes[24] = 8;
  bytes[25] = 2;
  bytes[26] = 0;
  bytes[27] = 0;
  bytes[28] = 0;
  write32(bytes + 29, crcOf(bytes + 12, 17));
  const size_t idat_length = signature_size + ihdr_chunk;
  std::memcpy(bytes + idat_length + 4, "IDAT", 4);
  uLongf compressed = uLongf(capacity);
  const int status = compress2(bytes + idat_data, &compressed, filtered.data(), uLong(filtered.size()), level);
  if (status != Z_OK) {
    if (status != Z_BUF_ERROR) {
      out.clear();
      error = "PNG encode failed";
      return PngEncodeOutcome::failed;
    }
    return PngEncodeOutcome::oversized;
  }
  const size_t total = idat_data + size_t(compressed) + crc_size + iend_chunk;
  if (actual_bytes) *actual_bytes = total;
  if (total > max_bytes) return PngEncodeOutcome::oversized;
  write32(bytes + idat_length, uint32_t(compressed));
  const size_t crc_pos = idat_data + size_t(compressed);
  write32(bytes + crc_pos, crcOf(bytes + idat_length + 4, 4u + size_t(compressed)));
  const size_t iend = crc_pos + crc_size;
  write32(bytes + iend, 0u);
  std::memcpy(bytes + iend + 4, "IEND", 4);
  write32(bytes + iend + 8, crcOf(bytes + iend + 4, 4));
  out.resize(total);
  return PngEncodeOutcome::fit;
}

}  // namespace png_detail

/** Encodes a BGRA/ARGB frame into a PNG <= max_bytes via fast filters, compact filters, then bounded downscale. */
inline PngFitResult encodeBoundedPng(const FrameView& view, size_t max_bytes = 8u * 1024u * 1024u) {
  PngFitResult result;
  if (!view.data || view.x != 0 || view.y != 0 || view.width <= 0 || view.height <= 0 ||
      (view.format != PixelFormat::BGRA && view.format != PixelFormat::ARGB) || max_bytes < 1024u ||
      view.stride < 0 || size_t(view.stride) < size_t(view.width) * 4u ||
      size_t(view.height) > SIZE_MAX / size_t(view.stride)) {
    result.error = "unsupported screenshot frame";
    return result;
  }

  png_detail::FilterWorkspace work;
  std::vector<uint8_t> filtered;
  std::string error;
  auto fitted = [&](PngFitState state, int fitted_width, int fitted_height) {
    result.state = state;
    result.width = fitted_width;
    result.height = fitted_height;
    return std::move(result);
  };

  png_detail::buildFilteredRgb(view, false, work, filtered);
  png_detail::PngEncodeOutcome outcome = png_detail::encodeFilteredPng(
      filtered, view.width, view.height, png_detail::fast_zlib_level, max_bytes, result.png, error);
  if (outcome == png_detail::PngEncodeOutcome::failed) {
    result.error = error;
    return result;
  }
  if (outcome == png_detail::PngEncodeOutcome::fit) {
    return fitted(PngFitState::encoded_fast, view.width, view.height);
  }

  png_detail::buildFilteredRgb(view, true, work, filtered);
  size_t estimate = filtered.size();
  for (const int level : {Z_DEFAULT_COMPRESSION, Z_BEST_COMPRESSION}) {
    const bool measure = level == Z_BEST_COMPRESSION;
    outcome = png_detail::encodeFilteredPng(filtered, view.width, view.height, level, max_bytes, result.png, error,
                                            measure, measure ? &estimate : nullptr);
    if (outcome == png_detail::PngEncodeOutcome::failed) {
      result.error = error;
      return result;
    }
    if (outcome == png_detail::PngEncodeOutcome::fit) {
      return fitted(PngFitState::encoded_compact, view.width, view.height);
    }
  }

  const int floor_w = view.width >= min_frame_width ? min_frame_width : 2;
  const int floor_h = view.height >= min_frame_height ? min_frame_height : 2;
  int cur_w = view.width;
  int cur_h = view.height;
  std::vector<uint8_t> scaled_rgba;
  for (int attempt = 0; attempt < 4; ++attempt) {
    const double ratio = std::clamp(std::sqrt(double(max_bytes) * 0.85 / double(estimate)), 0.35, 0.85);
    const int next_w = std::min(cur_w, std::max(floor_w, int(std::floor(double(cur_w) * ratio)) & ~1));
    const int next_h = std::min(cur_h, std::max(floor_h, int(std::floor(double(cur_h) * ratio)) & ~1));
    if (next_w == cur_w && next_h == cur_h) break;
    cur_w = next_w;
    cur_h = next_h;
    scaled_rgba.resize(size_t(cur_w) * size_t(cur_h) * 4u);
    scaleRgbaFrame(view.data, view.stride, view.width, view.height, scaled_rgba.data(), cur_w * 4, cur_w, cur_h);
    const FrameView scaled{scaled_rgba.data(), cur_w * 4, cur_w, cur_h, view.format};
    png_detail::buildFilteredRgb(scaled, false, work, filtered);
    const bool measure = attempt < 3;
    outcome = png_detail::encodeFilteredPng(filtered, cur_w, cur_h, Z_BEST_COMPRESSION, max_bytes, result.png, error,
                                            measure, measure ? &estimate : nullptr);
    if (outcome == png_detail::PngEncodeOutcome::failed) {
      result.error = error;
      return result;
    }
    if (outcome == png_detail::PngEncodeOutcome::fit) {
      return fitted(PngFitState::encoded_scaled, cur_w, cur_h);
    }
  }

  result.png.clear();
  result.error = max_bytes == 8u * 1024u * 1024u
      ? "PNG output exceeds 8 MiB"
      : "PNG output exceeds " + std::to_string(max_bytes) + " bytes";
  return result;
}

}  // namespace relay

#undef RELAY_PNG_FILTER_VECTORS
