#pragma once

#include "core/capture-telemetry.hpp"

namespace relay {
namespace macos {
/** Delivered-frame statistics of the shared capture; empty when capture is not running. */
/** Stops the shared capture and drops it, so the next capture source starts a new stream (tier 2). */
void resetCapture();
TelemetrySnapshot captureTelemetry();
/** Active-burst statistics over the last `seconds`, for the recovery evaluation. */
CaptureTelemetry::WindowStats captureWindow(double seconds);
/** Whether the logged-in GUI session is locked. */
bool screenLocked();
/** Percentage of host CPU time spent idle since the previous call; 100 on the first call. */
double hostCpuIdlePercent();
/** Holds a PreventUserIdleDisplaySleep assertion for the process lifetime. */
bool holdDisplaySleepAssertion();
void releaseDisplaySleepAssertion();
}  // namespace macos
}  // namespace relay
