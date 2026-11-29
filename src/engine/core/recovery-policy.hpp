#pragma once

#include <deque>
#include <string>

namespace relay {
enum class RecoveryStatus { healthy, degraded, recovering, reboot_recommended };

/** What the engine should do after evaluating one health window. */
struct RecoveryDecision {
  RecoveryStatus status = RecoveryStatus::healthy;
  int tier = 0;
  std::string reason;
};

/**
 * Decides whether to recreate the stream (tier 1), the owned display (tier 2), or advise a reboot (tier 3).
 * Idle desktops and busy hosts never trigger recovery: only two consecutive active windows below the rate
 * floor, or a recoverable stream failure, do. Tier 1 is capped at two attempts per 30 minutes, and tier 2 at
 * one per six hours.
 */
class RecoveryPolicy {
 public:
  struct Settings {
    double fps_floor = 55.0;
    double dt_p95_ceiling_ms = 24.0;
    double window_s = 15.0;
    int min_frames = 150;
    int tier1_max = 2;
    double tier1_window_s = 1800.0;
    double tier1_cooldown_s = 60.0;
    double tier2_cooldown_s = 6.0 * 3600.0;
  };

  RecoveryPolicy() = default;
  explicit RecoveryPolicy(Settings settings) : settings_(settings) {}

  const Settings& settings() const { return settings_; }

  /** Evaluates one window. `owned_virtual` is whether tier 2 can recreate a display this engine owns. */
  RecoveryDecision evaluate(bool screen_locked, bool cpu_saturated, bool recoverable_stream_failure,
                            bool owned_virtual, const double* active_fps, double dt_p95_ms, int samples,
                            double now_s) {
    if (screen_locked) return {RecoveryStatus::degraded, 0, "screen_locked"};
    if (cpu_saturated) return {RecoveryStatus::degraded, 0, "host_cpu_saturated"};
    if (reboot_) return {RecoveryStatus::reboot_recommended, 3, "reboot_recommended"};

    bool decay = false;
    if (active_fps && samples >= settings_.min_frames)
      decay = *active_fps < settings_.fps_floor || dt_p95_ms > settings_.dt_p95_ceiling_ms;
    if (decay) ++decay_windows_;
    else decay_windows_ = 0;

    if (recoverable_stream_failure || decay_windows_ >= 2) {
      if (stream_budget_left(now_s)) {
        if (!stream_cooldown_ready(now_s)) return {RecoveryStatus::degraded, 1, "stream_cooldown"};
        record_tier1(now_s);
        return {RecoveryStatus::recovering, 1, recoverable_stream_failure ? "stream_failed" : "fps_decay"};
      }
      if (owned_virtual && now_s - tier2_last_ >= settings_.tier2_cooldown_s) {
        tier2_last_ = now_s;
        tier1_times_.clear();
        decay_windows_ = 0;
        return {RecoveryStatus::recovering, 2, "fps_decay"};
      }
      reboot_ = true;
      return {RecoveryStatus::reboot_recommended, 3, "reboot_recommended"};
    }
    return {RecoveryStatus::healthy, 0, "healthy"};
  }

  void healthy() { decay_windows_ = 0; }
  bool reboot_advised() const { return reboot_; }
  /** Whether another tier-1 attempt fits in the 30-minute budget. */
  bool stream_budget_left(double now_s) const {
    int count = 0;
    for (const double at : tier1_times_)
      if (now_s - at <= settings_.tier1_window_s) ++count;
    return count < settings_.tier1_max;
  }
  /** Whether the cooldown since the last tier-1 attempt has elapsed. */
  bool stream_cooldown_ready(double now_s) const {
    return tier1_times_.empty() || now_s - tier1_times_.back() >= settings_.tier1_cooldown_s;
  }

 private:
  void record_tier1(double now_s) {
    while (!tier1_times_.empty() && now_s - tier1_times_.front() > settings_.tier1_window_s) tier1_times_.pop_front();
    tier1_times_.push_back(now_s);
    decay_windows_ = 0;
  }
  Settings settings_;
  std::deque<double> tier1_times_;
  double tier2_last_ = -1e12;
  int decay_windows_ = 0;
  bool reboot_ = false;
};
}  // namespace relay
