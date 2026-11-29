#pragma once

#include "core/virtual-display-spec.hpp"
#include <cstdint>
#include <string>

namespace relay {
namespace macos {
/** Whether this macOS version exposes the private CGVirtualDisplay classes the engine needs. */
bool virtualDisplayAvailable();
/**
 * Creates the one virtual display this process owns, applies its single 60 Hz mode once, and waits for
 * CoreGraphics to report the settled mode. Returns the display's CGDirectDisplayID, or 0 with `error` set.
 */
uint32_t createVirtualDisplay(const VirtualDisplaySpec& spec, std::string& error);
/** Releases the owned display. This is a process-shutdown path, not a recovery path. */
void destroyVirtualDisplay();
/**
 * Tier-2 recovery: creates a replacement display with the same geometry, then releases the old one. Returns
 * the new display ID, or 0 with `error` and the old display untouched. Valid only for an owned display.
 */
uint32_t replaceVirtualDisplay(std::string& error);
}  // namespace macos
}  // namespace relay
