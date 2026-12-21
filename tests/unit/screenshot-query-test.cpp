#include "core/image-scale.hpp"
#include "core/screenshot-query.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace {
using Args = std::vector<std::pair<std::string, std::string>>;

void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "screenshot-query-test failed: %s\n", message);
    std::exit(1);
  }
}

bool parse(const Args& args, relay::CropRect& rect, std::string& error, double scale_x = 2.0,
           double scale_y = 2.0) {
  return relay::parseRegionQuery(args, scale_x, scale_y, 3024, 1964, rect, error);
}

std::vector<uint8_t> stripedBgra(int width, int height) {
  std::vector<uint8_t> pixels(size_t(width) * size_t(height) * 4u);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      const uint8_t value = (x & 1) ? 255 : 0;
      uint8_t* pixel = pixels.data() + (size_t(y) * size_t(width) + size_t(x)) * 4u;
      pixel[0] = value;
      pixel[1] = value;
      pixel[2] = value;
      pixel[3] = 255;
    }
  }
  return pixels;
}

std::vector<uint8_t> scaleBgra(const std::vector<uint8_t>& src, int src_w, int src_h, int dst_w, int dst_h) {
  std::vector<uint8_t> dst(size_t(dst_w) * size_t(dst_h) * 4u, 0);
  relay::scaleWeightedRgbaFrame(src.data(), src_w * 4, src_w, src_h, dst.data(), dst_w * 4, dst_w, dst_h);
  return dst;
}
}  // namespace

int main() {
  relay::CropRect rect;
  std::string error;

  require(parse({}, rect, error), "a bare request is valid");
  require(rect.x == 0 && rect.y == 0 && rect.width == 3024 && rect.height == 1964, "a bare request is the whole frame");

  require(parse({{"x", "20"}, {"y", "40"}, {"w", "1120"}, {"h", "720"}, {"units", "pt"}}, rect, error),
          "a point region is valid");
  require(rect.x == 40 && rect.y == 80 && rect.width == 2240 && rect.height == 1440, "points convert at 2x");

  require(parse({{"x", "0"}, {"y", "10"}, {"w", "1120"}, {"h", "190"}, {"units", "pt"}}, rect, error, 2.0, 1.99),
          "a point region with non-uniform scale is valid");
  require(rect.x == 0 && rect.y == 20 && rect.width == 2240 && rect.height == 378,
          "x uses the horizontal scale and y uses the vertical one");

  require(parse({{"x", "20"}, {"y", "40"}, {"w", "1120"}, {"h", "720"}}, rect, error), "units default to px");
  require(rect.x == 20 && rect.width == 1120 && rect.height == 720, "px region stays in pixels");

  require(parse({{"x", "0"}, {"y", "0"}, {"w", "3024"}, {"h", "1964"}}, rect, error), "the whole frame by px");
  require(rect.width == 3024 && rect.height == 1964, "whole frame px");

  require(!parse({{"x", "20"}, {"y", "40"}, {"w", "1120"}}, rect, error), "a missing side is invalid");
  require(error == "x, y, w and h are required together", "missing side message");
  require(!parse({{"x", "-1"}, {"y", "0"}, {"w", "10"}, {"h", "10"}}, rect, error), "a negative origin is invalid");
  require(!parse({{"x", "0"}, {"y", "0"}, {"w", "0"}, {"h", "10"}}, rect, error), "a zero width is invalid");
  require(!parse({{"x", "3000"}, {"y", "0"}, {"w", "100"}, {"h", "10"}}, rect, error), "a region past the edge is invalid");
  require(!parse({{"x", "0"}, {"y", "0"}, {"w", "11"}, {"h", "10"}}, rect, error), "an odd width is invalid");
  require(!parse({{"x", "0"}, {"y", "0"}, {"w", "10"}, {"h", "10"}, {"units", "mm"}}, rect, error), "unknown units are invalid");
  require(error == "units must be px or pt", "units message");
  require(parse({{"x", "0"}, {"y", "0"}, {"w", "1"}, {"h", "1"}, {"units", "pt"}}, rect, error), "a one-point region at 2x is two px");
  require(rect.width == 2 && rect.height == 2, "one point at 2x is two pixels");

  relay::CropRect single;
  std::string single_error;
  require(!relay::parseRegionQuery({{"x", "0"}, {"y", "0"}, {"w", "1"}, {"h", "1"}}, 1.0, 1.0, 100, 100, single,
                                   single_error),
          "odd 1x region is refused");

  require(parse({{"window", "42"}, {"x", "0"}, {"y", "0"}, {"w", "10"}, {"h", "10"}, {"isolated", "1"}}, rect, error),
          "unrelated keys are ignored");

  relay::ScreenshotOptions options;

  require(relay::parseScreenshotOptions({}, options), "bare screenshot options are valid");
  require(options.format == relay::ScreenshotFormat::png, "format defaults to png");
  require(options.max_width == 0, "width defaults to the source width");
  require(options.quality == relay::default_jpeg_quality, "quality defaults to the JPEG default");

  require(std::string(relay::screenshotContentType(relay::ScreenshotFormat::png)) == "image/png",
          "png content type");
  require(std::string(relay::screenshotContentType(relay::ScreenshotFormat::jpeg)) == "image/jpeg",
          "jpeg content type");

  require(relay::parseScreenshotOptions({{"width", "1024"}, {"format", "jpeg"}, {"quality", "55"}}, options),
          "a jpeg screenshot with width and quality is valid");
  require(options.format == relay::ScreenshotFormat::jpeg, "format parses jpeg");
  require(options.max_width == 1024, "width parses as max_width");
  require(options.quality == 55, "quality parses");

  require(!relay::parseScreenshotOptions({{"format", "jpg"}}, options), "jpg is rejected");
  require(relay::parseScreenshotOptions({{"format", "jpeg"}}, options), "jpeg is accepted");
  require(options.format == relay::ScreenshotFormat::jpeg && options.max_width == 0 &&
              options.quality == relay::default_jpeg_quality,
          "a new parse resets absent width and quality to defaults");

  require(relay::parseScreenshotOptions({{"width", "1024"}}, options),
          "width without format is valid");
  require(options.format == relay::ScreenshotFormat::png, "width alone keeps png");
  require(options.max_width == 1024, "width alone sets max_width");
  require(options.quality == relay::default_jpeg_quality, "width alone keeps the default quality");

  require(relay::parseScreenshotOptions({{"format", "png"}, {"width", "16384"}}, options),
          "an explicit png with the maximum width is valid");
  require(options.format == relay::ScreenshotFormat::png && options.max_width == 16384,
          "png with maximum width parses");
  require(relay::parseScreenshotOptions({{"width", "1"}}, options), "the minimum width is valid");
  require(options.max_width == 1, "width 1 parses");

  require(relay::parseScreenshotOptions({{"format", "jpeg"}, {"quality", "1"}}, options),
          "the minimum JPEG quality is valid");
  require(options.quality == 1, "quality 1 parses");
  require(relay::parseScreenshotOptions({{"quality", "100"}, {"format", "jpeg"}}, options),
          "the maximum JPEG quality is valid when format follows quality");
  require(options.quality == 100 && options.format == relay::ScreenshotFormat::jpeg,
          "quality 100 parses regardless of key order");

  require(relay::parseScreenshotOptions({{"format", "jpeg"},
                                         {"width", "800"},
                                         {"x", "0"},
                                         {"y", "0"},
                                         {"w", "10"},
                                         {"h", "10"},
                                         {"units", "px"},
                                         {"window", "42"},
                                         {"isolated", "1"}},
                                        options),
          "unrelated keys are ignored by option parsing");
  require(options.format == relay::ScreenshotFormat::jpeg && options.max_width == 800 &&
              options.quality == relay::default_jpeg_quality,
          "unrelated keys do not change screenshot options");

  require(!relay::parseScreenshotOptions({{"format", "webp"}}, options),
          "an unknown format is rejected");
  require(!relay::parseScreenshotOptions({{"format", ""}}, options),
          "an empty format is rejected");

  require(!relay::parseScreenshotOptions({{"width", "0"}}, options), "a zero width is rejected");
  require(!relay::parseScreenshotOptions({{"width", "-1"}}, options),
          "a negative width is rejected");
  require(!relay::parseScreenshotOptions({{"width", "abc"}}, options), "a text width is rejected");
  require(!relay::parseScreenshotOptions({{"width", "16385"}}, options),
          "a width above the maximum is rejected");
  require(!relay::parseScreenshotOptions({{"width", ""}}, options), "an empty width is rejected");
  require(!relay::parseScreenshotOptions({{"width", "123456"}}, options),
          "a width over five digits is rejected");

  require(!relay::parseScreenshotOptions({{"format", "jpeg"}, {"quality", "0"}}, options),
          "a zero quality is rejected");
  require(!relay::parseScreenshotOptions({{"format", "jpeg"}, {"quality", "101"}}, options),
          "a quality above the maximum is rejected");
  require(!relay::parseScreenshotOptions({{"format", "jpeg"}, {"quality", "-5"}}, options),
          "a negative quality is rejected");
  require(!relay::parseScreenshotOptions({{"format", "jpeg"}, {"quality", "abc"}}, options),
          "a text quality is rejected");

  require(!relay::parseScreenshotOptions({{"quality", "55"}}, options),
          "quality without jpeg is rejected");
  require(!relay::parseScreenshotOptions({{"format", "png"}, {"quality", "55"}}, options),
          "quality with png is rejected");
  require(!relay::parseScreenshotOptions({{"quality", "55"}, {"format", "png"}}, options),
          "quality before png is rejected");

  require(!relay::parseScreenshotOptions({{"format", "jpeg"}, {"format", "png"}}, options),
          "a duplicate format is rejected");
  require(!relay::parseScreenshotOptions({{"width", "100"}, {"width", "200"}}, options),
          "a duplicate width is rejected");
  require(!relay::parseScreenshotOptions({{"format", "jpeg"}, {"quality", "50"}, {"quality", "60"}}, options),
          "a duplicate quality is rejected");

  require(relay::parseScreenshotOptions({{"format", "jpeg"}}, options),
          "a valid request parses after a rejected one");
  require(options.format == relay::ScreenshotFormat::jpeg && options.max_width == 0 &&
              options.quality == relay::default_jpeg_quality,
          "a valid parse resets options");

  int dst_width = 0;
  int dst_height = 0;
  require(relay::scaledScreenshotSize(1920, 1080, 1024, dst_width, dst_height), "a wider frame is scaled");
  require(dst_width == 1024 && dst_height == 576, "1920x1080 to max_width 1024 is 1024x576");
  require(!relay::scaledScreenshotSize(800, 600, 1024, dst_width, dst_height),
          "a narrower frame is not scaled");
  require(dst_width == 800 && dst_height == 600, "800x600 at max_width 1024 stays 800x600");
  require(!relay::scaledScreenshotSize(1920, 1080, 0, dst_width, dst_height),
          "a zero max_width is not scaled");
  require(dst_width == 1920 && dst_height == 1080, "a zero max_width keeps the source size");
  require(!relay::scaledScreenshotSize(1920, 1080, 1920, dst_width, dst_height),
          "max_width equal to the source width is not scaled");
  require(dst_width == 1920 && dst_height == 1080, "an equal max_width keeps the source size");
  require(!relay::scaledScreenshotSize(0, 1080, 1024, dst_width, dst_height),
          "a zero source width is not scaled");
  require(dst_width == 0 && dst_height == 1080, "an invalid source keeps its size");
  require(!relay::scaledScreenshotSize(1920, 0, 1024, dst_width, dst_height),
          "a zero source height is not scaled");
  require(dst_width == 1920 && dst_height == 0, "a zero source height keeps its size");

  require(relay::scaledScreenshotSize(4096, 1, 100, dst_width, dst_height),
          "a very wide frame is scaled");
  require(dst_width == 100 && dst_height == 1, "a scaled height clamps to at least one pixel");
  require(relay::scaledScreenshotSize(3, 1, 1, dst_width, dst_height), "a tiny wide frame is scaled");
  require(dst_width == 1 && dst_height == 1, "a tiny wide frame clamps height to one");
  require(relay::scaledScreenshotSize(2, 1000, 1, dst_width, dst_height), "a very tall frame is scaled");
  require(dst_width == 1 && dst_height == 500, "a tall frame scales proportionally");

  const auto stripes_4x2 = stripedBgra(4, 2);
  require(scaleBgra(stripes_4x2, 4, 2, 4, 2) == stripes_4x2, "a 1:1 scale preserves pixels");

  const auto scaled_3x2 = scaleBgra(stripes_4x2, 4, 2, 3, 2);
  const uint8_t expected_columns[3] = {64, 128, 191};
  for (int y = 0; y < 2; ++y) {
    for (int x = 0; x < 3; ++x) {
      const uint8_t* pixel = scaled_3x2.data() + (size_t(y) * 3u + size_t(x)) * 4u;
      require(pixel[0] == expected_columns[x] && pixel[1] == expected_columns[x] &&
                  pixel[2] == expected_columns[x] && pixel[3] == 255,
              "4x2 to 3x2 uses exact fractional overlap weights");
    }
  }

  const auto scaled_2x1 = scaleBgra(stripes_4x2, 4, 2, 2, 1);
  for (int x = 0; x < 2; ++x) {
    const uint8_t* pixel = scaled_2x1.data() + size_t(x) * 4u;
    require(pixel[0] == 128 && pixel[1] == 128 && pixel[2] == 128 && pixel[3] == 255,
            "2:1 scaling computes the exact average");
  }

  std::puts("screenshot query checks passed");
  return 0;
}
