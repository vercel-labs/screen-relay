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

  std::puts("screenshot query checks passed");
  return 0;
}
