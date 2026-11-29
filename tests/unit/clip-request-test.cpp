#include "core/clip-request.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "clip-request-test failed: %s\n", message);
    std::exit(1);
  }
}

bool parse(const std::string& body, relay::ClipRequest& request) {
  std::string error;
  return relay::parseClipRequest(body, request, error);
}
}  // namespace

int main() {
  relay::ClipRequest request;
  require(parse(R"({"rect":{"x":20,"y":40,"w":1120,"h":720},"duration_ms":15000,"codec":"hevc","bitrate_bps":3000000})", request),
          "a full rect request parses");
  require(request.rect.x == 20 && request.rect.y == 40 && request.rect.width == 1120 && request.rect.height == 720,
          "rect values");
  require(request.duration_ms == 15000 && request.codec == "hevc" && request.bitrate_bps == 3000000, "options");

  require(parse(R"({"rect":{"x":0,"y":0,"w":3024,"h":1964}})", request), "defaults parse");
  require(request.duration_ms == 10000 && request.codec == "h264" && request.bitrate_bps == 20000000, "default values");
  require(request.window == 0, "a rect request has no window");

  require(parse(R"({"window":1234,"duration_ms":5000})", request), "a window request parses");
  require(request.window == 1234 && request.rect.empty(), "window id");

  require(!parse(R"({"rect":{"x":0,"y":0,"w":10,"h":10},"codec":"av1"})", request), "an unknown codec is rejected");
  require(!parse(R"({"rect":{"x":0,"y":0,"w":10,"h":10},"duration_ms":99})", request), "a short duration is rejected");
  require(!parse(R"({"rect":{"x":0,"y":0,"w":10,"h":10},"duration_ms":120001})", request), "a long duration is rejected");
  require(!parse(R"({"rect":{"x":0,"y":0,"w":10,"h":10},"bitrate_bps":249999})", request), "a low bitrate is rejected");
  require(!parse(R"({"rect":{"x":0,"y":0,"w":10,"h":10},"bitrate_bps":100000001})", request), "a high bitrate is rejected");
  require(!parse(R"({"rect":{"x":0,"y":0,"w":10}})", request), "a rect without a height is rejected");
  require(!parse(R"({"rect":{"x":-1,"y":0,"w":10,"h":10}})", request), "a negative origin is rejected");
  require(!parse(R"({"rect":{"x":0,"y":0,"w":0,"h":10}})", request), "an empty rect is rejected");
  require(!parse(R"({"window":5,"rect":{"x":0,"y":0,"w":10,"h":10}})", request), "a window and rect together are rejected");
  require(!parse(R"({"window":0})", request), "window zero is rejected");
  require(!parse("", request), "an empty body is rejected");

  std::puts("clip request checks passed");
  return 0;
}
