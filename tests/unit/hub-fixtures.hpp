#pragma once

#include "core/wait.hpp"
#include "server/stream-hub.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace hub_test {

struct FakeSourceState {
  relay::Wake wake;
  std::atomic<unsigned> captures{0};
  std::atomic<unsigned> consume_damage_calls{0};
  std::atomic<bool> damage_observe_enabled{false};
  std::atomic<uint8_t> shade{64};
  std::mutex damage_mutex;
  std::deque<relay::DamageReport> damage_reports;
  std::vector<relay::DamageRect> changed_rects;
  std::optional<relay::DamageReport> queue_after_consume;
  relay::DamageReport last_capture_damage;
  bool pending_local_damage = false;
  std::mutex observe_mutex;
  std::condition_variable observe_cv;
  bool block_next_observe_enable = false;
  bool observe_enable_gated = false;
  bool release_observe_enable = false;
  std::mutex capture_mutex;
  std::condition_variable capture_cv;
  bool block_next_full_capture = false;
  bool full_capture_blocked = false;
  bool release_full_capture = false;
  void damage() { wake.signal(); }
  void blockNextFullCapture() {
    std::lock_guard<std::mutex> lock(capture_mutex);
    block_next_full_capture = true;
    full_capture_blocked = false;
    release_full_capture = false;
  }
  bool waitFullCaptureBlocked(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
    std::unique_lock<std::mutex> lock(capture_mutex);
    return capture_cv.wait_for(lock, timeout, [&] { return full_capture_blocked; });
  }
  void releaseFullCapture() {
    std::lock_guard<std::mutex> lock(capture_mutex);
    release_full_capture = true;
    capture_cv.notify_all();
  }
  void blockNextObserveEnable() {
    std::lock_guard<std::mutex> lock(observe_mutex);
    block_next_observe_enable = true;
    observe_enable_gated = false;
    release_observe_enable = false;
  }
  bool waitObserveEnableGated(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
    std::unique_lock<std::mutex> lock(observe_mutex);
    return observe_cv.wait_for(lock, timeout, [&] { return observe_enable_gated; });
  }
  void releaseObserveEnable() {
    std::lock_guard<std::mutex> lock(observe_mutex);
    release_observe_enable = true;
    observe_cv.notify_all();
  }
  void pushDamage(relay::DamageKind kind, std::vector<relay::DamageRect> rects = {}) {
    std::lock_guard<std::mutex> lock(damage_mutex);
    damage_reports.push_back({kind, std::move(rects)});
  }
  void queueDamageOnConsume(relay::DamageKind kind, std::vector<relay::DamageRect> rects = {}) {
    std::lock_guard<std::mutex> lock(damage_mutex);
    queue_after_consume = relay::DamageReport{kind, std::move(rects)};
  }
  void setChangedRects(std::vector<relay::DamageRect> rects) {
    std::lock_guard<std::mutex> lock(damage_mutex);
    changed_rects = std::move(rects);
  }
};

class FakeSource final : public relay::CaptureSource {
 public:
  explicit FakeSource(std::shared_ptr<FakeSourceState> state) : state_(std::move(state)), pixels_(640 * 360 * 4) {}
  relay::WaitHandle fd() const override { return state_->wake.handle(); }
  std::pair<int, int> dimensions() const override { return {640, 360}; }
  bool drainDamage() override {
    const bool signaled = state_->wake.consume();
    std::lock_guard<std::mutex> lock(state_->damage_mutex);
    const bool local = state_->pending_local_damage;
    state_->pending_local_damage = false;
    return signaled || local;
  }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  bool cursorSupported() const override { return true; }
  std::optional<relay::CursorImage> cursor(bool force) override {
    if (!force) return std::nullopt;
    return relay::CursorImage{1, 1, 0, 0, {0x12, 0x34, 0x56, 0xff}};
  }
  bool changedRects(std::vector<relay::DamageRect>& rects) override {
    std::lock_guard<std::mutex> lock(state_->damage_mutex);
    if (state_->changed_rects.empty()) return false;
    rects = state_->changed_rects;
    return true;
  }
  void setDamageObserve(bool enabled) override {
    state_->damage_observe_enabled = enabled;
    std::unique_lock<std::mutex> lock(state_->observe_mutex);
    if (enabled && state_->block_next_observe_enable) {
      state_->block_next_observe_enable = false;
      state_->observe_enable_gated = true;
      state_->observe_cv.notify_all();
      state_->observe_cv.wait(lock, [&] { return state_->release_observe_enable; });
      state_->observe_enable_gated = false;
      state_->release_observe_enable = false;
    }
  }
  relay::DamageReport consumeDamage() override {
    ++state_->consume_damage_calls;
    std::lock_guard<std::mutex> lock(state_->damage_mutex);
    relay::DamageReport report;
    if (!state_->damage_reports.empty()) {
      report = std::move(state_->damage_reports.front());
      state_->damage_reports.pop_front();
    }
    if (state_->queue_after_consume) {
      if (report.kind == relay::DamageKind::none) {
        report = std::move(*state_->queue_after_consume);
      } else {
        state_->damage_reports.push_back(std::move(*state_->queue_after_consume));
        state_->pending_local_damage = true;
      }
      state_->queue_after_consume.reset();
    }
    return report;
  }
  relay::FrameView captureChanged(bool full) override {
    if (full) {
      std::unique_lock<std::mutex> lock(state_->capture_mutex);
      if (state_->block_next_full_capture) {
        state_->block_next_full_capture = false;
        state_->full_capture_blocked = true;
        state_->capture_cv.notify_all();
        state_->capture_cv.wait(lock, [&] { return state_->release_full_capture; });
        state_->full_capture_blocked = false;
        state_->release_full_capture = false;
      }
    }
    {
      std::lock_guard<std::mutex> lock(state_->damage_mutex);
      state_->last_capture_damage = {};
      if (full) {
        bool pending_full = false;
        for (const auto& report : state_->damage_reports) {
          if (report.kind == relay::DamageKind::full) {
            pending_full = true;
            break;
          }
        }
        if (pending_full) {
          state_->last_capture_damage = {relay::DamageKind::full, {}};
        } else if (!state_->changed_rects.empty()) {
          state_->last_capture_damage = {relay::DamageKind::rects, state_->changed_rects};
        } else {
          for (const auto& report : state_->damage_reports) {
            if (report.kind == relay::DamageKind::rects && !report.rects.empty()) {
              state_->last_capture_damage = report;
              break;
            }
          }
        }
      }
    }
    return capture();
  }
  relay::DamageReport captureDamage() override {
    std::lock_guard<std::mutex> lock(state_->damage_mutex);
    relay::DamageReport report = std::move(state_->last_capture_damage);
    state_->last_capture_damage = {};
    return report;
  }
  relay::FrameView capture() override {
    ++state_->captures;
    {
      std::lock_guard<std::mutex> lock(state_->damage_mutex);
      state_->damage_reports.clear();
    }
    const uint8_t value = state_->shade.load();
    for (size_t i = 0; i < pixels_.size(); i += 4) {
      pixels_[i] = value;
      pixels_[i + 1] = uint8_t(value + 30);
      pixels_[i + 2] = uint8_t(255 - value);
      pixels_[i + 3] = 255;
    }
    return {pixels_.data(), 640 * 4, 640, 360, relay::PixelFormat::BGRA};
  }

 private:
  std::shared_ptr<FakeSourceState> state_;
  std::vector<uint8_t> pixels_;
};

inline uint64_t nowUs() { return relay::steadyMicros(); }

inline bool waitPacket(relay::StreamHub& hub, const std::shared_ptr<relay::StreamHub::Subscriber>& sub,
                       relay::ViewerPacket& out,
                       std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    std::optional<relay::ViewerPacket> packet;
    std::optional<relay::CursorImage> cursor;
    bool failed = false, more = false;
    if (hub.popOutbound(sub, packet, cursor, failed, more) && packet) {
      out = std::move(*packet);
      return true;
    }
    if (failed) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

}
