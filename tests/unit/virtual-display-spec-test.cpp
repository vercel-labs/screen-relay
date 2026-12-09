#include "core/virtual-display-spec.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "virtual-display-spec-test failed: %s\n", message);
    std::exit(1);
  }
}

bool rejects(const std::string& text) {
  relay::VirtualDisplaySpec spec;
  std::string error;
  return !relay::parseVirtualDisplaySpec(text, spec, error) && !error.empty();
}

void accepts(const std::string& text, int width, int height, int scale) {
  relay::VirtualDisplaySpec spec;
  std::string error;
  require(relay::parseVirtualDisplaySpec(text, spec, error), (text + " must parse: " + error).c_str());
  require(spec.width == width && spec.height == height && spec.scale == scale, (text + " parsed to the wrong size").c_str());
  require(spec.pixelWidth() == width * scale && spec.pixelHeight() == height * scale, (text + " pixel size").c_str());
}
}  // namespace

int main() {
  accepts("1512x982@2x", 1512, 982, 2);
  accepts("1512x982", 1512, 982, 2);
  accepts("1280x720@1x", 1280, 720, 1);
  accepts("1280x720@1", 1280, 720, 1);
  accepts("1280x720@2", 1280, 720, 2);
  accepts("00320x0240@1x", 320, 240, 1);
  accepts("1920x1080@2x", 1920, 1080, 2);

  require(rejects(""), "an empty size must be rejected");
  require(rejects("1512"), "a size without x must be rejected");
  require(rejects("1512x"), "a size without height must be rejected");
  require(rejects("x982"), "a size without width must be rejected");
  require(rejects("abcx982"), "a non-numeric width must be rejected");
  require(rejects("1512x982@3x"), "a scale other than 1 or 2 must be rejected");
  require(rejects("1512x982@"), "an empty scale must be rejected");
  require(rejects("1512x982x2"), "trailing text must be rejected");
  require(rejects("100x90@1x"), "a size below 320x240 must be rejected");
  require(rejects("1001x982@1x"), "an odd pixel width must be rejected");
  require(rejects("2049x982@2x"), "a pixel axis above 4096 must be rejected");
  require(rejects("2049x2048@2x"), "a 4098-pixel axis must be rejected");
  require(rejects("2048x2048@2x"), "a 4096x4096 surface above the level 5.2 budget must be rejected");
  require(rejects("4096x2304@1x"), "a surface above the level 5.2 macroblock rate must be rejected");

  // 1001 points at 2x is 2002 pixels, and 2048 at 1x is 2048, so both are accepted.
  accepts("1001x982@2x", 1001, 982, 2);
  accepts("2048x2048@1x", 2048, 2048, 1);
  accepts("2048x1080@2x", 2048, 1080, 2);

  std::puts("virtual display spec checks passed");
  return 0;
}
