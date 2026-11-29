#pragma once

#include <string>

namespace relay {
/**
 * Errors that retrying cannot fix: missing screen-recording permission or entitlements, and a capture the user
 * stopped. Everything else is treated as recoverable.
 */
inline bool terminalCaptureError(const std::string& error) {
  if (error.empty()) return false;
  if (error.find("permission") != std::string::npos || error.find("Permission") != std::string::npos) return true;
  // ScreenCaptureKit's SCError codes for a declined or unauthorised start and a user-stopped stream.
  for (const char* code : {"(-3801)", "(-3803)", "(-3817)"})
    if (error.find(code) != std::string::npos) return true;
  return false;
}
/** Physical display changes that must not be retried onto another display. */
inline bool displayIdentityError(const std::string& error) {
  return error.find("The display changed from ") != std::string::npos ||
         error.find("or moved; restart relay to stream it") != std::string::npos ||
         error.find("not found; online displays:") != std::string::npos;
}
}  // namespace relay
