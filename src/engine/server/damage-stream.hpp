#pragma once

#include "core/capture-source.hpp"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace relay {

/// Thread-safe per-subscriber SSE queue for desktop damage events.
class DamageStream {
 public:
  static constexpr std::size_t max_subscribers = 8;
  static constexpr std::size_t max_queued_events = 32;
  static constexpr std::size_t max_wire_rects = 64;
  static constexpr std::int64_t keepalive_interval_us = 15000000;

  /// Registers a subscriber that owes a ready event; sets first_epoch on the 0 to 1 transition.
  std::uint64_t subscribe(int width, int height, std::uint64_t& first_epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    first_epoch = 0;
    if (subscribers_.size() >= max_subscribers) return 0;
    Subscriber sub;
    sub.id = ++next_id_;
    if (subscribers_.empty()) {
      ++epoch_;
      first_epoch = epoch_;
    }
    if (armed_) {
      sub.awaiting_ready = false;
      sub.ready_pending = true;
      sub.ready_width = armed_width_ > 0 ? armed_width_ : width;
      sub.ready_height = armed_height_ > 0 ? armed_height_ : height;
    } else {
      sub.awaiting_ready = true;
    }
    const std::uint64_t id = sub.id;
    subscribers_.push_back(std::move(sub));
    return id;
  }

  /// Marks observation armed for the epoch at the given surface size and queues ready frames for waiting subscribers.
  bool markArmed(std::uint64_t epoch, int width, int height) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (subscribers_.empty()) {
      armed_ = false;
      armed_width_ = 0;
      armed_height_ = 0;
      return false;
    }
    if (epoch != epoch_) return false;
    armed_ = true;
    armed_width_ = width;
    armed_height_ = height;
    bool queued = false;
    for (auto& sub : subscribers_) {
      if (!sub.awaiting_ready) continue;
      sub.awaiting_ready = false;
      sub.ready_pending = true;
      sub.ready_width = width;
      sub.ready_height = height;
      queued = true;
    }
    return queued;
  }

  /// Removes a subscriber; sets last_subscriber when the last one leaves and returns false for an unknown id.
  bool unsubscribe(std::uint64_t id, bool& last_subscriber) {
    std::lock_guard<std::mutex> lock(mutex_);
    last_subscriber = false;
    for (auto it = subscribers_.begin(); it != subscribers_.end(); ++it) {
      if (it->id != id) continue;
      subscribers_.erase(it);
      last_subscriber = subscribers_.empty();
      if (last_subscriber) {
        ++epoch_;
        armed_ = false;
        armed_width_ = 0;
        armed_height_ = 0;
      }
      return true;
    }
    return false;
  }

  /// Enqueues a damage event for every subscriber, coalescing into a full-surface tail when a queue is full.
  bool publish(const DamageEvent& event) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (event.kind == DamageKind::none || subscribers_.empty()) return false;
    if (armed_ && event.width > 0 && event.height > 0) {
      armed_width_ = event.width;
      armed_height_ = event.height;
    }
    DamageEvent normalized = event;
    if (normalized.kind == DamageKind::rects && normalized.rects.size() > max_wire_rects) {
      normalized.kind = DamageKind::full;
      normalized.rects.clear();
    }
    bool queued = false;
    for (auto& sub : subscribers_) {
      if (sub.awaiting_ready) continue;
      queued = true;
      if (sub.events.size() < max_queued_events) {
        sub.events.push_back(normalized);
      } else {
        sub.events.back() = DamageEvent{normalized.sequence, normalized.timestamp_us, normalized.width,
                                        normalized.height, DamageKind::full, {}};
      }
    }
    return queued;
  }

  /// Writes the next SSE payload for a subscriber, preferring ready, then queued damage, then keepalive.
  bool nextPayload(std::uint64_t id, std::string& out, bool& more_pending) {
    std::lock_guard<std::mutex> lock(mutex_);
    out.clear();
    more_pending = false;
    Subscriber* sub = find(id);
    if (!sub) return false;
    if (sub->ready_pending) {
      sub->ready_pending = false;
      out = formatReady(sub->ready_width, sub->ready_height);
    } else if (!sub->events.empty()) {
      DamageEvent event = std::move(sub->events.front());
      sub->events.pop_front();
      sub->keepalive_pending = false;
      out = formatDamage(event);
    } else if (sub->keepalive_pending) {
      sub->keepalive_pending = false;
      out = formatKeepalive();
    } else {
      return false;
    }
    more_pending = sub->ready_pending || !sub->events.empty() || sub->keepalive_pending;
    return true;
  }

  /// Marks a keepalive when the subscriber is idle with nothing ready or queued.
  bool markKeepalive(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    Subscriber* sub = find(id);
    if (!sub || sub->awaiting_ready || sub->ready_pending || !sub->events.empty()) return false;
    sub->keepalive_pending = true;
    return true;
  }

  /// Reports whether the subscriber still owes its first ready event.
  bool awaitingReady(std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Subscriber* sub = find(id);
    return sub && sub->awaiting_ready;
  }

  /// Reports whether the subscriber still owes any payload.
  bool hasPending(std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const Subscriber* sub = find(id);
    return sub && (sub->ready_pending || !sub->events.empty() || sub->keepalive_pending);
  }

  /// Drops every subscriber without emitting anything.
  void closeAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++epoch_;
    subscribers_.clear();
    armed_ = false;
    armed_width_ = 0;
    armed_height_ = 0;
  }

  /// Formats the SSE ready event carrying the stream dimensions.
  static std::string formatReady(int width, int height) {
    return "event: ready\ndata: {\"width\":" + std::to_string(width) + ",\"height\":" +
           std::to_string(height) + "}\n\n";
  }

  /// Formats the SSE damage event for an already-normalized event.
  static std::string formatDamage(const DamageEvent& event) {
    const bool full = event.kind == DamageKind::full;
    std::string payload = "id: " + std::to_string(event.sequence) + "\nevent: damage\ndata: {\"sequence\":" +
                          std::to_string(event.sequence) + ",\"timestamp_us\":" +
                          std::to_string(event.timestamp_us) + ",\"width\":" +
                          std::to_string(event.width) + ",\"height\":" +
                          std::to_string(event.height) + ",\"full\":" + (full ? "true" : "false") +
                          ",\"rects\":[";
    if (!full) {
      for (std::size_t i = 0; i < event.rects.size(); ++i) {
        if (i) payload += ',';
        const DamageRect& rect = event.rects[i];
        payload += "{\"x\":" + std::to_string(rect.x) + ",\"y\":" + std::to_string(rect.y) +
                   ",\"width\":" + std::to_string(rect.width) + ",\"height\":" +
                   std::to_string(rect.height) + "}";
      }
    }
    payload += "]}\n\n";
    return payload;
  }

  /// Formats the SSE keepalive comment frame.
  static std::string formatKeepalive() { return ": keepalive\n\n"; }

 private:
  struct Subscriber {
    std::uint64_t id = 0;
    int ready_width = 0;
    int ready_height = 0;
    bool awaiting_ready = false;
    bool ready_pending = false;
    bool keepalive_pending = false;
    std::deque<DamageEvent> events;
  };

  Subscriber* find(std::uint64_t id) {
    for (auto& sub : subscribers_) {
      if (sub.id == id) return &sub;
    }
    return nullptr;
  }

  const Subscriber* find(std::uint64_t id) const {
    for (const auto& sub : subscribers_) {
      if (sub.id == id) return &sub;
    }
    return nullptr;
  }

  mutable std::mutex mutex_;
  std::deque<Subscriber> subscribers_;
  std::uint64_t next_id_ = 0;
  std::uint64_t epoch_ = 0;
  bool armed_ = false;
  int armed_width_ = 0;
  int armed_height_ = 0;
};

}
