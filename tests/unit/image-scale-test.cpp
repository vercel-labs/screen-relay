#include "core/image-scale.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

void require(bool condition, const char* format, ...) {
  if (condition) return;
  va_list args;
  va_start(args, format);
  std::fprintf(stderr, "image-scale-test failed: ");
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fputc('\n', stderr);
  std::exit(1);
}

void scalarScale(const uint8_t* src, int src_stride, const relay::RgbaScaleTable& table, uint8_t* dst, int dst_stride,
                 relay::DamageRect rect) {
  const int dx0 = std::clamp(rect.x, 0, table.dst_width), dy0 = std::clamp(rect.y, 0, table.dst_height);
  const int dx1 = std::clamp(rect.x + rect.width, dx0, table.dst_width);
  const int dy1 = std::clamp(rect.y + rect.height, dy0, table.dst_height);
  for (int dy = dy0; dy < dy1; ++dy) {
    for (int dx = dx0; dx < dx1; ++dx) {
      uint64_t sum[4] = {0, 0, 0, 0}, count = 0;
      for (int sy = table.y0[size_t(dy)]; sy < table.y1[size_t(dy)]; ++sy) {
        const uint8_t* in = src + size_t(sy) * size_t(src_stride) + size_t(table.x0[size_t(dx)]) * 4u;
        for (int sx = table.x0[size_t(dx)]; sx < table.x1[size_t(dx)]; ++sx, in += 4, ++count) {
          sum[0] += in[0];
          sum[1] += in[1];
          sum[2] += in[2];
          sum[3] += in[3];
        }
      }
      uint8_t* out = dst + size_t(dy) * size_t(dst_stride) + size_t(dx) * 4u;
      for (int c = 0; c < 4; ++c) out[c] = uint8_t((sum[c] + count / 2u) / count);
    }
  }
}

enum class Pattern { noise, checker };
uint32_t nextRandom(uint32_t state) {
  state ^= state << 13;
  state ^= state >> 17;
  return state ^ (state << 5);
}
struct Scale { int src_width, src_height, dst_width, dst_height; };
struct SourceFrame { std::vector<uint8_t> pixels; int stride = 0; };

relay::RgbaScaleTable buildTable(const Scale& scale) {
  relay::RgbaScaleTable table;
  table.build(scale.src_width, scale.src_height, scale.dst_width, scale.dst_height);
  return table;
}
uint32_t patternWord(Pattern pattern, int x, int y, uint32_t state) {
  switch (pattern) {
    case Pattern::noise:
      return state;
    case Pattern::checker:
      return ((x ^ y) & 1) ? 0xFFFFFFFFu : 0u;
  }
  return 0;
}

SourceFrame makeSource(const Scale& scale, Pattern pattern, int stride_pad) {
  SourceFrame frame;
  frame.stride = scale.src_width * 4 + stride_pad * 4;
  frame.pixels.assign(size_t(frame.stride) * size_t(scale.src_height) + 96, 0x5A);
  uint32_t state = 0x9E3779B9u ^ uint32_t(scale.src_width) ^ (uint32_t(scale.src_height) << 8);
  for (int y = 0; y < scale.src_height; ++y) {
    for (int x = 0; x < scale.src_width; ++x) {
      state = nextRandom(state);
      const uint32_t word = patternWord(pattern, x, y, state);
      std::memcpy(frame.pixels.data() + size_t(y) * size_t(frame.stride) + size_t(x) * 4u, &word, 4u);
    }
  }
  return frame;
}

void checkParity(const Scale& scale, const SourceFrame& source, relay::DamageRect rect, std::vector<uint8_t>& want,
                 std::vector<uint8_t>& got) {
  const relay::RgbaScaleTable table = buildTable(scale);
  std::fill(want.begin(), want.end(), uint8_t(0xC3));
  std::fill(got.begin(), got.end(), uint8_t(0xC3));
  scalarScale(source.pixels.data(), source.stride, table, want.data(), scale.dst_width * 4, rect);
  relay::scaleRgbaRect(source.pixels.data(), source.stride, table, got.data(), scale.dst_width * 4, rect);
  for (size_t i = 0; i < want.size(); ++i) {
    require(want[i] == got[i], "byte %zu differs (scalar %u, vector %u) src=%dx%d+%d dst=%dx%d rect=%d,%d,%d,%d", i,
            unsigned(want[i]), unsigned(got[i]), scale.src_width, scale.src_height, source.stride, scale.dst_width,
            scale.dst_height, rect.x, rect.y, rect.width, rect.height);
  }
}

}

int main() {
  const Scale scales[] = {
      {1920, 1080, 1920, 1080}, {1080, 1080, 960, 960},    {1920, 1080, 960, 540},   {3840, 2160, 1920, 1080},
      {5120, 2880, 2560, 1440}, {3840, 2160, 2944, 1656},  {3840, 2160, 3072, 1728}, {6016, 3384, 4096, 2304},
      {1920, 1080, 1280, 720},  {2560, 1440, 1920, 1080},  {3840, 2160, 384, 216},   {600, 400, 100, 60},
      {1280, 720, 1920, 1080},  {640, 480, 641, 481},      {2560, 1440, 1080, 608},  {17, 13, 5, 3},
  };
  for (const Scale& scale : scales) {
    using Mode = relay::RgbaScaleTable::Mode;
    const relay::RgbaScaleTable table = buildTable(scale);
    const bool identity = scale.src_width == scale.dst_width && scale.src_height == scale.dst_height;
    const bool box = scale.src_width == scale.dst_width * 2 && scale.src_height == scale.dst_height * 2;
    const Mode mode = identity ? Mode::identity : box ? Mode::box2x2 : Mode::general;
    require(table.mode == mode && (mode != Mode::general ||
                                   table.small == (table.max_count <= relay::RgbaScaleTable::small_count_limit)),
            "mode or small flag mismatch for %dx%d -> %dx%d", scale.src_width, scale.src_height, scale.dst_width,
            scale.dst_height);

    const bool heavy = int64_t(scale.src_width) * scale.src_height > 3000000;
    const Pattern patterns[] = {Pattern::noise, Pattern::checker};
    const relay::DamageRect rects[] = {
        {-7, -5, 40, 37}, {scale.dst_width - 5, scale.dst_height - 3, 400, 400},
        {scale.dst_width / 3, scale.dst_height / 4, scale.dst_width / 5, scale.dst_height / 6},
        {7, 11, 1, 1}, {1, 1, scale.dst_width - 1, scale.dst_height - 1},
        {-900, -900, 10, 10},
    };
    std::vector<uint8_t> want(size_t(scale.dst_width) * 4u * size_t(scale.dst_height) + 96, 0xC3);
    std::vector<uint8_t> got(want.size(), 0xC3);
    for (int p = 0; p < (heavy ? 1 : 2); ++p) {
      for (int pad : {0, 3}) {
        const SourceFrame source = makeSource(scale, patterns[p], pad);
        checkParity(scale, source, {0, 0, scale.dst_width, scale.dst_height}, want, got);
        for (int i = 0; i < (heavy ? 4 : 6); ++i) checkParity(scale, source, rects[i], want, got);
      }
    }
  }

  std::vector<uint8_t> tiny_want(size_t(69) * 4u * size_t(71) + 96, 0xC3), tiny_got(tiny_want.size(), 0xC3);
  for (int size = 2; size <= 34; ++size) {
    const Scale squares[] = {
        {size * 2, size * 2, size, size},         {size * 2 + 1, size * 2 + 3, size, size + 1},
        {size * 3 + 1, size * 2 + 1, size, size}, {size, size + 1, size * 2 + 1, size * 2 + 3},
        {size * 2, size, size, size},             {size, size * 2, size, size},
    };
    for (size_t i = 0; i < 6; ++i) {
      const SourceFrame source = makeSource(squares[i], Pattern::noise, int(i));
      checkParity(squares[i], source, {0, 0, squares[i].dst_width, squares[i].dst_height}, tiny_want, tiny_got);
      checkParity(squares[i], source, {1, 1, squares[i].dst_width, squares[i].dst_height}, tiny_want, tiny_got);
    }
  }
  {
    relay::RgbaScaleTable table;
    uint8_t pixels[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    const int invalid[][4] = {{0, 1, 1, 1}, {1, 1, 0, 0}, {-4, 8, 2, 2}, {4, 4, 2, 0}};
    table.build(4, 4, 2, 2);
    for (const auto& dims : invalid) {
      table.build(dims[0], dims[1], dims[2], dims[3]);
      relay::scaleRgbaRect(pixels, 4, table, pixels + 4, 4, {0, 0, 1, 1});
      require(pixels[4] == 0x55 && pixels[5] == 0x66 && pixels[6] == 0x77 && pixels[7] == 0x88,
              "invalid build (%d,%d -> %d,%d) wrote the destination", dims[0], dims[1], dims[2], dims[3]);
      require(table.dst_width == 0 && table.x0.empty(), "an invalid build must clear a previously built table");
    }
    uint8_t straight[8] = {0xA1, 0xA2, 0xA3, 0xA4, 0xB1, 0xB2, 0xB3, 0xB4};
    relay::scaleStraightAlphaRgba(straight, 0, 1, straight + 4, 1, 1);
    relay::scaleStraightAlphaRgba(straight, 2, 2, straight + 4, 0, 0);
    require(straight[4] == 0xB1 && straight[7] == 0xB4,
            "a zero-sized straight-alpha scale must leave the destination untouched");
    uint8_t weighted[8] = {255, 0, 0, 128, 0, 0, 0, 255};
    relay::scaleStraightAlphaRgba(weighted, 2, 1, pixels, 1, 1);
    require(pixels[0] == 85 && pixels[1] == 0 && pixels[3] == 192,
            "straight-alpha scaling must weight colour by alpha");
  }

  {
    const relay::RgbaScaleTable wide = buildTable({46341, 46341, 1, 1});
    require(wide.max_count == 46341LL * 46341LL && !wide.small,
            "a span product past the int range must not overflow the pixel count");
    const int side = 4106;
    const relay::RgbaScaleTable square = buildTable({side, side, 1, 1});
    require(square.mode == relay::RgbaScaleTable::Mode::general && square.max_count > 16843009,
            "the extreme downscale must use the wide accumulator path");
    std::vector<uint8_t> white(size_t(side) * size_t(side) * 4u, 0xFF);
    uint8_t pixel[4] = {0, 0, 0, 0};
    relay::scaleRgbaRect(white.data(), side * 4, square, pixel, 4, {0, 0, 1, 1});
    require(pixel[0] == 255 && pixel[1] == 255 && pixel[2] == 255 && pixel[3] == 255,
            "an all-white extreme downscale must not wrap the channel sum");
    const int strip_width = 16900000;
    const relay::RgbaScaleTable strip = buildTable({strip_width, 1, 1, 1});
    require(strip.max_count > 16843009, "the wide strip must use the wide accumulator path");
    std::vector<uint8_t> white_row(size_t(strip_width) * 4u, 0xFF);
    relay::scaleRgbaRect(white_row.data(), strip_width * 4, strip, pixel, 4, {0, 0, 1, 1});
    require(pixel[0] == 255 && pixel[3] == 255,
            "a 16.9M pixel wide all-white strip must not wrap the horizontal sum");
  }

  {
    const Scale scale{64, 48, 64, 48};
    const SourceFrame source = makeSource(scale, Pattern::noise, 0);
    const relay::RgbaScaleTable table = buildTable(scale);
    const int stride = source.stride;
    std::vector<uint8_t> inplace = source.pixels;
    relay::scaleRgbaRect(inplace.data(), stride, table, inplace.data(), stride, {0, 0, 64, 48});
    require(std::memcmp(inplace.data(), source.pixels.data(), inplace.size()) == 0,
            "an in-place identity scale must leave the frame unchanged");
    std::vector<uint8_t> shifted = source.pixels;
    relay::scaleRgbaRect(shifted.data(), stride, table, shifted.data() + 4, stride, {0, 0, 63, 48});
    for (int row = 0; row < 48; ++row) {
      require(std::memcmp(shifted.data() + size_t(row) * size_t(stride) + 4,
                          source.pixels.data() + size_t(row) * size_t(stride), size_t(63) * 4u) == 0,
              "an overlapping identity scale must copy as if through a temporary");
    }
    std::vector<uint8_t> vertical(size_t(stride) * size_t(49), 0);
    std::memcpy(vertical.data(), source.pixels.data(), source.pixels.size());
    relay::scaleRgbaRect(vertical.data(), stride, table, vertical.data() + stride, stride, {0, 0, 64, 48});
    require(std::memcmp(vertical.data() + stride, source.pixels.data(), size_t(stride) * 48u) == 0,
            "a vertically overlapping identity scale must copy rows bottom-up");
    require(std::memcmp(vertical.data(), source.pixels.data(), size_t(stride)) == 0,
            "a vertically overlapping identity scale must leave the first row alone");
    const relay::RgbaScaleTable narrow = buildTable({1, 3, 1, 3});
    std::vector<uint8_t> unequal(28);
    for (size_t i = 0; i < unequal.size(); ++i) unequal[i] = uint8_t(i * 7u + 1u);
    const std::vector<uint8_t> unequal_before = unequal;
    relay::scaleRgbaRect(unequal.data(), 12, narrow, unequal.data() + 4, 4, {0, 0, 1, 3});
    for (int row = 0; row < 3; ++row) {
      require(std::memcmp(unequal.data() + 4u + size_t(row) * 4u, unequal_before.data() + size_t(row) * 12u, 4u) == 0,
              "an overlapping identity scale with unequal strides must preserve all source rows");
    }
  }

  {
    const Scale cache_scales[] = {{3840, 2160, 1920, 1080}, {3840, 2160, 2944, 1656}, {600, 400, 100, 60}};
    for (size_t s = 0; s < 3; ++s) {
      const Scale& scale = cache_scales[s];
      const SourceFrame source = makeSource(scale, Pattern::noise, int(s) * 2);
      const relay::RgbaScaleTable table = buildTable(scale);
      if (s == 1) require(table.small, "3840x2160 -> 2944x1656 must use the 16-bit row cache");
      if (s == 2) require(!table.small, "600x400 -> 100x60 must use the 64-bit row cache");
      const int dst_stride = scale.dst_width * 4;
      const relay::DamageRect rect{scale.dst_width / 5, scale.dst_height / 6, scale.dst_width / 4 + 1,
                                   scale.dst_height / 4 + 1};
      std::vector<uint8_t> want(size_t(dst_stride) * size_t(scale.dst_height), 0);
      scalarScale(source.pixels.data(), source.stride, table, want.data(), dst_stride, rect);
      std::vector<std::vector<uint8_t>> parallel(4, std::vector<uint8_t>(want.size(), 0));
      std::vector<std::thread> workers;
      for (size_t i = 0; i < parallel.size(); ++i) {
        workers.emplace_back([&, i] {
          relay::scaleRgbaRect(source.pixels.data(), source.stride, table, parallel[i].data(), dst_stride, rect);
        });
      }
      for (auto& worker : workers) worker.join();
      for (const auto& frame : parallel) {
        require(std::memcmp(frame.data(), want.data(), want.size()) == 0,
                "concurrent scalers share no state (scale %zu)", s);
      }
    }
  }
  std::puts("image scale checks passed");
  return 0;
}
