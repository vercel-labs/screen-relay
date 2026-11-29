#include "core/capture-telemetry.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "capture-telemetry-test failed: %s\n", message);
    std::exit(1);
  }
}
bool near(double a, double b, double tolerance = 0.05) { return std::fabs(a - b) <= tolerance; }
}  // namespace

int main() {
  relay::CaptureTelemetry telemetry;
  telemetry.start(0.0);
  telemetry.complete(0.0);
  for (int i = 1; i <= 600; ++i) telemetry.complete(i / 60.0);  // 10 s at 60 Hz.

  auto snapshot = telemetry.snapshot(10.0);
  require(snapshot.active_samples_5s >= 295 && snapshot.active_samples_5s <= 301, "five-second sample count");
  require(snapshot.active_fps_5s && near(*snapshot.active_fps_5s, 60.0), "five-second rate");
  require(snapshot.active_fps_60s && near(*snapshot.active_fps_60s, 60.0), "sixty-second rate");
  require(snapshot.drops_gt25ms_60s == 0, "no drops at a steady rate");
  require(snapshot.idle_frames_60s == 0, "no idle frames");
  require(near(snapshot.dt_p50_ms, 16.667, 0.2) && snapshot.dt_max_ms < 17.0, "steady intervals");
  require(snapshot.total_complete == 601 && near(snapshot.stream_uptime_s, 10.0), "totals");

  // A 30 ms stall is one drop, and the burst continues.
  relay::CaptureTelemetry stalls;
  stalls.start(0.0);
  stalls.complete(0.0);
  stalls.complete(1 / 60.0);
  stalls.complete(1 / 60.0 + 0.030);
  snapshot = stalls.snapshot(0.1);
  require(snapshot.drops_gt25ms_60s == 1, "a 30 ms interval is a drop");
  require(snapshot.dt_max_ms > 29.0, "drop interval recorded");

  // Idle frames and long gaps start a new burst and are not counted as intervals.
  relay::CaptureTelemetry idle;
  idle.start(0.0);
  idle.complete(0.0);
  idle.complete(1 / 60.0);
  idle.idle(2 / 60.0);
  idle.complete(0.1);
  idle.complete(0.2);  // 100 ms gap, no Idle between, still one interval.
  snapshot = idle.snapshot(0.2);
  require(snapshot.active_samples_60s == 2, "the Idle frame ends the first burst and a new one starts");
  require(snapshot.idle_frames_60s == 1, "idle frames counted");
  require(!snapshot.active_fps_5s, "a short window reports no rate");

  // Intervals older than 60 s leave the window.
  relay::CaptureTelemetry expiring;
  expiring.start(0.0);
  for (int i = 0; i <= 3600; ++i) expiring.complete(i / 60.0);
  require(expiring.snapshot(60.0).active_samples_60s > 3500, "a full minute is tracked");
  require(expiring.snapshot(130.0).active_samples_60s == 0, "old intervals expire");

  std::puts("capture telemetry checks passed");
  return 0;
}
