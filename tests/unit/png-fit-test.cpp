#include "core/image-crop.hpp"
#include "core/png-fit.hpp"
#include <zlib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "png-fit-test failed: %s\n", message);
    std::exit(1);
  }
}

uint32_t read32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

struct DecodedPng {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> rgb;
};

DecodedPng decodePng(const std::vector<uint8_t>& png) {
  static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  require(png.size() >= 33 && std::memcmp(png.data(), sig, 8) == 0, "invalid PNG signature");
  DecodedPng out;
  std::vector<uint8_t> idat;
  bool saw_iend = false;
  size_t pos = 8;
  while (pos + 12 <= png.size()) {
    const uint32_t len = read32(png.data() + pos);
    const uint8_t* type = png.data() + pos + 4;
    const uint8_t* data = png.data() + pos + 8;
    require(pos + 12 + len <= png.size(), "truncated PNG chunk");
    require(read32(data + len) == uint32_t(crc32(0, type, uInt(len + 4))), "PNG chunk CRC mismatch");
    if (std::memcmp(type, "IHDR", 4) == 0) {
      require(len == 13 && data[8] == 8 && data[9] == 2 && data[10] == 0 && data[11] == 0 && data[12] == 0,
              "unexpected IHDR format");
      out.width = int(read32(data));
      out.height = int(read32(data + 4));
    } else if (std::memcmp(type, "IDAT", 4) == 0) {
      idat.insert(idat.end(), data, data + len);
    } else if (std::memcmp(type, "IEND", 4) == 0) {
      saw_iend = true;
      break;
    }
    pos += 12 + len;
  }
  require(saw_iend && !idat.empty() && out.width > 0 && out.height > 0, "missing PNG chunks");

  const size_t row_rgb = size_t(out.width) * 3u;
  const size_t raw_size = size_t(out.height) * (row_rgb + 1u);
  std::vector<uint8_t> raw(raw_size);
  uLongf dest_len = uLongf(raw.size());
  require(uncompress(raw.data(), &dest_len, idat.data(), uLong(idat.size())) == Z_OK && dest_len == raw_size,
          "zlib uncompress failed");

  out.rgb.resize(size_t(out.height) * row_rgb);
  for (int y = 0; y < out.height; ++y) {
    const uint8_t* src = raw.data() + size_t(y) * (row_rgb + 1u);
    const uint8_t filter = src[0];
    uint8_t* dst = out.rgb.data() + size_t(y) * row_rgb;
    const uint8_t* prev = y > 0 ? out.rgb.data() + size_t(y - 1) * row_rgb : nullptr;
    for (size_t i = 0; i < row_rgb; ++i) {
      const int x = src[i + 1];
      const int a = i >= 3 ? dst[i - 3] : 0;
      const int b = prev ? prev[i] : 0;
      const int c = (prev && i >= 3) ? prev[i - 3] : 0;
      if (filter == 0) dst[i] = uint8_t(x);
      else if (filter == 1) dst[i] = uint8_t((x + a) & 0xff);
      else if (filter == 2) dst[i] = uint8_t((x + b) & 0xff);
      else if (filter == 4) dst[i] = uint8_t((x + relay::png_detail::paethPredictor(a, b, c)) & 0xff);
      else require(false, "unexpected PNG filter byte");
    }
  }
  return out;
}

size_t compressedSize(const std::vector<uint8_t>& raw, int level) {
  uLongf size = compressBound(uLong(raw.size()));
  std::vector<uint8_t> out(size);
  require(compress2(out.data(), &size, raw.data(), uLong(raw.size()), level) == Z_OK, "reference zlib encode failed");
  return size_t(size);
}

size_t filterZeroSize(const relay::FrameView& view) {
  const size_t row = size_t(view.width) * 3u + 1u;
  std::vector<uint8_t> raw(size_t(view.height) * row, 0);
  for (int y = 0; y < view.height; ++y) {
    const uint8_t* s = view.data + size_t(y) * size_t(view.stride);
    uint8_t* t = raw.data() + size_t(y) * row + 1u;
    for (int x = 0; x < view.width; ++x) {
      t[size_t(x) * 3u] = s[size_t(x) * 4u + 2];
      t[size_t(x) * 3u + 1] = s[size_t(x) * 4u + 1];
      t[size_t(x) * 3u + 2] = s[size_t(x) * 4u];
    }
  }
  return compressedSize(raw, Z_DEFAULT_COMPRESSION);
}

uint64_t randomState = 0x243f6a8885a308d3ULL;

uint64_t nextRandom() {
  randomState ^= randomState >> 12;
  randomState ^= randomState << 25;
  randomState ^= randomState >> 27;
  return randomState * 0x2545F4914F6CDD1DULL;
}

void fillUiFrame(uint8_t* pixels, int stride, int width, int height, relay::PixelFormat format) {
  const bool bgra = format == relay::PixelFormat::BGRA;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const bool strip = ((y / 6) % 3) == 0 && ((x / 5) % 2) == 0;
      const bool panel = x > width / 4 && x < width / 2 && y > height / 3 && y < height * 2 / 3;
      uint8_t rgb[3] = {uint8_t((x * 3 + y * 5) & 0xff), uint8_t((x * 7 + y * 2) & 0xff), uint8_t((x + y * 4) & 0xff)};
      if (strip) { rgb[0] = 235; rgb[1] = 238; rgb[2] = 245; }
      if (panel) { rgb[0] = 42; rgb[1] = 45; rgb[2] = 52; }
      uint8_t* p = pixels + size_t(y) * size_t(stride) + size_t(x) * 4u;
      for (int c = 0; c < 3; ++c) p[bgra ? 2 - c : 1 + c] = rgb[c];
      p[bgra ? 3 : 0] = 255;
    }
  }
}

void fillNoiseFrame(uint8_t* pixels, int stride, int width, int height) {
  for (int y = 0; y < height; ++y, pixels += stride)
    for (int x = 0; x < width; ++x) {
      const uint32_t noise = uint32_t(nextRandom()) | 0xff000000u;
      std::memcpy(pixels + size_t(x) * 4u, &noise, sizeof(noise));
    }
}

void addGrain(uint8_t* pixels, int stride, int width, int height) {
  uint32_t state = 0x9e3779b9u;
  for (int y = 0; y < height; ++y, pixels += stride)
    for (int x = 0; x < width; ++x, state = state * 1664525u + 1013904223u)
      for (int c = 0; c < 3; ++c) pixels[size_t(x) * 4u + size_t(c)] += uint8_t(int((state >> 30) % 3u) - 1);
}

void requireSamePixels(const relay::FrameView& view, const DecodedPng& decoded, const char* message) {
  require(decoded.width == view.width && decoded.height == view.height, message);
  const bool bgra = view.format == relay::PixelFormat::BGRA;
  for (int y = 0; y < view.height; ++y) {
    const uint8_t* src = view.data + size_t(y) * size_t(view.stride);
    const uint8_t* got = decoded.rgb.data() + size_t(y) * size_t(view.width) * 3u;
    for (int x = 0; x < view.width; ++x) {
      const uint8_t* p = src + size_t(x) * 4u;
      const uint8_t* q = got + size_t(x) * 3u;
      require(q[0] == p[bgra ? 2 : 1] && q[1] == p[bgra ? 1 : 2] && q[2] == p[bgra ? 0 : 3], message);
    }
  }
}

size_t referenceCompactPngSize(const relay::FrameView& view) {
  const size_t rgb_row = size_t(view.width) * 3u;
  const size_t out_row = rgb_row + 1u;
  const bool bgra = view.format == relay::PixelFormat::BGRA;
  std::vector<uint8_t> rows[4], prev(rgb_row, 0), filtered(size_t(view.height) * out_row);
  for (auto& row : rows) row.resize(rgb_row);
  for (int y = 0; y < view.height; ++y) {
    const uint8_t* src = view.data + size_t(y) * size_t(view.stride);
    uint64_t sad[4] = {0, 0, 0, 0};
    for (size_t i = 0; i < rgb_row; ++i) {
      const uint8_t value = src[(i / 3u) * 4u + (bgra ? 2u - i % 3u : 1u + i % 3u)];
      const int left = i >= 3 ? rows[0][i - 3] : 0, up = prev[i], up_left = i >= 3 ? prev[i - 3] : 0;
      const int p = left + up - up_left;
      const int pa = std::abs(p - left), pb = std::abs(p - up), pc = std::abs(p - up_left);
      const int paeth = pa <= pb && pa <= pc ? left : (pb <= pc ? up : up_left);
      const uint8_t values[4] = {value, uint8_t(value - left), uint8_t(value - up), uint8_t(value - paeth)};
      for (int t = 0; t < 4; ++t) {
        rows[t][i] = values[t];
        sad[t] += uint64_t(std::abs(int(int8_t(values[t]))));
      }
    }
    int best = 0;
    for (int t = 1; t < 4; ++t) if (sad[t] < sad[best]) best = t;
    filtered[size_t(y) * out_row] = uint8_t(best == 3 ? 4 : best);
    std::memcpy(filtered.data() + size_t(y) * out_row + 1, rows[best].data(), rgb_row);
    std::swap(prev, rows[0]);
  }
  return compressedSize(filtered, Z_BEST_COMPRESSION) + 57u;
}
}  // namespace

int main() {
  using namespace relay;

  {
    const int w = 1280, h = 720;
    std::vector<uint8_t> bgra(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint8_t* p = bgra.data() + (size_t(y) * size_t(w) + size_t(x)) * 4u;
        p[0] = uint8_t((x * 3 + y * 5) & 0xff);
        p[1] = uint8_t((x * 7 + y * 2) & 0xff);
        p[2] = uint8_t((x + y * 4) & 0xff);
        p[3] = 255;
      }
    }
    const FrameView view{bgra.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const auto res = encodeBoundedPng(view);
    require(res.ok() && res.state == PngFitState::encoded_fast, "gradient frame should encode in fast state");
    require(res.width == w && res.height == h && res.png.size() <= 8u * 1024u * 1024u, "gradient dimensions/size mismatch");
    require(res.png.size() < filterZeroSize(view), "adaptive filtering should beat filter-0 on smooth gradients");
    requireSamePixels(view, decodePng(res.png), "gradient frame must round-trip exactly");
  }

  {
    const int w = 640, h = 360;
    std::vector<uint8_t> argb(size_t(w) * size_t(h) * 4u);
    fillUiFrame(argb.data(), w * 4, w, h, PixelFormat::ARGB);
    const FrameView view{argb.data(), w * 4, w, h, PixelFormat::ARGB, 0, 0};
    const auto res = encodeBoundedPng(view);
    require(res.ok() && res.state == PngFitState::encoded_fast, "ARGB encode failed");
    requireSamePixels(view, decodePng(res.png), "ARGB frame must round-trip exactly");
    std::vector<uint8_t> tiny(37u * 23u * 4u);
    fillUiFrame(tiny.data(), 37 * 4, 37, 23, PixelFormat::ARGB);
    const FrameView tiny_view{tiny.data(), 37 * 4, 37, 23, PixelFormat::ARGB, 0, 0};
    const auto tiny_res = encodeBoundedPng(tiny_view, 1024);
    require(tiny_res.ok() && tiny_res.width == 37 && tiny_res.height == 23, "a tiny frame must encode at full size");
    requireSamePixels(tiny_view, decodePng(tiny_res.png), "tiny ARGB frame must round-trip exactly");
  }

  {
    const int w = 3840, h = 2160;
    std::vector<uint8_t> noise(size_t(w) * size_t(h) * 4u);
    fillNoiseFrame(noise.data(), w * 4, w, h);
    const FrameView view{noise.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const auto res = encodeBoundedPng(view, 8u * 1024u * 1024u);
    require(res.ok() && res.state == PngFitState::encoded_scaled, "4K high-entropy noise must scale to fit 8 MiB");
    require(res.png.size() <= 8u * 1024u * 1024u, "scaled PNG exceeded 8 MiB");
    require(res.width < w && res.height < h && (res.width & 1) == 0 && (res.height & 1) == 0,
            "scaled PNG dimensions invalid");
    const auto decoded = decodePng(res.png);
    require(decoded.width == res.width && decoded.height == res.height, "decoded scaled PNG mismatch");
  }

  {
    const int w = 1280, h = 720;
    std::vector<uint8_t> ui(size_t(w) * size_t(h) * 4u);
    fillUiFrame(ui.data(), w * 4, w, h, PixelFormat::BGRA);
    addGrain(ui.data(), w * 4, w, h);
    const FrameView view{ui.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const size_t reference = referenceCompactPngSize(view);
    require(reference * 4u < size_t(h) * (size_t(w) * 3u + 1u),
            "grainy UI frame must compress well below a quarter of its raw size");
    const auto fits = encodeBoundedPng(view, reference);
    require(fits.ok() && fits.state != PngFitState::encoded_scaled && fits.png.size() <= reference,
            "a frame that fits at full resolution must never scale");
    requireSamePixels(view, decodePng(fits.png), "full-resolution grainy frame must round-trip exactly");
    const size_t cap = reference * 85u / 100u;
    require(cap >= 1024u, "grainy UI frame cap must stay a supported size");
    const auto scaled = encodeBoundedPng(view, cap);
    require(scaled.ok() && scaled.state == PngFitState::encoded_scaled && scaled.png.size() <= cap &&
                scaled.width >= w * 70 / 100 && scaled.height >= h * 70 / 100,
            "grainy UI frame just over the cap must scale but keep most of its detail");
  }

  struct NarrowCase {
    int w, h;
    size_t cap;
  };
  for (const NarrowCase& narrow : {NarrowCase{200, 150, 4096}, NarrowCase{200, 1200, 200u * 1024u}}) {
    std::vector<uint8_t> noise(size_t(narrow.w) * size_t(narrow.h) * 4u);
    fillNoiseFrame(noise.data(), narrow.w * 4, narrow.w, narrow.h);
    const FrameView view{noise.data(), narrow.w * 4, narrow.w, narrow.h, PixelFormat::BGRA, 0, 0};
    const auto res = encodeBoundedPng(view, narrow.cap);
    require(res.ok() && res.state == PngFitState::encoded_scaled && res.png.size() <= narrow.cap &&
                res.width < narrow.w && res.height < narrow.h,
            "a narrow frame must shrink within a tight cap, never upscale");
    const auto decoded = decodePng(res.png);
    require(decoded.width == res.width && decoded.height == res.height, "decoded narrow PNG mismatch");
  }

  {
    const int w = 3840, h = 2160, stride = w * 4;
    std::vector<uint8_t> frame(size_t(stride) * size_t(h));
    fillUiFrame(frame.data(), stride, w, h, PixelFormat::ARGB);
    const CropRect rect{2140, 1180, 320, 240};
    const FrameView view{frame.data() + size_t(rect.y) * size_t(stride) + size_t(rect.x) * 4u, stride, rect.width,
                         rect.height, PixelFormat::ARGB, 0, 0};
    require(size_t(view.stride) > size_t(view.width) * 8u, "the strided view must exceed the old stride bound");
    const auto res = encodeBoundedPng(view, 8u * 1024u * 1024u);
    require(res.ok() && res.state == PngFitState::encoded_fast, "strided crop encode failed");
    requireSamePixels(view, decodePng(res.png), "strided crop must round-trip exactly");
  }

  for (int iteration = 0; iteration < 24; ++iteration) {
    const int w = 2 + int(nextRandom() % 96) * 2;
    const int h = 2 + int(nextRandom() % 40) * 2;
    const int stride = w * 4 + int(nextRandom() % 640);
    const PixelFormat format = (iteration & 1) ? PixelFormat::ARGB : PixelFormat::BGRA;
    const size_t cap = 1024u + size_t(nextRandom() % 6000u);
    std::vector<uint8_t> frame(size_t(stride) * size_t(h), 0xa5);
    if ((iteration % 3) == 2) fillNoiseFrame(frame.data(), stride, w, h);
    else fillUiFrame(frame.data(), stride, w, h, format);
    const FrameView view{frame.data(), stride, w, h, format, 0, 0};
    const auto res = encodeBoundedPng(view, cap);
    require(res.ok() && res.png.size() <= cap, "property PNG must encode within the cap");
    const auto decoded = decodePng(res.png);
    require(decoded.width == res.width && decoded.height == res.height, "decoded property dimensions mismatch");
  }

  {
    const int src_w = 3840, src_h = 2160;
    std::vector<uint8_t> source(size_t(src_w) * size_t(src_h) * 4u);
    fillUiFrame(source.data(), src_w * 4, src_w, src_h, PixelFormat::BGRA);
    RgbaScaleTable table;
    table.build(src_w, src_h, 1920, 1080);
    std::vector<uint8_t> full(1920u * 1080u * 4u);
    scaleRgbaRect(source.data(), src_w * 4, table, full.data(), 1920 * 4, {0, 0, 1920, 1080});
    for (const DamageRect rect : {DamageRect{1180, 620, 320, 240}, DamageRect{0, 0, 1920, 1080},
                                  DamageRect{1919, 1079, 1, 1}, DamageRect{1913, 7, 5, 9}}) {
      const RgbaScaleTable slice = scaleTableForRect(table, rect);
      std::vector<uint8_t> part(size_t(rect.width) * size_t(rect.height) * 4u);
      scaleRgbaRect(source.data(), src_w * 4, slice, part.data(), rect.width * 4, {0, 0, rect.width, rect.height});
      for (int y = 0; y < rect.height; ++y) {
        require(std::memcmp(part.data() + size_t(y) * size_t(rect.width) * 4u,
                            full.data() + (size_t(y + rect.y) * 1920u + size_t(rect.x)) * 4u,
                            size_t(rect.width) * 4u) == 0,
                "roi scaling must match full-frame scaling");
      }
    }
  }

  std::puts("png fit state machine checks passed");
  return 0;
}
