#include "core/capture-errors.hpp"
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "capture-errors-test failed: %s\n", message);
    std::exit(1);
  }
}
}  // namespace

int main() {
  require(relay::terminalCaptureError("Screen Recording permission is missing. In System Settings..."),
          "permission text is terminal");
  require(relay::terminalCaptureError("Screen capture stopped: The stream was stopped by the user (-3817)"),
          "a user-stopped stream is terminal");
  require(relay::terminalCaptureError("Starting screen capture: x (-3801)"), "a declined start is terminal");
  require(relay::terminalCaptureError("Starting screen capture: x (-3803)"), "missing entitlements are terminal");
  require(!relay::terminalCaptureError("Screen capture stopped: x (-3811)"), "an internal error is recoverable");
  require(!relay::terminalCaptureError("Screen capture stopped: x (-3814)"), "a missing display list is recoverable");
  require(!relay::terminalCaptureError("frame stride invalid"), "an invalid frame is recoverable");
  require(!relay::terminalCaptureError(""), "an empty error is not terminal");
  require(relay::displayIdentityError("The display changed from 3024x1964 to 1512x982 or moved; restart relay to stream it"),
          "a display change is an identity error");
  require(relay::displayIdentityError("Display 5 not found; online displays: 3 (1240x1240 points)"),
          "a missing pinned display is an identity error");
  require(!relay::displayIdentityError("frame stride invalid"), "an invalid frame is not an identity error");
  std::puts("capture error checks passed");
  return 0;
}
