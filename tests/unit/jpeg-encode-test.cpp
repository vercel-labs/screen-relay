#include "core/jpeg-encode.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "jpeg-encode-test failed: %s\n", message);
    std::exit(1);
  }
}

uint16_t read16(const uint8_t* p) {
  return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

struct JpegInfo {
  bool soi = false;
  bool app0_jfif = false;
  bool dqt = false;
  bool sof0 = false;
  bool dht = false;
  bool sos = false;
  bool eoi = false;
  int width = 0;
  int height = 0;
  uint8_t sampling[3] = {0, 0, 0};
};

JpegInfo parseJpeg(const std::vector<uint8_t>& jpeg) {
  require(jpeg.size() >= 4 && jpeg[0] == 0xff && jpeg[1] == 0xd8, "missing JPEG SOI");
  JpegInfo info;
  info.soi = true;
  size_t pos = 2;
  while (pos < jpeg.size()) {
    require(jpeg[pos] == 0xff, "expected JPEG marker");
    while (pos < jpeg.size() && jpeg[pos] == 0xff) ++pos;
    require(pos < jpeg.size(), "truncated JPEG marker");
    const uint8_t marker = jpeg[pos++];
    if (marker == 0xd9) {
      require(pos == jpeg.size(), "JPEG bytes after EOI");
      info.eoi = true;
      break;
    }
    require(pos + 2 <= jpeg.size(), "truncated JPEG segment length");
    const size_t seg_len = read16(jpeg.data() + pos);
    require(seg_len >= 2 && pos + seg_len <= jpeg.size(), "invalid JPEG segment length");
    const uint8_t* payload = jpeg.data() + pos + 2;
    const size_t payload_len = seg_len - 2;
    if (marker == 0xe0) {
      require(payload_len >= 14 && std::memcmp(payload, "JFIF\0", 5) == 0, "invalid APP0 JFIF marker");
      require(payload[5] == 0x01 && payload[6] == 0x02, "expected APP0 JFIF version 1.02");
      info.app0_jfif = true;
    } else if (marker == 0xdb) {
      require(payload_len >= 65 && (payload_len - 1) % 64 == 0, "invalid DQT segment");
      info.dqt = true;
    } else if (marker == 0xc0) {
      require(payload_len == 15 && payload[0] == 8 && payload[5] == 3, "invalid SOF0 segment");
      info.height = int(read16(payload + 1));
      info.width = int(read16(payload + 3));
      require(payload[6] == 1 && payload[9] == 2 && payload[12] == 3, "unexpected SOF0 component ids");
      info.sampling[0] = payload[7];
      info.sampling[1] = payload[10];
      info.sampling[2] = payload[13];
      require(info.sampling[0] == 0x22 && info.sampling[1] == 0x11 && info.sampling[2] == 0x11,
              "expected 4:2:0 JPEG sampling");
      info.sof0 = true;
    } else if (marker == 0xc4) {
      require(payload_len >= 17, "invalid DHT segment");
      info.dht = true;
    } else if (marker == 0xda) {
      require(payload_len == 10 && payload[0] == 3, "invalid SOS segment");
      require(jpeg[jpeg.size() - 2] == 0xff && jpeg[jpeg.size() - 1] == 0xd9,
              "missing JPEG EOI at end");
      info.sos = true;
      info.eoi = true;
      break;
    }
    pos += seg_len;
  }
  return info;
}

void requireJfif(const JpegInfo& info, int width, int height) {
  require(info.soi, "missing JPEG SOI");
  require(info.app0_jfif, "missing APP0 JFIF marker");
  require(info.dqt, "missing JPEG DQT");
  require(info.sof0, "missing JPEG SOF0");
  require(info.dht, "missing JPEG DHT");
  require(info.sos, "missing JPEG SOS");
  require(info.eoi, "missing JPEG EOI");
  require(info.width == width && info.height == height, "SOF0 dimensions mismatch");
  require(info.sampling[0] == 0x22 && info.sampling[1] == 0x11 && info.sampling[2] == 0x11,
          "expected 4:2:0 JPEG sampling");
}

std::vector<uint8_t> makeGradientBgra(int width, int height) {
  std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4u);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      uint8_t* p = pixels.data() + (size_t(y) * size_t(width) + size_t(x)) * 4u;
      p[0] = uint8_t((x * 3 + y * 5) & 0xff);
      p[1] = uint8_t((x * 7 + y * 2) & 0xff);
      p[2] = uint8_t((x + y * 4) & 0xff);
      p[3] = 255;
    }
  }
  return pixels;
}

std::vector<uint8_t> makeNoiseBgra(int width, int height, uint64_t seed) {
  std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4u);
  uint64_t state = seed;
  for (size_t i = 0; i < pixels.size(); i += 4) {
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    const uint64_t v = state * 0x2545F4914F6CDD1DULL;
    pixels[i] = uint8_t(v & 0xff);
    pixels[i + 1] = uint8_t((v >> 8) & 0xff);
    pixels[i + 2] = uint8_t((v >> 16) & 0xff);
    pixels[i + 3] = 255;
  }
  return pixels;
}
}

int main() {
  using namespace relay;

  {
    auto checkFrame = [](int w, int h) {
      const auto bgra = makeGradientBgra(w, h);
      const FrameView view{bgra.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
      const auto res = encodeBoundedJpeg(view);
      require(res.ok() && res.state == JpegEncodeState::encoded, "gradient frame should encode");
      require(res.width == w && res.height == h && res.error.empty(), "gradient result mismatch");
      requireJfif(parseJpeg(res.jpeg), w, h);
    };
    checkFrame(640, 360);
    checkFrame(333, 217);
    checkFrame(1, 1);
  }

  {
    const int w = 160, h = 120;
    const auto bgra = makeNoiseBgra(w, h, 0x123456789abcdef0ULL);
    std::vector<uint8_t> argb(bgra.size());
    for (size_t i = 0; i < bgra.size(); i += 4) {
      argb[i] = 255;
      argb[i + 1] = bgra[i + 2];
      argb[i + 2] = bgra[i + 1];
      argb[i + 3] = bgra[i];
    }
    const FrameView bgra_view{bgra.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const FrameView argb_view{argb.data(), w * 4, w, h, PixelFormat::ARGB, 0, 0};
    const auto bgra_res = encodeBoundedJpeg(bgra_view);
    const auto argb_res = encodeBoundedJpeg(argb_view);
    require(bgra_res.ok() && argb_res.ok(), "channel order parity frames should encode");
    require(bgra_res.jpeg == argb_res.jpeg, "BGRA and ARGB JPEG output differs");
    requireJfif(parseJpeg(bgra_res.jpeg), w, h);
  }

  {
    const int w = 320, h = 240;
    const auto bgra = makeNoiseBgra(w, h, 0x9e3779b97f4a7c15ULL);
    const FrameView view{bgra.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const auto q30 = encodeBoundedJpeg(view, 30);
    const auto q55 = encodeBoundedJpeg(view, 55);
    const auto q90 = encodeBoundedJpeg(view, 90);
    require(q30.ok() && q55.ok() && q90.ok(), "quality sweep should encode");
    require(q30.jpeg.size() < q55.jpeg.size() && q55.jpeg.size() < q90.jpeg.size(),
            "higher quality must produce larger JPEG");
    requireJfif(parseJpeg(q30.jpeg), w, h);
    requireJfif(parseJpeg(q55.jpeg), w, h);
    requireJfif(parseJpeg(q90.jpeg), w, h);
  }

  {
    const int w = 16, h = 16;
    const std::vector<uint8_t> pixels(size_t(w) * size_t(h) * 4u, 128);
    const FrameView valid{pixels.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    auto requireFailed = [](const JpegEncodeResult& res) {
      require(res.state == JpegEncodeState::failed && !res.ok(), "invalid input must fail");
      require(!res.error.empty(), "failed JPEG encode must set an error");
    };
    requireFailed(encodeBoundedJpeg(FrameView{nullptr, w * 4, w, h, PixelFormat::BGRA, 0, 0}));
    requireFailed(encodeBoundedJpeg(FrameView{pixels.data(), w * 4, w, h, PixelFormat::BGRA, 1, 0}));
    requireFailed(encodeBoundedJpeg(FrameView{pixels.data(), w * 4, w, h, PixelFormat::BGRA, 0, 1}));
    requireFailed(encodeBoundedJpeg(FrameView{pixels.data(), w * 4, 0, h, PixelFormat::BGRA, 0, 0}));
    requireFailed(encodeBoundedJpeg(FrameView{pixels.data(), w * 4, w, 0, PixelFormat::BGRA, 0, 0}));
    requireFailed(encodeBoundedJpeg(FrameView{pixels.data(), w * 4, -1, h, PixelFormat::BGRA, 0, 0}));
    requireFailed(encodeBoundedJpeg(FrameView{pixels.data(), w * 4, w, -1, PixelFormat::BGRA, 0, 0}));
    requireFailed(
        encodeBoundedJpeg(FrameView{pixels.data(), 65536 * 4, 65536, h, PixelFormat::BGRA, 0, 0}));
    requireFailed(
        encodeBoundedJpeg(FrameView{pixels.data(), w * 4, w, 65536, PixelFormat::BGRA, 0, 0}));
    requireFailed(encodeBoundedJpeg(FrameView{pixels.data(), w * 4 - 4, w, h, PixelFormat::BGRA, 0, 0}));
    requireFailed(encodeBoundedJpeg(valid, 0));
    requireFailed(encodeBoundedJpeg(valid, 101));
    requireFailed(encodeBoundedJpeg(valid, default_jpeg_quality, 1023));
  }

  {
    const std::vector<uint8_t> wide_pixels(size_t(65501) * 4u, 128);
    const FrameView too_wide{wide_pixels.data(), 65501 * 4, 65501, 1, PixelFormat::BGRA, 0, 0};
    require(encodeBoundedJpeg(too_wide).state == JpegEncodeState::failed,
            "width 65501 must fail");
    const FrameView too_tall{wide_pixels.data(), 4, 1, 65501, PixelFormat::BGRA, 0, 0};
    require(encodeBoundedJpeg(too_tall).state == JpegEncodeState::failed,
            "height 65501 must fail");
    const FrameView max_wide{wide_pixels.data(), 65500 * 4, 65500, 1, PixelFormat::BGRA, 0, 0};
    const auto res = encodeBoundedJpeg(max_wide);
    require(res.ok() && res.state == JpegEncodeState::encoded && res.width == 65500 &&
                res.height == 1,
            "65500x1 frame should encode");
    requireJfif(parseJpeg(res.jpeg), 65500, 1);
  }

  {
    const int w = 640, h = 360;
    const std::vector<uint8_t> pixels(size_t(w) * size_t(h) * 4u, 128);
    const FrameView view{pixels.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const size_t max_bytes = 1600;
    const auto res = encodeBoundedJpeg(view, default_jpeg_quality, max_bytes);
    require(res.state == JpegEncodeState::encoded_scaled,
            "flat 16:9 frame should scale to fit budget");
    require(res.jpeg.size() <= max_bytes, "scaled JPEG exceeded max_bytes");
    require(res.height < 240, "downscale must not clamp to the old 320x240 floor");
    const double aspect = double(res.width) / double(res.height);
    require(aspect > 16.0 / 9.0 - 0.05 && aspect < 16.0 / 9.0 + 0.05,
            "downscale must preserve 16:9 aspect ratio");
    requireJfif(parseJpeg(res.jpeg), res.width, res.height);
  }

  {
    const int w = 1280, h = 720;
    const auto noise = makeNoiseBgra(w, h, 0x9e3779b97f4a7c15ULL);
    const FrameView view{noise.data(), w * 4, w, h, PixelFormat::BGRA, 0, 0};
    const size_t max_bytes = 16384;
    const auto res = encodeBoundedJpeg(view, 30, max_bytes);
    require(res.state == JpegEncodeState::encoded_scaled, "noise frame should scale to fit budget");
    require(res.jpeg.size() <= max_bytes, "scaled JPEG exceeded max_bytes");
    require(res.width < w && res.height < h, "scaled JPEG dimensions must shrink");
    requireJfif(parseJpeg(res.jpeg), res.width, res.height);
  }

  {
    const int w = 16, h = 16;
    const int stride = w * 4 + 16;
    std::vector<uint8_t> pixels(size_t(stride) * size_t(h), 0x7f);
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        const bool white = (((x / 8) + (y / 8)) & 1) != 0;
        const uint8_t v = white ? 255 : 0;
        uint8_t* p = pixels.data() + size_t(y) * size_t(stride) + size_t(x) * 4u;
        p[0] = v;
        p[1] = v;
        p[2] = v;
        p[3] = 255;
      }
    }
    const FrameView view{pixels.data(), stride, w, h, PixelFormat::BGRA, 0, 0};
    const auto res = encodeBoundedJpeg(view, 100);
    require(res.ok() && res.state == JpegEncodeState::encoded && res.width == w && res.height == h,
            "golden quadrant frame should encode at quality 100");
    requireJfif(parseJpeg(res.jpeg), w, h);

    size_t sos = res.jpeg.size();
    for (size_t i = 0; i + 1 < res.jpeg.size(); ++i) {
      if (res.jpeg[i] == 0xff && res.jpeg[i + 1] == 0xda) {
        sos = i;
        break;
      }
    }
    require(sos + 14 < res.jpeg.size() - 2, "golden JPEG missing entropy scan");
    const size_t scan_begin = sos + 14;
    const size_t scan_end = res.jpeg.size() - 2;
    require(scan_end > scan_begin, "golden entropy scan is empty");
    const std::vector<uint8_t> expected_scan = {
        0xff, 0x00, 0x3f, 0xfa, 0xff, 0x00, 0x7f,
        0x8a, 0x2b, 0xfc, 0x01, 0xe8, 0x03,
    };
    require(scan_end - scan_begin == expected_scan.size(),
            "golden entropy scan length mismatch");
    for (size_t i = 0; i < expected_scan.size(); ++i) {
      require(res.jpeg[scan_begin + i] == expected_scan[i],
              "golden entropy scan bytes mismatch");
    }
    int stuffed = 0;
    for (size_t i = scan_begin; i < scan_end; ++i) {
      if (res.jpeg[i] != 0xff) continue;
      require(i + 1 < scan_end && res.jpeg[i + 1] == 0x00,
              "unstuffed 0xFF marker in entropy scan");
      stuffed++;
      ++i;
    }
    require(stuffed >= 1, "expected byte stuffing in golden entropy scan");
  }

  std::puts("jpeg encode checks passed");
  return 0;
}
