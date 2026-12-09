#include "core/image-crop.hpp"
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "image-crop-test failed: %s\n", message);
    std::exit(1);
  }
}

relay::CropRect rect(int x, int y, int w, int h) { return {x, y, w, h}; }
}  // namespace

int main() {
  // A 4x3 BGRA frame with B = x, G = y, R = 7, A = 255.
  constexpr int width = 4, height = 3;
  constexpr size_t stride = size_t(width) * 4 + 8;  // Padding exercises the stride.
  std::vector<uint8_t> frame(stride * height, 0);
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width; ++x) {
      uint8_t* p = frame.data() + size_t(y) * stride + size_t(x) * 4;
      p[0] = uint8_t(x);
      p[1] = uint8_t(y);
      p[2] = 7;
      p[3] = 255;
    }

  require(relay::validCrop(rect(0, 0, 4, 3), width, height), "the whole frame is valid");
  require(relay::validCrop(rect(1, 1, 2, 1), width, height), "an interior rect is valid");
  require(!relay::validCrop(rect(0, 0, 0, 1), width, height), "a zero width is invalid");
  require(!relay::validCrop(rect(0, 0, 1, 0), width, height), "a zero height is invalid");
  require(!relay::validCrop(rect(-1, 0, 2, 1), width, height), "a negative origin is invalid");
  require(!relay::validCrop(rect(3, 0, 2, 1), width, height), "a rect past the right edge is invalid");
  require(!relay::validCrop(rect(0, 2, 1, 2), width, height), "a rect past the bottom edge is invalid");
  const int huge = std::numeric_limits<int>::max();
  require(!relay::validCrop(rect(huge, 0, huge, 1), width, height), "x + width must not overflow into a valid rect");
  require(!relay::validCrop(rect(0, huge, 1, huge), width, height), "y + height must not overflow into a valid rect");
  require(!relay::validCrop(rect(0, 0, huge, 1), width, height), "a huge width is invalid");
  const auto clamped = relay::pointsToPixels(huge, 0, 1, 1, 2.0);
  require(clamped.x == std::numeric_limits<int>::max() && clamped.width <= 0, "point conversion clamps instead of overflowing");

  const auto cropped = relay::cropBgra(frame.data(), stride, rect(1, 1, 2, 2));
  require(cropped.size() == 2 * 2 * 4, "crop size");
  require(cropped[0] == 1 && cropped[1] == 1 && cropped[2] == 7 && cropped[3] == 255, "first cropped pixel");
  require(cropped[4] == 2 && cropped[5] == 1, "second cropped pixel");
  require(cropped[8] == 1 && cropped[9] == 2, "third cropped pixel");
  require(cropped[12] == 2 && cropped[13] == 2, "fourth cropped pixel");

  const auto full = relay::cropBgra(frame.data(), stride, rect(0, 0, width, height));
  require(full.size() == size_t(width) * height * 4, "full crop size");

  require(relay::pointsToPixels(0, 0, 1120, 720, 2.0).width == 2240 &&
              relay::pointsToPixels(0, 0, 1120, 720, 2.0).height == 1440,
          "2x point conversion");
  require(relay::pointsToPixels(20, 40, 1120, 720, 2.0).x == 40 && relay::pointsToPixels(20, 40, 1120, 720, 2.0).y == 80,
          "2x point origin");
  // Adjacent rectangles meet exactly at the shared edge after rounding.
  const auto left = relay::pointsToPixels(0, 0, 11, 10, 1.5);
  const auto right = relay::pointsToPixels(11, 0, 9, 10, 1.5);
  require(left.x + left.width == right.x, "adjacent rects share an edge");
  require(relay::pointsToPixels(0, 0, 10, 10, 1.0).width == 10, "1x point conversion");

  std::puts("image crop checks passed");
  return 0;
}
