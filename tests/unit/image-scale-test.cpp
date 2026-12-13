#include "core/image-scale.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

[[noreturn]] void fail(const char* format, ...) {
  std::fprintf(stderr, "image-scale-test failed: ");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fputc('\n', stderr);
  std::exit(1);
}

void require(bool condition, const char* format, ...) {
  if (condition) return;
  std::fprintf(stderr, "image-scale-test failed: ");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fputc('\n', stderr);
  std::exit(1);
}

void scalarScaleRgbaRect(const uint8_t* src, int src_stride, const relay::RgbaScaleTable& table,
                         uint8_t* dst, int dst_stride, const relay::DamageRect& rect) {
  const int dx0 = std::clamp(rect.x, 0, table.dst_width);
  const int dy0 = std::clamp(rect.y, 0, table.dst_height);
  const int dx1 = std::clamp(rect.x + rect.width, dx0, table.dst_width);
  const int dy1 = std::clamp(rect.y + rect.height, dy0, table.dst_height);
  for (int dy = dy0; dy < dy1; ++dy) {
    const int sy0 = table.y0[size_t(dy)];
    const int sy1 = table.y1[size_t(dy)];
    uint8_t* out_row = dst + size_t(dy) * size_t(dst_stride);
    for (int dx = dx0; dx < dx1; ++dx) {
      const int sx0 = table.x0[size_t(dx)];
      const int sx1 = table.x1[size_t(dx)];
      uint64_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;
      uint64_t count = 0;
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
      if (!count) continue;
      const uint64_t half = count / 2u;
      uint8_t* out = out_row + size_t(dx) * 4u;
      out[0] = uint8_t((c0 + half) / count);
      out[1] = uint8_t((c1 + half) / count);
      out[2] = uint8_t((c2 + half) / count);
      out[3] = uint8_t((c3 + half) / count);
    }
  }
}

void scalarStraightAlphaRgba(const uint8_t* src, int src_w, int src_h, uint8_t* dst, int dst_w, int dst_h) {
  relay::RgbaScaleTable table;
  table.build(src_w, src_h, dst_w, dst_h);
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

enum class Pattern { bgra, argb, black, white, checker, noise };

uint32_t nextRandom(uint32_t state) {
  state ^= state << 13;
  state ^= state >> 17;
  state ^= state << 5;
  return state;
}

struct Scale {
  int src_width;
  int src_height;
  int dst_width;
  int dst_height;
};

struct SourceFrame {
  std::vector<uint8_t> pixels;
  int stride = 0;
};

SourceFrame makeSource(const Scale& scale, Pattern pattern, int stride_pad) {
  SourceFrame frame;
  frame.stride = scale.src_width * 4 + stride_pad * 4;
  frame.pixels.assign(size_t(frame.stride) * size_t(scale.src_height) + 96, 0x5A);
  uint32_t state = 0x9E3779B9u ^ uint32_t(scale.src_width) ^ (uint32_t(scale.src_height) << 8);
  for (int y = 0; y < scale.src_height; ++y) {
    for (int x = 0; x < scale.src_width; ++x) {
      uint8_t* pixel = frame.pixels.data() + size_t(y) * size_t(frame.stride) + size_t(x) * 4u;
      state = nextRandom(state);
      switch (pattern) {
        case Pattern::bgra:
          pixel[0] = uint8_t(x * 3 + y * 5);
          pixel[1] = uint8_t(x * 7 + y * 11);
          pixel[2] = uint8_t(x ^ y);
          pixel[3] = uint8_t(255 - (x & 3));
          break;
        case Pattern::argb:
          pixel[0] = uint8_t(255 - (y & 7));
          pixel[1] = uint8_t(x * 13 + y * 2);
          pixel[2] = uint8_t(x * 29 + y * 17);
          pixel[3] = uint8_t(x * 11 + y * 23);
          break;
        case Pattern::black:
          pixel[0] = pixel[1] = pixel[2] = pixel[3] = 0;
          break;
        case Pattern::white:
          pixel[0] = pixel[1] = pixel[2] = pixel[3] = 0xFF;
          break;
        case Pattern::checker:
          pixel[0] = pixel[1] = pixel[2] = pixel[3] = uint8_t(((x ^ y) & 1) ? 0xFF : 0x00);
          break;
        case Pattern::noise:
          pixel[0] = uint8_t(state);
          pixel[1] = uint8_t(state >> 8);
          pixel[2] = uint8_t(state >> 16);
          pixel[3] = uint8_t(state >> 24);
          break;
      }
    }
  }
  return frame;
}

void checkParity(const Scale& scale, const SourceFrame& source, relay::DamageRect rect, const char* label,
                 std::vector<uint8_t>& want, std::vector<uint8_t>& got) {
  const int dst_stride = scale.dst_width * 4;
  const size_t dst_bytes = want.size();
  std::fill(want.begin(), want.end(), uint8_t(0xC3));
  std::fill(got.begin(), got.end(), uint8_t(0xC3));
  relay::RgbaScaleTable table;
  table.build(scale.src_width, scale.src_height, scale.dst_width, scale.dst_height);
  scalarScaleRgbaRect(source.pixels.data(), source.stride, table, want.data(), dst_stride, rect);
  relay::scaleRgbaRect(source.pixels.data(), source.stride, table, got.data(), dst_stride, rect);
  for (size_t i = 0; i < dst_bytes; ++i) {
    if (want[i] != got[i]) {
      fail("%s at byte %zu (scalar %u, vector %u) src=%dx%d dst=%dx%d rect=%d,%d,%d,%d", label, i, unsigned(want[i]),
           unsigned(got[i]), scale.src_width, scale.src_height, scale.dst_width, scale.dst_height, rect.x, rect.y,
           rect.width, rect.height);
    }
  }
  const int dx0 = std::clamp(rect.x, 0, scale.dst_width);
  const int dy0 = std::clamp(rect.y, 0, scale.dst_height);
  const int dx1 = std::clamp(rect.x + rect.width, dx0, scale.dst_width);
  const int dy1 = std::clamp(rect.y + rect.height, dy0, scale.dst_height);
  for (int dy = 0; dy < scale.dst_height; ++dy) {
    const uint8_t* row = got.data() + size_t(dy) * size_t(dst_stride);
    const int left = dy >= dy0 && dy < dy1 ? dx0 * 4 : dst_stride;
    const int right = dy >= dy0 && dy < dy1 ? dx1 * 4 : dst_stride;
    for (int i = 0; i < dst_stride; ++i) {
      if (i >= left && i < right) continue;
      if (row[i] != 0xC3) {
        fail("%s wrote outside the damage rect at dst %d,%d (src=%dx%d dst=%dx%d rect=%d,%d,%d,%d)", label, i / 4, dy,
             scale.src_width, scale.src_height, scale.dst_width, scale.dst_height, rect.x, rect.y, rect.width,
             rect.height);
      }
    }
  }
  for (size_t i = size_t(dst_stride) * size_t(scale.dst_height); i < dst_bytes; ++i) {
    if (got[i] != 0xC3) fail("%s wrote past the end of the destination frame", label);
  }
}

void checkDamageMapping(const Scale& scale, relay::DamageRect rect) {
  const relay::DamageRect mapped = relay::mapDamageRect(rect, scale.src_width, scale.src_height, scale.dst_width,
                                                        scale.dst_height);
  const int sx0 = std::clamp(rect.x, 0, scale.src_width);
  const int sy0 = std::clamp(rect.y, 0, scale.src_height);
  const int sx1 = std::clamp(rect.x + rect.width, sx0, scale.src_width);
  const int sy1 = std::clamp(rect.y + rect.height, sy0, scale.src_height);
  if (sx1 <= sx0 || sy1 <= sy0) {
    require(mapped.width <= 0 || mapped.height <= 0, "empty source rect maps to an empty rect");
    return;
  }
  require(mapped.x >= 0 && mapped.y >= 0 && mapped.width > 0 && mapped.height > 0,
          "non-empty source rect must map to a non-empty rect (%dx%d -> %dx%d)", scale.src_width, scale.src_height,
          scale.dst_width, scale.dst_height);
  require(mapped.x % 2 == 0 && mapped.y % 2 == 0, "mapped origin must be even-aligned");
  require(mapped.width % 2 == 0 || mapped.x + mapped.width == scale.dst_width,
          "mapped width must be even unless it clamps at the destination edge");
  require(mapped.height % 2 == 0 || mapped.y + mapped.height == scale.dst_height,
          "mapped height must be even unless it clamps at the destination edge");
  require(mapped.x + mapped.width <= scale.dst_width && mapped.y + mapped.height <= scale.dst_height,
          "mapped rect must stay inside the destination");
  relay::RgbaScaleTable table;
  table.build(scale.src_width, scale.src_height, scale.dst_width, scale.dst_height);
  for (int dy = 0; dy < scale.dst_height; ++dy) {
    if (table.y1[size_t(dy)] <= sy0 || table.y0[size_t(dy)] >= sy1) continue;
    for (int dx = 0; dx < scale.dst_width; ++dx) {
      if (table.x1[size_t(dx)] <= sx0 || table.x0[size_t(dx)] >= sx1) continue;
      require(dx >= mapped.x && dx < mapped.x + mapped.width && dy >= mapped.y && dy < mapped.y + mapped.height,
              "mapped rect must cover destination pixel %d,%d", dx, dy);
    }
  }
}

}

int main() {
  const Scale scales[] = {
      {1920, 1080, 1920, 1080},
      {1080, 1080, 960, 960},
      {1920, 1080, 960, 540},
      {3840, 2160, 1920, 1080},
      {5120, 2880, 2560, 1440},
      {3840, 2160, 2944, 1656},
      {3840, 2160, 3072, 1728},
      {6016, 3384, 4096, 2304},
      {1920, 1080, 1280, 720},
      {2560, 1440, 1920, 1080},
      {3840, 2160, 384, 216},
      {600, 400, 100, 60},
      {1280, 720, 1920, 1080},
      {640, 480, 641, 481},
      {2560, 1440, 1080, 608},
      {17, 13, 5, 3},
  };
  for (const auto& scale : scales) {
    relay::RgbaScaleTable table;
    table.build(scale.src_width, scale.src_height, scale.dst_width, scale.dst_height);
    if (scale.src_width == scale.dst_width && scale.src_height == scale.dst_height) {
      require(table.mode == relay::RgbaScaleTable::Mode::identity, "identity mode expected for %dx%d",
              scale.src_width, scale.src_height);
    } else if (scale.src_width == scale.dst_width * 2 && scale.src_height == scale.dst_height * 2) {
      require(table.mode == relay::RgbaScaleTable::Mode::box2x2, "2x2 mode expected for %dx%d", scale.src_width,
              scale.src_height);
    } else {
      require(table.mode == relay::RgbaScaleTable::Mode::general, "general mode expected for %dx%d",
              scale.src_width, scale.src_height);
      require(table.small == (table.max_count <= relay::RgbaScaleTable::small_count_limit),
              "small flag must follow the pixel count limit");
    }

    const bool heavy = int64_t(scale.src_width) * scale.src_height > 3000000;
    const Pattern heavy_patterns[] = {Pattern::noise};
    const Pattern light_patterns[] = {Pattern::bgra, Pattern::argb, Pattern::black, Pattern::white, Pattern::checker,
                                      Pattern::noise};
    const Pattern* patterns = heavy ? heavy_patterns : light_patterns;
    const int pattern_count = heavy ? 1 : 6;
    const int widths[] = {0, 3};
    std::vector<uint8_t> want(size_t(scale.dst_width) * 4u * size_t(scale.dst_height) + 96, 0xC3);
    std::vector<uint8_t> got(want.size(), 0xC3);
    for (int p = 0; p < pattern_count; ++p) {
      for (int pad : widths) {
        const SourceFrame source = makeSource(scale, patterns[p], pad);
        checkParity(scale, source, {0, 0, scale.dst_width, scale.dst_height}, "full frame", want, got);
        const bool rect_matrix = heavy || patterns[p] == Pattern::checker || patterns[p] == Pattern::noise;
        if (!rect_matrix) continue;
        checkParity(scale, source, {-7, -5, 40, 37}, "rect clipped at the origin", want, got);
        if (!heavy) {
          checkParity(scale, source, {1, 1, scale.dst_width - 1, scale.dst_height - 1}, "unaligned interior rect",
                      want, got);
        }
        checkParity(scale, source, {scale.dst_width - 5, scale.dst_height - 3, 400, 400},
                    "rect clipped at the far edge", want, got);
        checkParity(scale, source,
                    {scale.dst_width / 3, scale.dst_height / 4, scale.dst_width / 5, scale.dst_height / 6},
                    "random interior rect", want, got);
        checkParity(scale, source, {7, 11, 1, 1}, "single pixel rect", want, got);
        if (!heavy) {
          checkParity(scale, source, {-900, -900, 10, 10}, "rect entirely outside", want, got);
          checkParity(scale, source, {scale.dst_width, 0, 8, 8}, "rect past the right edge", want, got);
          checkParity(scale, source, {3, 5, 0, 9}, "zero-width rect", want, got);
          checkParity(scale, source, {3, 5, -4, -9}, "negative-size rect", want, got);
          checkParity(scale, source, {2, 3, scale.dst_width, scale.dst_height}, "oversized rect", want, got);
        }
      }
    }
    checkDamageMapping(scale, {0, 0, scale.dst_width, scale.dst_height});
    checkDamageMapping(scale, {scale.src_width / 3, scale.src_height / 5, scale.src_width / 4, scale.src_height / 7});
    checkDamageMapping(scale, {-9, -9, 11, 11});
    checkDamageMapping(scale, {scale.src_width - 2, scale.src_height - 2, 50, 50});
    checkDamageMapping(scale, {4, 4, 0, 0});
    checkDamageMapping(scale, {1, 1, 1, 1});
  }

  for (int size = 2; size <= 34; ++size) {
    const Pattern patterns[] = {Pattern::noise, Pattern::bgra};
    for (Pattern pattern : patterns) {
      const Scale squares[] = {
          {size * 2, size * 2, size, size},
          {size * 2 + 1, size * 2 + 3, size, size + 1},
          {size * 3 + 1, size * 2 + 1, size, size},
          {size, size + 1, size * 2 + 1, size * 2 + 3},
          {size * 2, size, size, size},
          {size, size * 2, size, size},
      };
      for (int i = 0; i < 6; ++i) {
        const SourceFrame source = makeSource(squares[i], pattern, i);
        std::vector<uint8_t> want(size_t(squares[i].dst_width) * 4u * size_t(squares[i].dst_height) + 96, 0xC3);
        std::vector<uint8_t> got(want.size(), 0xC3);
        checkParity(squares[i], source, {0, 0, squares[i].dst_width, squares[i].dst_height}, "tiny full frame", want,
                    got);
        checkParity(squares[i], source, {1, 1, squares[i].dst_width, squares[i].dst_height}, "tiny clipped frame",
                    want, got);
      }
      checkDamageMapping(squares[2], {1, 1, size, size});
    }
  }

  {
    relay::RgbaScaleTable table;
    table.build(0, 1, 1, 1);
    uint8_t pixels[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    relay::scaleRgbaRect(pixels, 4, table, pixels + 4, 4, {0, 0, 1, 1});
    require(pixels[4] == 0x55 && pixels[5] == 0x66 && pixels[6] == 0x77 && pixels[7] == 0x88,
            "a zero-width source must leave the destination untouched");
    relay::scaleRgbaFrame(pixels, 4, 0, 1, pixels + 4, 4, 1, 1);
    require(pixels[4] == 0x55 && pixels[7] == 0x88, "a zero-width frame must leave the destination untouched");
    table.build(1, 1, 0, 0);
    relay::scaleRgbaRect(pixels, 4, table, pixels + 4, 4, {0, 0, 1, 1});
    require(pixels[4] == 0x55 && pixels[7] == 0x88, "a zero-width destination must leave the destination untouched");
    table.build(-4, 8, 2, 2);
    relay::scaleRgbaRect(pixels, 4, table, pixels + 4, 4, {0, 0, 1, 1});
    require(pixels[4] == 0x55 && pixels[7] == 0x88, "a negative source must leave the destination untouched");
    table.build(4, 4, 2, 2);
    require(table.mode == relay::RgbaScaleTable::Mode::box2x2 && table.dst_width == 2,
            "a valid build must still work after an invalid one");
    table.build(4, 4, 2, 0);
    relay::scaleRgbaRect(pixels, 4, table, pixels + 4, 4, {0, 0, 1, 1});
    require(pixels[4] == 0x55 && pixels[7] == 0x88, "a zero-width rebuild must leave the destination untouched");
    require(table.dst_width == 0 && table.x0.empty(), "an invalid build must clear a previously built table");
    uint8_t alpha_pixels[8] = {0x01, 0x02, 0x03, 0x04, 0xA1, 0xA2, 0xA3, 0xA4};
    relay::scaleStraightAlphaRgba(alpha_pixels, 0, 1, alpha_pixels + 4, 1, 1);
    require(alpha_pixels[4] == 0xA1 && alpha_pixels[7] == 0xA4,
            "a zero-width straight-alpha source must leave the destination untouched");
    relay::scaleStraightAlphaRgba(alpha_pixels, 2, 2, alpha_pixels + 4, 0, 0);
    require(alpha_pixels[4] == 0xA1 && alpha_pixels[7] == 0xA4,
            "a zero-sized straight-alpha destination must leave the destination untouched");
    relay::RgbaScaleTable wide;
    wide.build(46341, 46341, 1, 1);
    require(wide.max_count == 46341LL * 46341LL && !wide.small,
            "a span product past the int range must not overflow the pixel count");
  }

  {
    const Scale scale{64, 48, 64, 48};
    const SourceFrame source = makeSource(scale, Pattern::noise, 0);
    const int stride = source.stride;
    std::vector<uint8_t> inplace = source.pixels;
    relay::RgbaScaleTable table;
    table.build(scale.src_width, scale.src_height, scale.dst_width, scale.dst_height);
    relay::scaleRgbaRect(inplace.data(), stride, table, inplace.data(), stride,
                         {0, 0, scale.dst_width, scale.dst_height});
    require(std::memcmp(inplace.data(), source.pixels.data(), inplace.size()) == 0,
            "an in-place identity scale must leave the frame unchanged");
    std::vector<uint8_t> shifted = source.pixels;
    relay::scaleRgbaRect(shifted.data(), stride, table, shifted.data() + 4, stride,
                         {0, 0, scale.dst_width - 1, scale.dst_height});
    for (int row = 0; row < scale.dst_height; ++row) {
      const uint8_t* before = source.pixels.data() + size_t(row) * size_t(stride);
      const uint8_t* after = shifted.data() + size_t(row) * size_t(stride) + 4;
      require(std::memcmp(after, before, size_t(scale.dst_width - 1) * 4u) == 0,
              "an overlapping identity scale must copy as if through a temporary");
    }
    std::vector<uint8_t> vertical(size_t(stride) * size_t(scale.dst_height + 1), 0);
    std::memcpy(vertical.data(), source.pixels.data(), source.pixels.size());
    const std::vector<uint8_t> vertical_before = vertical;
    relay::scaleRgbaRect(vertical.data(), stride, table, vertical.data() + stride, stride,
                         {0, 0, scale.dst_width, scale.dst_height});
    for (int row = 1; row <= scale.dst_height; ++row) {
      const uint8_t* want_row = vertical_before.data() + size_t(row - 1) * size_t(stride);
      const uint8_t* got_row = vertical.data() + size_t(row) * size_t(stride);
      require(std::memcmp(got_row, want_row, size_t(scale.dst_width) * 4u) == 0,
              "a vertically overlapping identity scale must copy rows bottom-up");
    }
    require(std::memcmp(vertical.data(), vertical_before.data(), size_t(scale.dst_width) * 4u) == 0,
            "a vertically overlapping identity scale must leave the first row alone");
    relay::RgbaScaleTable narrow;
    narrow.build(1, 3, 1, 3);
    std::vector<uint8_t> unequal(28, 0);
    for (int i = 0; i < 7; ++i) {
      unequal[size_t(i) * 4u + 0] = uint8_t(i * 10 + 1);
      unequal[size_t(i) * 4u + 1] = uint8_t(i * 10 + 2);
      unequal[size_t(i) * 4u + 2] = uint8_t(i * 10 + 3);
      unequal[size_t(i) * 4u + 3] = uint8_t(i * 10 + 4);
    }
    const std::vector<uint8_t> unequal_before = unequal;
    relay::scaleRgbaRect(unequal.data(), 12, narrow, unequal.data() + 4, 4, {0, 0, 1, 3});
    for (int row = 0; row < 3; ++row) {
      const uint8_t* want_px = unequal_before.data() + size_t(row) * 12u;
      const uint8_t* got_px = unequal.data() + 4u + size_t(row) * 4u;
      require(std::memcmp(got_px, want_px, 4u) == 0,
              "an overlapping identity scale with unequal strides must preserve all source rows");
    }
  }

  {
    const int side = 4106;
    relay::RgbaScaleTable table;
    table.build(side, side, 1, 1);
    require(table.mode == relay::RgbaScaleTable::Mode::general && table.max_count > 16843009,
            "the extreme downscale must use the wide accumulator path");
    std::vector<uint8_t> white(size_t(side) * size_t(side) * 4u, 0xFF);
    uint8_t got[4] = {0, 0, 0, 0};
    relay::scaleRgbaRect(white.data(), side * 4, table, got, 4, {0, 0, 1, 1});
    require(got[0] == 255 && got[1] == 255 && got[2] == 255 && got[3] == 255,
            "an all-white extreme downscale must not wrap the channel sum (%u %u %u %u)", unsigned(got[0]),
            unsigned(got[1]), unsigned(got[2]), unsigned(got[3]));
    const int wide = 16900000;
    relay::RgbaScaleTable strip;
    strip.build(wide, 1, 1, 1);
    require(strip.max_count > 16843009, "the wide strip must use the wide accumulator path");
    std::vector<uint8_t> white_row(size_t(wide) * 4u, 0xFF);
    uint8_t strip_pixel[4] = {0, 0, 0, 0};
    relay::scaleRgbaRect(white_row.data(), wide * 4, strip, strip_pixel, 4, {0, 0, 1, 1});
    require(strip_pixel[0] == 255 && strip_pixel[3] == 255,
            "a 16.9M pixel wide all-white strip must not wrap the horizontal sum");
  }

  {
    const Scale cache_scales[] = {
        {3840, 2160, 1920, 1080},
        {3840, 2160, 2944, 1656},
        {600, 400, 100, 60},
    };
    for (size_t s = 0; s < 3; ++s) {
      const Scale& scale = cache_scales[s];
      const SourceFrame source = makeSource(scale, Pattern::noise, int(s) * 2);
      relay::RgbaScaleTable table;
      table.build(scale.src_width, scale.src_height, scale.dst_width, scale.dst_height);
      if (s == 1) require(table.small, "3840x2160 -> 2944x1656 must use the 16-bit row cache");
      if (s == 2) require(!table.small, "600x400 -> 100x60 must use the 32-bit row cache");
      const int dst_stride = scale.dst_width * 4;
      const size_t dst_bytes = size_t(dst_stride) * size_t(scale.dst_height);
      std::vector<uint8_t> want(dst_bytes, 0);
      std::vector<uint8_t> got(dst_bytes, 0);
      const relay::DamageRect rects[] = {
          {0, 0, scale.dst_width / 4 + 1, scale.dst_height / 4 + 1},
          {scale.dst_width / 3, scale.dst_height / 3, scale.dst_width / 5 + 3, scale.dst_height / 5 + 3},
          {scale.dst_width - 3, scale.dst_height - 2, 5, 6},
      };
      for (const auto& rect : rects) {
        scalarScaleRgbaRect(source.pixels.data(), source.stride, table, want.data(), dst_stride, rect);
        relay::scaleRgbaRect(source.pixels.data(), source.stride, table, got.data(), dst_stride, rect);
      }
      require(std::memcmp(want.data(), got.data(), dst_bytes) == 0,
              "sequential damage rects match the scalar path for %dx%d -> %dx%d", scale.src_width, scale.src_height,
              scale.dst_width, scale.dst_height);
      relay::scaleRgbaFrame(source.pixels.data(), source.stride, scale.src_width, scale.src_height, got.data(),
                            dst_stride, scale.dst_width, scale.dst_height);
      scalarScaleRgbaRect(source.pixels.data(), source.stride, table, want.data(), dst_stride,
                          {0, 0, scale.dst_width, scale.dst_height});
      require(std::memcmp(want.data(), got.data(), dst_bytes) == 0,
              "frame helper matches the scalar full frame for %dx%d -> %dx%d", scale.src_width, scale.src_height,
              scale.dst_width, scale.dst_height);
      const relay::DamageRect thread_rect{scale.dst_width / 5, scale.dst_height / 6, scale.dst_width / 4 + 1,
                                          scale.dst_height / 4 + 1};
      std::fill(want.begin(), want.end(), uint8_t(0));
      scalarScaleRgbaRect(source.pixels.data(), source.stride, table, want.data(), dst_stride, thread_rect);
      std::vector<std::vector<uint8_t>> parallel(4, std::vector<uint8_t>(dst_bytes, 0));
      std::vector<std::thread> workers;
      for (size_t i = 0; i < parallel.size(); ++i) {
        workers.emplace_back([&, i] {
          relay::scaleRgbaRect(source.pixels.data(), source.stride, table, parallel[i].data(), dst_stride, thread_rect);
        });
      }
      for (auto& worker : workers) worker.join();
      for (const auto& frame : parallel) {
        require(std::memcmp(frame.data(), want.data(), dst_bytes) == 0,
                "concurrent scalers share no state for %dx%d -> %dx%d", scale.src_width, scale.src_height,
                scale.dst_width, scale.dst_height);
      }
    }
  }

  {
    const size_t dst_bytes = size_t(320) * 4u * size_t(240);
    std::vector<uint8_t> alpha_src(size_t(640) * size_t(480) * 4u);
    uint32_t state = 0x2545F491u;
    for (size_t i = 0; i < alpha_src.size(); ++i) {
      state = nextRandom(state);
      alpha_src[i] = uint8_t(state >> 24);
    }
    std::vector<uint8_t> alpha_want(dst_bytes, 0);
    std::vector<uint8_t> alpha_got(dst_bytes, 0);
    scalarStraightAlphaRgba(alpha_src.data(), 640, 480, alpha_want.data(), 320, 240);
    relay::scaleStraightAlphaRgba(alpha_src.data(), 640, 480, alpha_got.data(), 320, 240);
    require(std::memcmp(alpha_want.data(), alpha_got.data(), dst_bytes) == 0, "straight-alpha scaling is unchanged");
  }

  std::puts("image scale checks passed");
  return 0;
}
