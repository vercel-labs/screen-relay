#include "core/image-crop.hpp"
#include "core/png-fit.hpp"
#include <zlib.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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
  bool saw_ihdr = false, saw_iend = false;
  size_t pos = 8;
  while (pos + 12 <= png.size()) {
    const uint32_t len = read32(png.data() + pos);
    require(pos + 12 + len <= png.size(), "truncated PNG chunk");
    const uint8_t* type = png.data() + pos + 4;
    const uint8_t* data = png.data() + pos + 8;
    const uint32_t expected_crc = read32(data + len);
    const uint32_t actual_crc = uint32_t(crc32(0, type, uInt(len + 4)));
    require(expected_crc == actual_crc, "PNG chunk CRC mismatch");
    if (std::memcmp(type, "IHDR", 4) == 0) {
      require(len == 13, "invalid IHDR length");
      out.width = int(read32(data));
      out.height = int(read32(data + 4));
      require(data[8] == 8 && data[9] == 2 && data[10] == 0 && data[11] == 0 && data[12] == 0, "unexpected IHDR format");
      saw_ihdr = true;
    } else if (std::memcmp(type, "IDAT", 4) == 0) {
      idat.insert(idat.end(), data, data + len);
    } else if (std::memcmp(type, "IEND", 4) == 0) {
      saw_iend = true;
      break;
    }
    pos += 12 + len;
  }
  require(saw_ihdr && saw_iend && !idat.empty(), "missing PNG chunks");
  require(out.width > 0 && out.height > 0, "invalid PNG dimensions");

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
  uLongf out = compressBound(uLong(raw.size()));
  std::vector<uint8_t> buf(out);
  require(compress2(buf.data(), &out, raw.data(), uLong(raw.size()), Z_DEFAULT_COMPRESSION) == Z_OK, "baseline zlib failed");
  return size_t(out);
}

uint64_t randomState = 0x243f6a8885a308d3ULL;

uint64_t nextRandom() {
  randomState ^= randomState >> 12;
  randomState ^= randomState << 25;
  randomState ^= randomState >> 27;
  return randomState * 0x2545F4914F6CDD1DULL;
}

void fillUiFrame(uint8_t* pixels, int stride, int width, int height, relay::PixelFormat format) {
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const bool strip = ((y / 6) % 3) == 0 && ((x / 5) % 2) == 0;
      const bool panel = x > width / 4 && x < width / 2 && y > height / 3 && y < height * 2 / 3;
      uint8_t r = uint8_t((x * 3 + y * 5) & 0xff);
      uint8_t g = uint8_t((x * 7 + y * 2) & 0xff);
      uint8_t b = uint8_t((x + y * 4) & 0xff);
      if (strip) {
        r = 235;
        g = 238;
        b = 245;
      }
      if (panel) {
        r = 42;
        g = 45;
        b = 52;
      }
      uint8_t* p = pixels + size_t(y) * size_t(stride) + size_t(x) * 4u;
      if (format == relay::PixelFormat::BGRA) {
        p[0] = b;
        p[1] = g;
        p[2] = r;
        p[3] = 255;
      } else {
        p[0] = 255;
        p[1] = r;
        p[2] = g;
        p[3] = b;
      }
    }
  }
}

void fillNoiseFrame(uint8_t* pixels, int stride, int width, int height) {
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const uint64_t value = nextRandom();
      uint8_t* p = pixels + size_t(y) * size_t(stride) + size_t(x) * 4u;
      p[0] = uint8_t(value);
      p[1] = uint8_t(value >> 8);
      p[2] = uint8_t(value >> 16);
      p[3] = 255;
    }
  }
}

uint32_t grainHash(uint32_t value) {
  value ^= value >> 16;
  value *= 0x7feb352du;
  value ^= value >> 15;
  value *= 0x846ca68bu;
  value ^= value >> 16;
  return value;
}

void fillGrainyUiFrame(uint8_t* pixels, int stride, int width, int height) {
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const int grain = int(grainHash(uint32_t(y) * 65537u + uint32_t(x)) % 3u) - 1;
      int r = ((x + y * 2) >> 8) + 96;
      int g = ((x * 2 + y) >> 8) + 104;
      int b = ((x + y * 3) >> 8) + 120;
      if (x > width / 8 && x < width / 2 && y > height / 6 && y < height * 3 / 4) {
        const bool header = y < height / 6 + 36;
        r = header ? 44 : 248;
        g = header ? 48 : 249;
        b = header ? 56 : 250;
      }
      if (x > width * 3 / 5 && x < width * 4 / 5 && y > height / 3 && y < height * 2 / 3) {
        r = 36 + grain / 2;
        g = 40 + grain / 2;
        b = 48 + grain / 2;
      }
      uint8_t* p = pixels + size_t(y) * size_t(stride) + size_t(x) * 4u;
      p[0] = uint8_t(b + grain);
      p[1] = uint8_t(g + grain);
      p[2] = uint8_t(r + grain);
      p[3] = 255;
    }
  }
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

uint8_t referencePaeth(int left, int above, int upper_left) {
  const int p = left + above - upper_left;
  const int pa = std::abs(p - left);
  const int pb = std::abs(p - above);
  const int pc = std::abs(p - upper_left);
  if (pa <= pb && pa <= pc) return uint8_t(left);
  return pb <= pc ? uint8_t(above) : uint8_t(upper_left);
}

size_t referenceCompactPngSize(const relay::FrameView& view) {
  const size_t rgb_row = size_t(view.width) * 3u;
  const size_t out_row = rgb_row + 1u;
  std::vector<uint8_t> curr(rgb_row), prev(rgb_row, 0);
  std::vector<uint8_t> sub(rgb_row), up(rgb_row), paeth(rgb_row);
  std::vector<uint8_t> filtered(size_t(view.height) * out_row);
  const bool bgra = view.format == relay::PixelFormat::BGRA;
  for (int y = 0; y < view.height; ++y) {
    const uint8_t* src = view.data + size_t(y) * size_t(view.stride);
    for (int x = 0; x < view.width; ++x) {
      const uint8_t* pixel = src + size_t(x) * 4u;
      curr[size_t(x) * 3u] = pixel[bgra ? 2 : 1];
      curr[size_t(x) * 3u + 1u] = pixel[bgra ? 1 : 2];
      curr[size_t(x) * 3u + 2u] = pixel[bgra ? 0 : 3];
    }
    uint64_t sad_none = 0, sad_sub = 0, sad_up = 0, sad_paeth = 0;
    for (size_t i = 0; i < rgb_row; ++i) {
      const int left = i >= 3 ? curr[i - 3] : 0;
      const int upper_left = i >= 3 ? prev[i - 3] : 0;
      const uint8_t none_value = curr[i];
      const uint8_t sub_value = uint8_t((int(curr[i]) - left) & 0xff);
      const uint8_t up_value = uint8_t((int(curr[i]) - int(prev[i])) & 0xff);
      const uint8_t paeth_value = uint8_t((int(curr[i]) - int(referencePaeth(left, prev[i], upper_left))) & 0xff);
      sub[i] = sub_value;
      up[i] = up_value;
      paeth[i] = paeth_value;
      sad_none += uint64_t(std::abs(int(int8_t(none_value))));
      sad_sub += uint64_t(std::abs(int(int8_t(sub_value))));
      sad_up += uint64_t(std::abs(int(int8_t(up_value))));
      sad_paeth += uint64_t(std::abs(int(int8_t(paeth_value))));
    }
    uint8_t type = 0;
    const uint8_t* chosen = curr.data();
    uint64_t best = sad_none;
    if (sad_sub < best) {
      best = sad_sub;
      type = 1;
      chosen = sub.data();
    }
    if (sad_up < best) {
      best = sad_up;
      type = 2;
      chosen = up.data();
    }
    if (sad_paeth < best) {
      type = 4;
      chosen = paeth.data();
    }
    uint8_t* out = filtered.data() + size_t(y) * out_row;
    out[0] = type;
    std::memcpy(out + 1, chosen, rgb_row);
    std::swap(prev, curr);
  }
  uLongf compressed_size = compressBound(uLong(filtered.size()));
  std::vector<uint8_t> compressed(compressed_size);
  require(compress2(compressed.data(), &compressed_size, filtered.data(), uLong(filtered.size()),
                    Z_BEST_COMPRESSION) == Z_OK,
          "reference zlib encode failed");
  return size_t(compressed_size) + 57u;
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
    const auto decoded = decodePng(res.png);
    require(decoded.width == w && decoded.height == h, "decoded gradient dimensions mismatch");
    for (int y = 0; y < h; y += 17) {
      for (int x = 0; x < w; x += 29) {
        const uint8_t* src = bgra.data() + (size_t(y) * size_t(w) + size_t(x)) * 4u;
        const uint8_t* got = decoded.rgb.data() + (size_t(y) * size_t(w) + size_t(x)) * 3u;
        require(got[0] == src[2] && got[1] == src[1] && got[2] == src[0], "BGRA round-trip pixel mismatch");
      }
    }
  }

  {
    const int w = 640, h = 360;
    std::vector<uint8_t> argb(size_t(w) * size_t(h) * 4u);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        uint8_t* p = argb.data() + (size_t(y) * size_t(w) + size_t(x)) * 4u;
        p[0] = 255;
        p[1] = uint8_t(x & 0xff);
        p[2] = uint8_t(y & 0xff);
        p[3] = uint8_t((x ^ y) & 0xff);
      }
    }
    const FrameView view{argb.data(), w * 4, w, h, PixelFormat::ARGB, 0, 0};
    const auto res = encodeBoundedPng(view);
    require(res.ok() && res.state == PngFitState::encoded_fast, "ARGB encode failed");
    const auto decoded = decodePng(res.png);
    const uint8_t* got = decoded.rgb.data() + (size_t(100) * size_t(w) + size_t(200)) * 3u;
    require(got[0] == 200 && got[1] == 100 && got[2] == (200 ^ 100), "ARGB channel order mismatch");
  }

  {
    const int w = 3840, h = 2160;
    std::vector<uint8_t> noise(size_t(w) * size_t(h) * 4u);
    uint64_t state = 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < noise.size(); i += 4) {
      state ^= state >> 12;
      state ^= state << 25;
      state ^= state >> 27;
      const uint64_t v = state * 0x2545F4914F6CDD1DULL;
      noise[i] = uint8_t(v & 0xff);
      noise[i + 1] = uint8_t((v >> 8) & 0xff);
      noise[i + 2] = uint8_t((v >> 16) & 0xff);
      noise[i + 3] = 255;
    }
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
    const int w = 1920, h = 1080;
    std::vector<uint8_t> ui(size_t(w) * size_t(h) * 4u);
    fillUiFrame(ui.data(), w * 4, w, h, PixelFormat::BGRA);
    const FrameView view{ui.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const size_t reference = referenceCompactPngSize(view);
    const auto res = encodeBoundedPng(view, reference);
    require(res.ok() && res.state != PngFitState::encoded_scaled,
            "a frame that fits at full resolution must never scale");
    require(res.width == w && res.height == h && res.png.size() <= reference, "full-resolution frame size mismatch");
    requireSamePixels(view, decodePng(res.png), "full-resolution UI frame must round-trip exactly");
  }

  {
    const int w = 1280, h = 720;
    std::vector<uint8_t> ui(size_t(w) * size_t(h) * 4u);
    fillGrainyUiFrame(ui.data(), w * 4, w, h);
    const FrameView view{ui.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const size_t reference = referenceCompactPngSize(view);
    const size_t cap = reference * 85u / 100u;
    require(reference * 4u < size_t(h) * (size_t(w) * 3u + 1u),
            "grainy UI frame must compress well below a quarter of its raw size");
    require(cap >= 1024u, "grainy UI frame cap must stay a supported size");
    const auto res = encodeBoundedPng(view, cap);
    require(res.ok() && res.state == PngFitState::encoded_scaled, "grainy UI frame just over the cap must scale");
    require(res.png.size() <= cap, "scaled grainy UI frame exceeded the cap");
    require(res.width >= w * 70 / 100 && res.height >= h * 70 / 100,
            "grainy UI frame just over the cap must keep most of its detail");
    const auto decoded = decodePng(res.png);
    require(decoded.width == res.width && decoded.height == res.height, "decoded grainy UI PNG mismatch");
  }

  {
    const int w = 200, h = 150;
    std::vector<uint8_t> noise(size_t(w) * size_t(h) * 4u);
    fillNoiseFrame(noise.data(), w * 4, w, h);
    const FrameView view{noise.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const auto res = encodeBoundedPng(view, 4096);
    require(res.ok(), "a narrow frame must still fit a tight cap by shrinking");
    require(res.width <= w && res.height <= h, "a narrow frame must never be upscaled");
    require(res.width < w && res.height < h, "a narrow frame with a tight cap must shrink");
    require(res.png.size() <= 4096, "narrow frame exceeded the cap");
    const auto decoded = decodePng(res.png);
    require(decoded.width == res.width && decoded.height == res.height, "decoded narrow PNG mismatch");
  }

  {
    const int w = 200, h = 1200;
    std::vector<uint8_t> noise(size_t(w) * size_t(h) * 4u);
    fillNoiseFrame(noise.data(), w * 4, w, h);
    const FrameView view{noise.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const auto res = encodeBoundedPng(view, 200u * 1024u);
    require(res.ok(), "a tall narrow frame must fit by shrinking height");
    require(res.width <= w && res.height <= h, "a tall narrow frame must never be upscaled");
    require(res.height < h, "a tall narrow frame must shrink height");
    require(res.png.size() <= 200u * 1024u, "tall narrow frame exceeded the cap");
    const auto decoded = decodePng(res.png);
    require(decoded.width == res.width && decoded.height == res.height, "decoded tall narrow PNG mismatch");
  }

  {
    const int stride = 3840 * 4;
    const int w = 3840, h = 2160;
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

  {
    const int w = 37, h = 23;
    std::vector<uint8_t> argb(size_t(w) * size_t(h) * 4u);
    fillUiFrame(argb.data(), w * 4, w, h, PixelFormat::ARGB);
    const FrameView view{argb.data(), w * 4, w, h, PixelFormat::ARGB, 0, 0};
    const auto res = encodeBoundedPng(view, 1024);
    require(res.ok() && res.width == w && res.height == h, "a tiny frame must encode at full size");
    requireSamePixels(view, decodePng(res.png), "tiny ARGB frame must round-trip exactly");
  }

  for (int iteration = 0; iteration < 24; ++iteration) {
    const int w = 2 + int(nextRandom() % 96) * 2;
    const int h = 2 + int(nextRandom() % 40) * 2;
    const int slack = int(nextRandom() % 640);
    const int stride = w * 4 + slack;
    const PixelFormat format = (iteration & 1) ? PixelFormat::ARGB : PixelFormat::BGRA;
    const size_t cap = 1024u + size_t(nextRandom() % 6000u);
    std::vector<uint8_t> frame(size_t(stride) * size_t(h), 0xa5);
    if ((iteration % 3) == 2) fillNoiseFrame(frame.data(), stride, w, h);
    else fillUiFrame(frame.data(), stride, w, h, format);
    const FrameView view{frame.data(), stride, w, h, format, 0, 0};
    const auto res = encodeBoundedPng(view, cap);
    require(res.ok(), "property frame should encode");
    require(res.png.size() <= cap, "property PNG exceeded the cap");
    require(res.width > 0 && res.height > 0, "property PNG has empty dimensions");
    require(res.width <= w && res.height <= h, "property PNG must never be upscaled");
    const auto decoded = decodePng(res.png);
    require(decoded.width == res.width && decoded.height == res.height, "decoded property dimensions mismatch");
    if (res.state != PngFitState::encoded_scaled) {
      require(res.width == w && res.height == h, "an unscaled property PNG keeps full size");
      requireSamePixels(view, decoded, "property PNG must round-trip exactly");
    }
  }

  {
    const int src_w = 3840, src_h = 2160;
    std::vector<uint8_t> source(size_t(src_w) * size_t(src_h) * 4u);
    fillUiFrame(source.data(), src_w * 4, src_w, src_h, PixelFormat::BGRA);
    RgbaScaleTable table;
    table.build(src_w, src_h, 1920, 1080);
    std::vector<uint8_t> full(1920u * 1080u * 4u);
    scaleRgbaRect(source.data(), src_w * 4, table, full.data(), 1920 * 4, {0, 0, 1920, 1080});
    const DamageRect rects[] = {{1180, 620, 320, 240}, {0, 0, 1920, 1080}, {1919, 1079, 1, 1}, {1913, 7, 5, 9}};
    for (const auto& rect : rects) {
      const RgbaScaleTable slice = scaleTableForRect(table, rect);
      require(slice.dst_width == rect.width && slice.dst_height == rect.height, "roi slice dimensions mismatch");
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
