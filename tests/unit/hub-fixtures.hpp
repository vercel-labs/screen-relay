#pragma once

#include "core/wait.hpp"
#include "server/stream-hub.hpp"
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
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
  relay::DamageReport last_capture_damage;
  void damage() { wake.signal(); }
  void pushDamage(relay::DamageKind kind, std::vector<relay::DamageRect> rects = {}) {
    std::lock_guard<std::mutex> lock(damage_mutex);
    damage_reports.push_back({kind, std::move(rects)});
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
  bool drainDamage() override { return state_->wake.consume(); }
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
  void setDamageObserve(bool enabled) override { state_->damage_observe_enabled = enabled; }
  relay::DamageReport consumeDamage() override {
    ++state_->consume_damage_calls;
    std::lock_guard<std::mutex> lock(state_->damage_mutex);
    if (state_->damage_reports.empty()) return {};
    relay::DamageReport report = std::move(state_->damage_reports.front());
    state_->damage_reports.pop_front();
    return report;
  }
  relay::FrameView captureChanged(bool) override {
    {
      std::lock_guard<std::mutex> lock(state_->damage_mutex);
      state_->last_capture_damage = {};
      bool pending_full = false;
      for (const auto& report : state_->damage_reports) {
        if (report.kind == relay::DamageKind::full) { pending_full = true; break; }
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
