#include "core/clip-id.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "clip-id-test failed: %s\n", message);
    std::exit(1);
  }
}
}  // namespace

int main() {
  const uint8_t bytes[] = {0x00, 0x0f, 0xab, 0xff};
  const std::string id = relay::clipId(bytes, sizeof(bytes));
  require(id == "clip-000fabff", "hex encoding");
  require(id.rfind("clip-", 0) == 0, "clip prefix");
  const uint8_t other[] = {0x00, 0x0f, 0xab, 0xfe};
  require(relay::clipId(other, sizeof(other)) != id, "different bytes give a different id");
  const uint8_t sixteen[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  require(relay::clipId(sixteen, sizeof(sixteen)).size() == 5 + 32, "sixteen bytes give a long id");
  std::puts("clip id checks passed");
  return 0;
}
