#pragma once

#include <algorithm>
#include <cmath>
#include <deque>
#include <optional>
#include <vector>

namespace relay {
/** Delivered-frame statistics over active bursts of Complete frames. */
struct TelemetrySnapshot {
  int active_samples_5s = 0;
  int active_samples_60s = 0;
  std::optional<double> active_fps_5s;
  std::optional<double> active_fps_60s;
  double dt_p50_ms = 0, dt_p95_ms = 0, dt_p99_ms = 0, dt_max_ms = 0;
  int drops_gt25ms_60s = 0;
  int idle_frames_60s = 0;
  long long total_complete = 0;
  double stream_uptime_s = 0;
};

/**
 * Tracks delivered inter-frame intervals on the capture queue. ScreenCaptureKit is damage-driven, so an
 * idle desktop produces Idle frames or long gaps; neither counts as a dropped frame, and both start a new
 * active burst instead of inflating the intervals.
 */
class CaptureTelemetry {
 public:
  /** Minimum complete intervals in a window before its rate is reported. */
  static constexpr int min_samples = 30;
  static constexpr double max_burst_gap_ms = 250.0;

  void start(double now_s) { reset(now_s); }

  void reset(double now_s) {
    intervals_.clear();
    idle_times_.clear();
    have_last_ = false;
    idle_since_last_ = false;
    started_at_ = now_s;
    last_complete_ = now_s;
    total_complete_ = 0;
  }

  /** Records a Complete frame. Only a frame that follows another Complete frame without an Idle in between,
   * and within max_burst_gap_ms, contributes an interval. */
  void complete(double now_s) {
    if (have_last_ && !idle_since_last_) {
      const double dt = (now_s - last_complete_) * 1000.0;
      if (dt > 0 && dt <= max_burst_gap_ms) {
        intervals_.push_back({now_s, dt, dt > 25.0});
        while (!intervals_.empty() && now_s - intervals_.front().t > 61.0) intervals_.pop_front();
      }
    }
    ++total_complete_;
    last_complete_ = now_s;
    have_last_ = true;
    idle_since_last_ = false;
  }

  void idle(double now_s) {
    idle_since_last_ = true;
    idle_times_.push_back(now_s);
    while (!idle_times_.empty() && now_s - idle_times_.front() > 61.0) idle_times_.pop_front();
  }

  struct WindowStats {
    int samples = 0;
    std::optional<double> fps;
    double p95_ms = 0;
    int drops = 0;
  };

  /** Statistics over the last `seconds`, used by the recovery evaluation. */
  WindowStats window(double now_s, double seconds) const {
    WindowStats stats;
    std::vector<double> values;
    for (auto it = intervals_.rbegin(); it != intervals_.rend(); ++it) {
      if (now_s - it->t > seconds) break;
      values.push_back(it->dt);
      if (it->drop) ++stats.drops;
    }
    stats.samples = int(values.size());
    if (stats.samples >= min_samples) stats.fps = rate(values);
    if (!values.empty()) {
      std::sort(values.begin(), values.end());
      stats.p95_ms = percentile(values, 0.95);
    }
    return stats;
  }

  TelemetrySnapshot snapshot(double now_s) const {
    TelemetrySnapshot snapshot;
    snapshot.total_complete = total_complete_;
    snapshot.stream_uptime_s = now_s - started_at_;
    std::vector<double> intervals_5s, intervals_60s;
    for (auto it = intervals_.rbegin(); it != intervals_.rend(); ++it) {
      const double age = now_s - it->t;
      if (age > 60.0) break;
      intervals_60s.push_back(it->dt);
      if (it->drop) ++snapshot.drops_gt25ms_60s;
      if (age <= 5.0) intervals_5s.push_back(it->dt);
    }
    for (auto it = idle_times_.rbegin(); it != idle_times_.rend(); ++it) {
      if (now_s - *it > 60.0) break;
      ++snapshot.idle_frames_60s;
    }
    snapshot.active_samples_5s = int(intervals_5s.size());
    snapshot.active_samples_60s = int(intervals_60s.size());
    if (snapshot.active_samples_5s >= min_samples) snapshot.active_fps_5s = rate(intervals_5s);
    if (snapshot.active_samples_60s >= min_samples) snapshot.active_fps_60s = rate(intervals_60s);
    if (!intervals_60s.empty()) {
      std::sort(intervals_60s.begin(), intervals_60s.end());
      snapshot.dt_p50_ms = percentile(intervals_60s, 0.50);
      snapshot.dt_p95_ms = percentile(intervals_60s, 0.95);
      snapshot.dt_p99_ms = percentile(intervals_60s, 0.99);
      snapshot.dt_max_ms = intervals_60s.back();
    }
    return snapshot;
  }

 private:
  struct Interval {
    double t;
    double dt;
    bool drop;
  };
  static double rate(const std::vector<double>& values) {
    double sum = 0;
    for (const double value : values) sum += value;
    return 1000.0 / (sum / double(values.size()));
  }
  static double percentile(const std::vector<double>& sorted, double fraction) {
    const size_t index = std::min(sorted.size() - 1, size_t(std::lround(fraction * double(sorted.size() - 1))));
    return sorted[index];
  }
  std::deque<Interval> intervals_;
  std::deque<double> idle_times_;
  bool have_last_ = false, idle_since_last_ = false;
  double started_at_ = 0, last_complete_ = 0;
  long long total_complete_ = 0;
};
}  // namespace relay
