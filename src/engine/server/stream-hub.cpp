#include "stream-hub.hpp"
#include "core/capture-errors.hpp"
#include <algorithm>
#include <tuple>
#include <utility>

namespace relay {
namespace {
template <typename T>
T nextNonZero(T& value) {
  if (!++value) ++value;
  return value;
}

bool videoActive(ViewerState state) {
  return state == ViewerState::awaiting_idr || state == ViewerState::streaming || state == ViewerState::closing;
}

bool recoveryExhausted(RecoveryMode mode) {
  return mode == RecoveryMode::disabled_exhausted || mode == RecoveryMode::exhausted_external ||
         mode == RecoveryMode::exhausted_virtual;
}
}  // namespace

StreamHub::StreamHub(CaptureSettings settings, CaptureSourceFactory factory, WakeCallback wake,
                     EncoderFactories encoder_factories)
    : settings_(std::move(settings)), wake_(std::move(wake)),
      capture_([this](std::shared_ptr<const EncodedFrame> frame) { return onFrame(std::move(frame)); },
               settings_, std::move(factory),
               [this](uint32_t gen, CursorImage&& cursor) { onCursor(gen, std::move(cursor)); },
               std::move(encoder_factories),
               [this](int w, int h) { onResize(w, h); }) {}

StreamHub::~StreamHub() { stop(); }

bool StreamHub::start(std::string& error) {
  if (!capture_.start(error)) {
    std::lock_guard<std::mutex> lock(mutex_);
    state_ = HubState::failed;
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  state_ = HubState::idle;
  return true;
}

void StreamHub::setRecoveryMode(bool enabled, bool owned_virtual_display) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!enabled) {
    recovery_mode_ = recoveryExhausted(recovery_mode_) ? RecoveryMode::disabled_exhausted : RecoveryMode::disabled;
  } else if (recoveryExhausted(recovery_mode_)) {
    recovery_mode_ = owned_virtual_display ? RecoveryMode::exhausted_virtual : RecoveryMode::exhausted_external;
  } else {
    recovery_mode_ = owned_virtual_display ? RecoveryMode::active_virtual : RecoveryMode::active_external;
  }
}

void StreamHub::setRecoveryExhausted(bool exhausted) {
  std::lock_guard<std::mutex> lock(mutex_);
  switch (recovery_mode_) {
    case RecoveryMode::disabled:
      if (exhausted) recovery_mode_ = RecoveryMode::disabled_exhausted;
      break;
    case RecoveryMode::disabled_exhausted:
      if (!exhausted) recovery_mode_ = RecoveryMode::disabled;
      break;
    case RecoveryMode::active_external:
      if (exhausted) recovery_mode_ = RecoveryMode::exhausted_external;
      break;
    case RecoveryMode::active_virtual:
      if (exhausted) recovery_mode_ = RecoveryMode::exhausted_virtual;
      break;
    case RecoveryMode::exhausted_external:
      if (!exhausted) recovery_mode_ = RecoveryMode::active_external;
      break;
    case RecoveryMode::exhausted_virtual:
      if (!exhausted) recovery_mode_ = RecoveryMode::active_virtual;
      break;
  }
}

RecoveryMode StreamHub::recoveryMode() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return recovery_mode_;
}

bool StreamHub::recoverableFailureLocked(const std::string& error) const {
  const bool active = recovery_mode_ == RecoveryMode::active_external || recovery_mode_ == RecoveryMode::active_virtual;
  if (error.empty() || !active) return false;
  if (terminalCaptureError(error)) return false;
  if (displayIdentityError(error) && recovery_mode_ != RecoveryMode::active_virtual) return false;
  return true;
}

bool StreamHub::restart(std::string& error) {
  bool detach_audio = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (audio_backend_ && (audio_state_ == HubState::streaming || audio_state_ == HubState::failed)) {
      audio_state_ = HubState::idle;
      audio_error_.clear();
      clearAudioPendingLocked();
      bumpAudioRevisionLocked();
      detach_audio = true;
    }
  }
  if (detach_audio && audio_backend_) {
    audio_backend_->stopOutput();
    audio_pipeline_.resetOutput();
  }
  if (!capture_.restart(error)) return false;
  EncoderDirective directive;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t now = steadyMicros();
    bool has_video = false;
    for (auto& sub : subscribers_) {
      if (!sub || !videoActive(sub->state) || sub->failed) continue;
      has_video = true;
      if (sub->state == ViewerState::awaiting_idr) {
        sub->awaiting_idr_since_us = now;
        sub->keyframe_requested_us = now;
      }
    }
    if (state_ == HubState::failed) state_ = has_video ? HubState::streaming : HubState::idle;
    if (state_ == HubState::streaming && encoder_generation_) {
      active_driver_id_ = driverIdLocked(now);
      pushDriverFlowLocked(now, active_driver_id_, directive.flow_generation, directive.window,
                           directive.bitrate, directive.paused, directive.admit_until, directive.push_flow);
      directive.request_idr = true;
    }
    if (audio_backend_ && audio_state_ == HubState::failed) {
      audio_state_ = HubState::idle;
      audio_error_.clear();
      clearAudioPendingLocked();
      bumpAudioRevisionLocked();
    }
  }
  applyDirective(directive);
  if (audio_backend_) {
    refreshAudioCapabilities();
    reconcileAudioOutput();
  }
  if (wake_) wake_();
  return true;
}

void StreamHub::stop() {
  stopAudio();
  uint32_t old_gen = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    old_gen = state_ == HubState::streaming ? encoder_generation_ : 0;
    encoder_generation_ = 0;
    last_encoder_seq_ = 0;
    active_driver_id_ = 0;
    last_non_controller_idr_us_ = 0;
    input_owner_id_ = 0;
    for (auto& sub : subscribers_) {
      sub->state = ViewerState::disconnected;
      resetVideoLocked(*sub);
      sub->sinks = {};
    }
    subscribers_.clear();
    state_ = HubState::stopped;
  }
  if (old_gen) capture_.endSession(old_gen);
  capture_.stop();
}

void StreamHub::resetVideoLocked(Subscriber& sub) {
  sub.awaiting_idr_since_us = 0;
  sub.pending.clear();
  sub.pending_cursor.reset();
  sub.flow.reset();
  sub.wire_to_encoder_seq.clear();
}

bool StreamHub::healthyRtcOwnerLocked(const Subscriber& sub, uint64_t now_us) const {
  return sub.sinks.frame && sub.id == input_owner_id_ && sub.flow.acknowledged && !sub.flow.paused(now_us) &&
      !sub.flow.timedOut(now_us);
}

uint64_t StreamHub::driverIdLocked(uint64_t now_us) const {
  uint64_t healthy_rtc_owner = 0;
  uint64_t healthy_streaming_viewer = 0;
  uint64_t healthy_viewer = 0;
  uint64_t fallback_rtc = 0;
  uint64_t fallback_viewer = 0;
  for (const auto& sub : subscribers_) {
    if (!sub || !videoActive(sub->state) || sub->failed) continue;
    if (sub->sinks.frame) {
      if (!healthy_rtc_owner && healthyRtcOwnerLocked(*sub, now_us)) healthy_rtc_owner = sub->id;
      if (!fallback_rtc) fallback_rtc = sub->id;
    } else if (sub->id == input_owner_id_) {
      return sub->id;
    } else {
      if (!fallback_viewer) fallback_viewer = sub->id;
      const bool blocked = sub->flow.paused(now_us) || sub->flow.timedOut(now_us) ||
                           sub->flow.frames.size() >= sub->flow.window;
      if (!blocked) {
        if (!healthy_viewer) healthy_viewer = sub->id;
        if (sub->state == ViewerState::streaming && !healthy_streaming_viewer) healthy_streaming_viewer = sub->id;
      }
    }
  }
  if (healthy_rtc_owner) return healthy_rtc_owner;
  if (healthy_streaming_viewer) return healthy_streaming_viewer;
  if (healthy_viewer) return healthy_viewer;
  if (fallback_rtc) return fallback_rtc;
  return fallback_viewer;
}

void StreamHub::dropUnsentLocked(Subscriber& sub) {
  while (!sub.pending.empty()) {
    const uint32_t dropped_seq = sub.pending.back().sequence;
    sub.pending.pop_back();
    sub.flow.dropBackIfUnsent(dropped_seq);
    if (!sub.wire_to_encoder_seq.empty() && sub.wire_to_encoder_seq.back().first == dropped_seq) {
      sub.wire_to_encoder_seq.pop_back();
    }
    if (sub.wire_sequence == dropped_seq) --sub.wire_sequence;
  }
}

void StreamHub::pushDriverFlowLocked(uint64_t now_us, uint64_t driver_id, uint32_t& enc_gen, unsigned& window,
                                     uint64_t& bitrate, bool& paused, uint64_t& admit_until, bool& should_push) const {
  should_push = false;
  if (state_ != HubState::streaming || !encoder_generation_ || !driver_id) return;
  for (const auto& sub : subscribers_) {
    if (sub->id != driver_id) continue;
    enc_gen = encoder_generation_;
    if (sub->sinks.frame && !healthyRtcOwnerLocked(*sub, now_us)) {
      window = 4;
      bitrate = settings_.start_bitrate;
      paused = false;
      admit_until = 0;
    } else {
      window = sub->flow.window;
      bitrate = sub->flow.frameBitrate();
      paused = sub->flow.paused(now_us);
      const bool inflight = !sub->flow.frames.empty();
      admit_until = inflight && sub->flow.transport_available
          ? sub->flow.frames.front().captured_us + sub->flow.transportAgeLimitUs()
          : 0;
    }
    should_push = true;
    return;
  }
}

StreamHub::EncoderDirective StreamHub::videoExitLocked(uint64_t now_us, uint64_t prev_driver) {
  EncoderDirective directive;
  bool video_remains = false;
  for (const auto& other : subscribers_) {
    if (other && videoActive(other->state)) {
      video_remains = true;
      break;
    }
  }
  if (!video_remains) {
    if (state_ == HubState::streaming) {
      directive.end_generation = encoder_generation_;
      directive.end_session = true;
      state_ = HubState::idle;
      active_driver_id_ = 0;
    }
    return directive;
  }
  const uint64_t next_driver = driverIdLocked(now_us);
  active_driver_id_ = next_driver;
  if (next_driver != prev_driver && last_encoder_seq_ > 0) {
    directive.ack_generation = encoder_generation_;
    directive.ack_sequence = last_encoder_seq_;
  }
  pushDriverFlowLocked(now_us, next_driver, directive.flow_generation, directive.window, directive.bitrate,
                       directive.paused, directive.admit_until, directive.push_flow);
  return directive;
}

bool StreamHub::requestStalledIdrLocked(Subscriber& sub, uint64_t driver_id, uint64_t now_us) {
  const bool fresh_episode = sub.keyframe_requested_us == 0 || sub.keyframe_requested_us < sub.awaiting_idr_since_us;
  if (!fresh_episode && FlowControl::elapsedUs(now_us, sub.keyframe_requested_us) < 2000000) return false;
  if (sub.id != driver_id && FlowControl::elapsedUs(now_us, last_non_controller_idr_us_) < 2000000) return false;
  sub.keyframe_requested_us = now_us;
  if (sub.id != driver_id) last_non_controller_idr_us_ = now_us;
  return true;
}

void StreamHub::applyDirective(const EncoderDirective& directive) {
  if (directive.end_session) {
    if (directive.end_generation) capture_.endSession(directive.end_generation);
    return;
  }
  if (directive.start_session) {
    if (directive.start_generation) capture_.beginSession(directive.start_generation);
  } else if (directive.ack_generation && directive.ack_sequence) {
    capture_.acknowledge(directive.ack_generation, directive.ack_sequence);
  }
  if (directive.push_flow) {
    capture_.setFlowControl(directive.flow_generation, directive.window, directive.bitrate, directive.paused,
                            directive.admit_until);
  }
  if (directive.request_idr) capture_.requestKeyframe();
}

std::shared_ptr<StreamHub::Subscriber> StreamHub::attach(SubscriberRole role, uint32_t viewer_generation,
                                                         bool clipboard_notices, SubscriberSinks sinks,
                                                         Tracks tracks) {
  auto sub = std::make_shared<Subscriber>();
  sub->role = role;
  sub->state = ViewerState::suspended;
  sub->generation = viewer_generation;
  sub->clipboard_notices = clipboard_notices && role != SubscriberRole::watch;
  sub->sinks = std::move(sinks);
  sub->audio_format = tracks.audio;
  sub->audio = tracks.audio;
  sub->attached_us = steadyMicros();
  sub->flow.configure(settings_.min_bitrate, settings_.start_bitrate, settings_.max_bitrate, settings_.fps);

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == HubState::stopped || state_ == HubState::failed) return nullptr;
    sub->id = ++next_subscriber_id_;
    subscribers_.push_back(sub);
  }
  if (tracks.video) resumeVideoAt(sub, sub->attached_us);
  if (tracks.audio != AudioFormat::none) reconcileAudioOutput();
  return sub;
}

void StreamHub::detach(uint64_t subscriber_id) {
  EncoderDirective directive;
  bool had_audio = false;
  bool reset = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t now = steadyMicros();
    const uint64_t prev_driver = active_driver_id_;
    for (auto it = subscribers_.begin(); it != subscribers_.end(); ++it) {
      if ((*it)->id != subscriber_id) continue;
      if (videoActive((*it)->state)) dropUnsentLocked(**it);
      had_audio = (*it)->audio != AudioFormat::none;
      (*it)->state = ViewerState::disconnected;
      resetVideoLocked(**it);
      (*it)->sinks = {};
      subscribers_.erase(it);
      if (subscriber_id == input_owner_id_) reset = assignInputOwnerLocked(0);
      directive = videoExitLocked(now, prev_driver);
      break;
    }
  }
  applyDirective(directive);
  applyInputOwnerMic(reset);
  if (had_audio) reconcileAudioOutput();
}

void StreamHub::suspendVideo(const std::shared_ptr<Subscriber>& sub) {
  if (!sub) return;
  EncoderDirective directive;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sub->state != ViewerState::awaiting_idr && sub->state != ViewerState::streaming) return;
    const uint64_t now = steadyMicros();
    const uint64_t prev_driver = active_driver_id_;
    dropUnsentLocked(*sub);
    resetVideoLocked(*sub);
    sub->last_write_cursor = false;
    sub->flow.last_encoded = sub->wire_sequence;
    sub->state = ViewerState::suspended;
    directive = videoExitLocked(now, prev_driver);
  }
  applyDirective(directive);
}

void StreamHub::resumeVideo(const std::shared_ptr<Subscriber>& sub) { resumeVideoAt(sub, steadyMicros()); }

void StreamHub::resumeVideoAt(const std::shared_ptr<Subscriber>& sub, uint64_t now) {
  if (!sub) return;
  EncoderDirective directive;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sub->state != ViewerState::suspended) return;
    if (state_ != HubState::idle && state_ != HubState::streaming) return;
    const uint64_t prev_driver = active_driver_id_;
    sub->state = ViewerState::awaiting_idr;
    sub->awaiting_idr_since_us = now;
    sub->keyframe_requested_us = now;
    const uint64_t next_driver = driverIdLocked(now);
    active_driver_id_ = next_driver;
    if (state_ == HubState::idle) {
      state_ = HubState::streaming;
      directive.start_generation = nextNonZero(encoder_generation_);
      last_encoder_seq_ = 0;
      directive.start_session = true;
    } else {
      directive.request_idr = true;
      if (next_driver != prev_driver && last_encoder_seq_ > 0) {
        directive.ack_generation = encoder_generation_;
        directive.ack_sequence = last_encoder_seq_;
      }
    }
    pushDriverFlowLocked(now, next_driver, directive.flow_generation, directive.window, directive.bitrate,
                         directive.paused, directive.admit_until, directive.push_flow);
  }
  applyDirective(directive);
}

bool StreamHub::onFrame(std::shared_ptr<const EncodedFrame> frame) {
  EncoderDirective directive;
  std::vector<std::tuple<RtcSink, uint32_t, uint32_t>> rtc_deliveries;
  bool notify_ws = false;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != HubState::streaming || frame->generation != encoder_generation_) return false;
    const uint64_t now = steadyMicros();
    const uint64_t prev_driver = active_driver_id_;
    const uint64_t driver_id = driverIdLocked(now);
    bool ack_encoder = false;
    uint32_t ack_sequence = 0;
    if (driver_id != prev_driver) {
      active_driver_id_ = driver_id;
      ack_encoder = last_encoder_seq_ > 0;
      ack_sequence = last_encoder_seq_;
      pushDriverFlowLocked(now, driver_id, directive.flow_generation, directive.window, directive.bitrate,
                           directive.paused, directive.admit_until, directive.push_flow);
    }

    last_encoder_seq_ = frame->sequence;
    bool driver_enqueued = false;
    for (auto& sub : subscribers_) {
      if (!sub || !videoActive(sub->state) || sub->failed) continue;
      if (sub->sinks.frame) {
        if (sub->state == ViewerState::awaiting_idr) {
          if (!frame->keyframe) continue;
          sub->state = ViewerState::streaming;
          sub->awaiting_idr_since_us = 0;
        }
        const uint32_t wire_seq = ++sub->wire_sequence;
        sub->wire_to_encoder_seq.emplace_back(wire_seq, frame->sequence);
        if (sub->wire_to_encoder_seq.size() > FlowControl::max_frames) sub->wire_to_encoder_seq.pop_front();
        const size_t bytes = std::clamp<size_t>(frame->annex_b.size(), 1, FlowControl::max_bytes);
        while (!sub->flow.enqueue(wire_seq, bytes, frame->pts_us, now) && !sub->flow.frames.empty()) {
          sub->flow.dropOldest();
        }
        sub->flow.sent(wire_seq, now);
        rtc_deliveries.emplace_back(sub->sinks.frame, sub->generation, wire_seq);
        if (sub->id == driver_id && healthyRtcOwnerLocked(*sub, now)) driver_enqueued = true;
        continue;
      }

      if (sub->state == ViewerState::awaiting_idr && !frame->keyframe) continue;
      const uint32_t next_seq = sub->wire_sequence + 1;
      if (!sub->flow.enqueue(next_seq, frame->annex_b.size(), frame->pts_us, now)) {
        if (frame->annex_b.empty() || frame->annex_b.size() > FlowControl::max_bytes ||
            next_seq != sub->flow.last_encoded + 1) {
          sub->failed = true;
          sub->state = ViewerState::closing;
          notify_ws = true;
        } else {
          const bool first_stall = sub->state != ViewerState::awaiting_idr;
          dropUnsentLocked(*sub);
          sub->state = ViewerState::awaiting_idr;
          if (first_stall) sub->awaiting_idr_since_us = now;
          if (requestStalledIdrLocked(*sub, driver_id, now)) directive.request_idr = true;
        }
        continue;
      }

      sub->wire_sequence = next_seq;
      sub->state = ViewerState::streaming;
      sub->awaiting_idr_since_us = 0;
      sub->wire_to_encoder_seq.emplace_back(next_seq, frame->sequence);
      sub->pending.push_back(ViewerPacket{next_seq, frame, sub->generation});
      notify_ws = true;
      if (sub->id == driver_id) driver_enqueued = true;
    }

    if (!driver_enqueued) {
      ack_encoder = true;
      ack_sequence = frame->sequence;
    }
    if (ack_encoder) {
      directive.ack_generation = frame->generation;
      directive.ack_sequence = ack_sequence;
    }
  }

  for (const auto& [sink, generation, sequence] : rtc_deliveries) sink(frame, generation, sequence);
  applyDirective(directive);
  if (notify_ws && wake_) wake_();
  return true;
}

void StreamHub::onCursor(uint32_t encoder_gen, CursorImage&& cursor) {
  std::vector<std::pair<uint32_t, decltype(SubscriberSinks::cursor)>> rtc_deliveries;
  bool notify_ws = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != HubState::streaming || encoder_gen != encoder_generation_) return;
    for (auto& sub : subscribers_) {
      if (!sub || !videoActive(sub->state) || sub->failed) continue;
      if (sub->sinks.frame) {
        if (sub->sinks.cursor) rtc_deliveries.emplace_back(sub->generation, sub->sinks.cursor);
      } else {
        sub->pending_cursor = cursor;
        notify_ws = true;
      }
    }
  }
  for (const auto& [generation, sink] : rtc_deliveries) sink(generation, cursor);
  if (notify_ws && wake_) wake_();
}

void StreamHub::onResize(int, int) {
  bool streaming = false;
  EncoderDirective directive;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    streaming = state_ == HubState::streaming;
    if (streaming) {
      encoder_generation_ = nextNonZero(encoder_generation_);
      directive.start_generation = encoder_generation_;
      directive.start_session = true;
      last_encoder_seq_ = 0;
      const uint64_t now = steadyMicros();
      for (auto& sub : subscribers_) {
        if (!sub || !videoActive(sub->state) || sub->failed) continue;
        if (!sub->sinks.frame) {
          sub->previous_generation = sub->generation;
          sub->generation = nextNonZero(sub->generation);
          sub->wire_sequence = 0;
          sub->last_sent_sequence = 0;
          resetVideoLocked(*sub);
        } else {
          resetVideoLocked(*sub);
          sub->flow.last_encoded = sub->wire_sequence;
        }
        sub->state = ViewerState::awaiting_idr;
        sub->awaiting_idr_since_us = now;
        sub->keyframe_requested_us = now;
      }
      active_driver_id_ = driverIdLocked(now);
      pushDriverFlowLocked(now, active_driver_id_, directive.flow_generation, directive.window,
                           directive.bitrate, directive.paused, directive.admit_until, directive.push_flow);
    }
  }
  if (streaming) applyDirective(directive);
  if (wake_) wake_();
}

void StreamHub::notifyClipboard() {
  std::vector<std::pair<uint32_t, decltype(SubscriberSinks::clipboard)>> rtc_deliveries;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& sub : subscribers_) {
      if (!sub || !sub->clipboard_notices || sub->state == ViewerState::disconnected ||
          sub->state == ViewerState::closing || sub->failed) continue;
      if (sub->sinks.frame) {
        if (sub->sinks.clipboard) rtc_deliveries.emplace_back(sub->generation, sub->sinks.clipboard);
      } else {
        sub->clipboard_pending = true;
      }
    }
  }
  for (const auto& [generation, sink] : rtc_deliveries) sink(generation);
  if (wake_) wake_();
}

void StreamHub::updateFlow(const std::shared_ptr<Subscriber>& sub, uint64_t now_us,
                           const std::optional<FlowControl::TransportSample>& sample,
                           unsigned& out_window, uint64_t& out_deadline_us, uint32_t& out_lowat) {
  EncoderDirective directive;
  const std::string capture_error = capture_.error();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!sub || sub->state == ViewerState::disconnected || sub->state == ViewerState::suspended) {
      out_window = 1;
      out_deadline_us = 0;
      out_lowat = 0;
      return;
    }
    if (sample && !sub->sinks.frame) sub->flow.sampleTransport(*sample, now_us);
    else sub->flow.clearTransport();
    sub->flow.update(now_us);
    out_window = sub->flow.window;
    out_lowat = sub->flow.notsentLowat();
    out_deadline_us = sub->flow.serviceDeadlineUs(now_us, sub->flow_timer_due_us);
    const bool recovering = recoverableFailureLocked(capture_error);
    const uint64_t driver_id = driverIdLocked(now_us);
    if (!recovering && sub->state == ViewerState::awaiting_idr && sub->awaiting_idr_since_us) {
      const uint64_t idr_due = sub->awaiting_idr_since_us + FlowControl::timeout_us;
      out_deadline_us = out_deadline_us ? std::min(out_deadline_us, idr_due) : idr_due;
      if (requestStalledIdrLocked(*sub, driver_id, now_us)) directive.request_idr = true;
    }
    if (driver_id != active_driver_id_) {
      active_driver_id_ = driver_id;
      if (state_ == HubState::streaming && last_encoder_seq_ > 0) {
        directive.ack_generation = encoder_generation_;
        directive.ack_sequence = last_encoder_seq_;
      }
      pushDriverFlowLocked(now_us, driver_id, directive.flow_generation, directive.window, directive.bitrate,
                           directive.paused, directive.admit_until, directive.push_flow);
    } else if (sub->id == active_driver_id_) {
      if (sub->sinks.frame && !healthyRtcOwnerLocked(*sub, now_us) && state_ == HubState::streaming) {
        directive.ack_generation = encoder_generation_;
        directive.ack_sequence = last_encoder_seq_;
      }
      pushDriverFlowLocked(now_us, active_driver_id_, directive.flow_generation, directive.window,
                           directive.bitrate, directive.paused, directive.admit_until, directive.push_flow);
    }
  }
  applyDirective(directive);
}

bool StreamHub::acknowledge(const std::shared_ptr<Subscriber>& sub, uint32_t viewer_generation, uint32_t sequence,
                            uint64_t now_us, uint64_t wait_us) {
  bool accepted = false;
  EncoderDirective directive;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!sub || sub->state == ViewerState::disconnected || sub->state == ViewerState::suspended ||
        sub->generation != viewer_generation || !sequence) return false;
    if (sub->sinks.frame) {
      const auto it = std::find_if(sub->flow.frames.begin(), sub->flow.frames.end(), [sequence](const auto& frame) {
        return frame.sequence == sequence && frame.sent;
      });
      if (it == sub->flow.frames.end()) return false;
      while (sub->flow.frames.front().sequence != sequence) sub->flow.dropOldest();
    }
    accepted = sub->flow.ack(sequence, now_us, wait_us);
    if (accepted) {
      sub->previous_generation = 0;
      uint32_t mapped = 0;
      while (!sub->wire_to_encoder_seq.empty() && sub->wire_to_encoder_seq.front().first <= sequence) {
        mapped = sub->wire_to_encoder_seq.front().second;
        sub->wire_to_encoder_seq.pop_front();
      }
      const uint64_t next_driver = driverIdLocked(now_us);
      if (next_driver != active_driver_id_) {
        active_driver_id_ = next_driver;
        if (state_ == HubState::streaming && last_encoder_seq_ > 0) {
          directive.ack_generation = encoder_generation_;
          directive.ack_sequence = last_encoder_seq_;
        }
        pushDriverFlowLocked(now_us, next_driver, directive.flow_generation, directive.window,
                             directive.bitrate, directive.paused, directive.admit_until, directive.push_flow);
      } else if (sub->id == active_driver_id_ && mapped > 0) {
        directive.ack_generation = encoder_generation_;
        directive.ack_sequence = mapped;
        if (sub->sinks.frame) {
          pushDriverFlowLocked(now_us, active_driver_id_, directive.flow_generation, directive.window,
                               directive.bitrate, directive.paused, directive.admit_until, directive.push_flow);
        }
      }
    }
  }
  applyDirective(directive);
  return accepted;
}

uint32_t StreamHub::generationFor(const std::shared_ptr<Subscriber>& sub) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sub ? sub->generation : 0;
}

bool StreamHub::acceptsGeneration(const std::shared_ptr<Subscriber>& sub, uint32_t gen) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!sub) return false;
  return gen == sub->generation || (sub->previous_generation && gen == sub->previous_generation);
}

void StreamHub::requestKeyframe() {
  capture_.requestKeyframe();
}

bool StreamHub::popOutbound(const std::shared_ptr<Subscriber>& sub, std::optional<ViewerPacket>& packet,
                            std::optional<CursorImage>& cursor, bool& failed, bool& more_pending) {
  packet.reset();
  cursor.reset();
  failed = false;
  more_pending = false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!sub || sub->state == ViewerState::disconnected) {
    failed = true;
    return false;
  }
  if (sub->state == ViewerState::suspended) return false;
  if (sub->failed) {
    failed = true;
    return false;
  }
  if (sub->last_sent_sequence && sub->pending_cursor && (!sub->last_write_cursor || sub->pending.empty())) {
    cursor = std::move(sub->pending_cursor);
    sub->pending_cursor.reset();
    sub->last_write_cursor = true;
    more_pending = !sub->pending.empty() || sub->pending_cursor.has_value();
    return true;
  }
  if (sub->pending.empty()) return false;
  packet = std::move(sub->pending.front());
  sub->pending.pop_front();
  sub->last_write_cursor = false;
  more_pending = !sub->pending.empty() || sub->pending_cursor.has_value();
  return true;
}

bool StreamHub::markSent(const std::shared_ptr<Subscriber>& sub, uint32_t sequence, uint64_t now_us,
                         uint32_t viewer_generation) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!sub || sub->state == ViewerState::disconnected) return false;
  if (viewer_generation && sub->generation != viewer_generation) return true;
  if (!sub->flow.sent(sequence, now_us)) return false;
  sub->last_sent_sequence = sequence;
  return true;
}

bool StreamHub::timedOut(const std::shared_ptr<Subscriber>& sub, uint64_t now_us) const {
  const std::string err = capture_.error();
  std::lock_guard<std::mutex> lock(mutex_);
  const bool recovering = recoverableFailureLocked(err);
  if (!err.empty() && !recovering) return true;
  if (!sub) return true;
  if (sub->state == ViewerState::suspended) return sub->failed;
  if (!recovering && sub->state == ViewerState::awaiting_idr && sub->awaiting_idr_since_us &&
      now_us >= sub->awaiting_idr_since_us + FlowControl::timeout_us) {
    return true;
  }
  return sub->failed || sub->flow.timedOut(now_us);
}

std::string StreamHub::metricsFor(const std::shared_ptr<Subscriber>& sub, uint64_t now_us) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const FlowControl* f = sub ? &sub->flow : nullptr;
  FlowControl idle;
  if (!f) {
    idle.configure(settings_.min_bitrate, settings_.start_bitrate, settings_.max_bitrate, settings_.fps);
    f = &idle;
  }
  return ",\"inflight_frames\":" + std::to_string(f->frames.size()) +
      ",\"inflight_bytes\":" + std::to_string(f->bytes) +
      ",\"window_frames\":" + std::to_string(f->window) +
      ",\"target_bitrate_bps\":" + std::to_string(f->target_bitrate) +
      ",\"min_rtt_ms\":" + std::to_string(f->transport.min_rtt_us / 1000.0) +
      ",\"delivery_rate_bps\":" + std::to_string(f->delivery_rate_bps) +
      ",\"notsent_bytes\":" + std::to_string(f->transport.notsent_bytes) +
      ",\"sender_queue_ms\":" + std::to_string(f->senderQueueUs() / 1000.0) +
      ",\"retrans\":" + std::to_string(f->transport.total_retrans) +
      ",\"ack_rtt_ms\":" + std::to_string(f->ack_rtt_us / 1000.0) +
      ",\"oldest_frame_ms\":" + std::to_string(f->oldestAge(now_us) / 1000.0) +
      ",\"frames_acked\":" + std::to_string(f->acknowledged) +
      ",\"frames_encoded\":" + std::to_string(f->encoded) +
      ",\"observed_busy_goodput_bps\":" + std::to_string(f->goodput_bps) +
      ",\"max_inflight_frames\":" + std::to_string(f->frameLimit()) +
      ",\"max_inflight_bytes\":" + std::to_string(FlowControl::max_bytes) +
      ",\"max_frame_bytes\":" + std::to_string(FlowControl::max_bytes) +
      ",\"admission_age_ms\":" + std::to_string(f->admissionAgeUs() / 1000.0) +
      ",\"no_ack_timeout_ms\":" + std::to_string(FlowControl::timeout_us / 1000) +
      ",\"max_frame_age_ms\":" + std::to_string(FlowControl::timeout_us / 1000);
}

std::string StreamHub::primaryMetrics(uint64_t now_us) const {
  std::shared_ptr<Subscriber> driver;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t id = driverIdLocked(now_us);
    for (const auto& sub : subscribers_) {
      if (sub && sub->id == id) { driver = sub; break; }
    }
  }
  return metricsFor(driver, now_us);
}

HubState StreamHub::state() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

ViewerState StreamHub::viewerState(const std::shared_ptr<Subscriber>& sub) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return sub ? sub->state : ViewerState::disconnected;
}

size_t StreamHub::subscriberCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return subscribers_.size();
}

CaptureStats StreamHub::stats() const { return capture_.stats(); }

std::pair<int, int> StreamHub::dimensions() const { return capture_.dimensions(); }

std::string StreamHub::error() const { return capture_.error(); }

std::string StreamHub::profileLevelId() const { return capture_.stats().profile_level_id; }

void StreamHub::setAudioPolicy(AudioPolicy policy) {
  std::lock_guard<std::mutex> lock(mutex_);
  audio_policy_ = policy;
  bumpAudioRevisionLocked();
}

bool StreamHub::startAudio(std::unique_ptr<AudioBackend> backend, std::string& error) {
  if (!backend) {
    error = "no audio backend";
    return false;
  }
  if (!audio_pipeline_.available()) {
    error = "audio is disabled in this build";
    return false;
  }
  const AudioCapabilities caps = backend->capabilities();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (audio_backend_) {
      error = "audio already started";
      return false;
    }
    audio_backend_ = std::move(backend);
    audio_caps_ = caps;
    if (caps.output) audio_state_ = HubState::idle;
    if (caps.microphone) mic_state_ = MicState::idle;
  }
  if (caps.microphone) startMicWatch();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    bumpAudioRevisionLocked();
  }
  reconcileAudioOutput();
  return true;
}

void StreamHub::startMicWatch() {
  if (audio_backend_->startMicDemand([this](bool demanded) { onMicDemand(demanded); })) return;
  std::lock_guard<std::mutex> lock(mutex_);
  mic_state_ = MicState::unavailable;
}

void StreamHub::clearAudioPendingLocked() {
  for (auto& sub : subscribers_) {
    if (sub) sub->audio_pending.clear();
  }
}

void StreamHub::stopAudio() {
  std::unique_ptr<AudioBackend> backend;
  bool was_streaming = false;
  bool mic_available = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    backend = std::move(audio_backend_);
    was_streaming = audio_state_ == HubState::streaming || audio_state_ == HubState::failed;
    mic_available = mic_state_ != MicState::unavailable;
    audio_state_ = HubState::stopped;
    mic_state_ = MicState::unavailable;
    clearAudioPendingLocked();
    bumpAudioRevisionLocked();
  }
  if (backend) {
    if (was_streaming) backend->stopOutput();
    if (mic_available) backend->stopMicDemand();
  }
  {
    std::lock_guard<std::mutex> lock(mic_mutex_);
    audio_pipeline_.resetMic();
  }
  audio_pipeline_.resetOutput();
}

void StreamHub::refreshAudioCapabilities() {
  if (!audio_backend_) return;
  const AudioCapabilities caps = audio_backend_->capabilities();
  bool start_mic = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (audio_caps_.output == caps.output && audio_caps_.microphone == caps.microphone &&
        audio_caps_.mic_demand == caps.mic_demand && audio_caps_.loopback_mix == caps.loopback_mix) {
      return;
    }
    audio_caps_ = caps;
    if (audio_state_ == HubState::stopped && caps.output) audio_state_ = HubState::idle;
    if (mic_state_ == MicState::unavailable && caps.microphone) {
      mic_state_ = MicState::idle;
      start_mic = true;
    }
    bumpAudioRevisionLocked();
  }
  if (start_mic) startMicWatch();
  reconcileAudioOutput();
  if (wake_) wake_();
}

bool StreamHub::assignInputOwnerLocked(uint64_t subscriber_id) {
  input_owner_id_ = subscriber_id;
  if (mic_state_ == MicState::live) mic_state_ = MicState::demanded;
  bumpAudioRevisionLocked();
  return mic_state_ != MicState::unavailable;
}

void StreamHub::applyInputOwnerMic(bool reset) {
  if (!reset) return;
  {
    std::lock_guard<std::mutex> lock(mic_mutex_);
    audio_pipeline_.resetMic();
  }
  if (audio_backend_) audio_backend_->flushMic();
}

void StreamHub::setInputOwner(uint64_t subscriber_id) {
  bool reset = false;
  EncoderDirective directive;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (subscriber_id == input_owner_id_) return;
    const uint64_t now = steadyMicros();
    const uint64_t prev_driver = active_driver_id_;
    const bool driver_released = prev_driver && prev_driver == input_owner_id_;
    reset = assignInputOwnerLocked(subscriber_id);
    const uint64_t next_driver = driverIdLocked(now);
    if (state_ == HubState::streaming &&
        (next_driver != prev_driver || driver_released || next_driver == subscriber_id)) {
      active_driver_id_ = next_driver;
      if ((next_driver != prev_driver || driver_released) && last_encoder_seq_ > 0) {
        directive.ack_generation = encoder_generation_;
        directive.ack_sequence = last_encoder_seq_;
      }
      pushDriverFlowLocked(now, next_driver, directive.flow_generation, directive.window, directive.bitrate,
                           directive.paused, directive.admit_until, directive.push_flow);
    }
  }
  applyDirective(directive);
  applyInputOwnerMic(reset);
  if (wake_) wake_();
}

MicResult StreamHub::writeMic(const std::shared_ptr<Subscriber>& sub, AudioFormat format, const uint8_t* data,
                              size_t size) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!sub || sub->state == ViewerState::disconnected) return MicResult::dropped;
    if (sub->id != input_owner_id_) return MicResult::dropped;
    if (mic_state_ == MicState::unavailable) return MicResult::dropped;
    if (!audio_caps_.microphone) return MicResult::dropped;
    if (format == AudioFormat::none) return MicResult::dropped;
  }
  std::vector<int16_t> samples;
  {
    std::lock_guard<std::mutex> lock(mic_mutex_);
    if (!audio_pipeline_.decodeMic(format, data, size, samples)) return MicResult::invalid;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mic_state_ == MicState::demanded && sub->id == input_owner_id_) mic_state_ = MicState::live;
  }
  if (!samples.empty() && audio_backend_) audio_backend_->writeMicPcm(samples.data(), samples.size());
  return MicResult::accepted;
}

void StreamHub::setAudioTrack(const std::shared_ptr<Subscriber>& sub, bool enabled) {
  if (!sub) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sub->audio_format == AudioFormat::none || sub->state == ViewerState::disconnected) return;
    sub->audio = enabled ? sub->audio_format : AudioFormat::none;
    if (!enabled) sub->audio_pending.clear();
  }
  reconcileAudioOutput();
}

void StreamHub::reconcileAudioOutput() {
  enum class Action : uint8_t { none, start, stop };
  Action action = Action::none;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool wanted = std::any_of(subscribers_.begin(), subscribers_.end(),
        [](const std::shared_ptr<Subscriber>& sub) { return sub && sub->audio != AudioFormat::none; });
    if (audio_state_ == HubState::idle && wanted && audio_caps_.output) {
      audio_state_ = HubState::streaming;
      action = Action::start;
    } else if (audio_state_ == HubState::streaming && !wanted) {
      audio_state_ = HubState::idle;
      action = Action::stop;
    }
  }
  if (action == Action::none || !audio_backend_) return;
  if (action == Action::stop) {
    audio_backend_->stopOutput();
    audio_pipeline_.resetOutput();
    return;
  }
  if (audio_backend_->startOutput(
          [this](const int16_t* pcm, size_t frames, uint64_t capture_us) { onAudio(pcm, frames, capture_us); },
          [this](const std::string& message) { onAudioError(message); })) return;
  std::lock_guard<std::mutex> lock(mutex_);
  if (audio_state_ != HubState::failed) failAudioLocked("audio output failed to start");
}

void StreamHub::onAudio(const int16_t* interleaved_stereo, size_t frames, uint64_t capture_us) {
  AudioDemand demand;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (audio_state_ != HubState::streaming) return;
    for (const auto& sub : subscribers_) {
      if (!sub) continue;
      if (sub->audio == AudioFormat::opus) demand.opus = true;
      else if (sub->audio == AudioFormat::pcm) demand.pcm = true;
    }
  }

  std::vector<std::shared_ptr<const AudioFrame>> emitted =
      audio_pipeline_.feed(interleaved_stereo, frames, capture_us, demand);
  if (emitted.empty()) return;

  using AudioRtcDelivery = std::tuple<std::function<void(uint32_t, const AudioPacket&)>, uint32_t, AudioPacket>;
  std::vector<AudioRtcDelivery> rtc_deliveries;
  bool wake = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (audio_state_ != HubState::streaming) return;
    for (const auto& frame : emitted) {
      for (auto& sub : subscribers_) {
        if (!sub || sub->audio == AudioFormat::none || sub->failed) continue;
        if (sub->state == ViewerState::disconnected) continue;
        if (sub->audio == AudioFormat::opus && frame->opus.empty()) continue;
        if (sub->audio == AudioFormat::pcm && frame->pcm.empty()) continue;
        const AudioPacket packet{nextNonZero(sub->audio_sequence), frame};
        if (sub->sinks.audio) {
          rtc_deliveries.emplace_back(sub->sinks.audio, sub->generation, packet);
        } else {
          const bool was_empty = sub->audio_pending.empty();
          sub->audio_pending.push_back(packet);
          if (sub->audio_pending.size() > max_audio_pending) sub->audio_pending.pop_front();
          if (was_empty) wake = true;
        }
      }
    }
  }
  for (const auto& [sink, generation, packet] : rtc_deliveries) sink(generation, packet);
  if (wake && wake_) wake_();
}

void StreamHub::failAudioLocked(std::string_view message) {
  audio_state_ = HubState::failed;
  audio_error_ = message;
  clearAudioPendingLocked();
  bumpAudioRevisionLocked();
}

void StreamHub::onAudioError(const std::string& message) {
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (audio_state_ == HubState::idle || audio_state_ == HubState::streaming) {
      failAudioLocked(message);
      changed = true;
    }
  }
  if (changed && wake_) wake_();
}

void StreamHub::onMicDemand(bool demanded) {
  bool reset = false;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mic_state_ == MicState::unavailable) return;
    if (demanded && mic_state_ == MicState::idle) {
      mic_state_ = MicState::demanded;
      bumpAudioRevisionLocked();
      changed = true;
    } else if (!demanded && (mic_state_ == MicState::demanded || mic_state_ == MicState::live)) {
      mic_state_ = MicState::idle;
      bumpAudioRevisionLocked();
      reset = true;
      changed = true;
    }
  }
  if (reset) {
    std::lock_guard<std::mutex> lock(mic_mutex_);
    audio_pipeline_.resetMic();
  }
  if (changed && wake_) wake_();
}

bool StreamHub::popAudio(const std::shared_ptr<Subscriber>& sub, uint64_t now_us, AudioPacket& packet,
                         bool& more_pending) {
  more_pending = false;
  std::lock_guard<std::mutex> lock(mutex_);
  if (!sub || sub->state == ViewerState::disconnected) return false;
  while (!sub->audio_pending.empty() && audioStale(sub->audio_pending.front().frame->capture_us, now_us)) {
    sub->audio_pending.pop_front();
  }
  if (sub->audio_pending.empty()) return false;
  packet = std::move(sub->audio_pending.front());
  sub->audio_pending.pop_front();
  more_pending = !sub->audio_pending.empty();
  return true;
}

AudioStatus StreamHub::audioStatus(const std::shared_ptr<Subscriber>& sub) const {
  std::lock_guard<std::mutex> lock(mutex_);
  const AudioCapabilities caps = liveCapabilitiesLocked();
  uint8_t flags = 0;
  if (caps.output) flags |= audio_state_output;
  if (sub && sub->role != SubscriberRole::watch && caps.microphone) flags |= audio_state_mic;
  if (sub && (mic_state_ == MicState::demanded || mic_state_ == MicState::live) &&
      sub->id == input_owner_id_ && caps.microphone) {
    flags |= audio_state_mic_demand;
  }
  if (caps.loopback_mix) flags |= audio_state_loopback_mix;
  if (audio_policy_.background_continue) flags |= audio_state_bg_continue;
  if (audio_policy_.echo_cancellation) flags |= audio_state_aec;
  if (audio_policy_.noise_suppression) flags |= audio_state_ns;
  if (audio_policy_.auto_gain_control) flags |= audio_state_agc;
  return {flags, audio_revision_};
}

HubState StreamHub::audioState() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return audio_state_;
}

MicState StreamHub::micState() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return mic_state_;
}

AudioCapabilities StreamHub::audioCapabilities() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return liveCapabilitiesLocked();
}

AudioCapabilities StreamHub::liveCapabilitiesLocked() const {
  AudioCapabilities caps = audio_caps_;
  caps.output = (audio_state_ == HubState::idle || audio_state_ == HubState::streaming) && audio_caps_.output;
  caps.microphone = mic_state_ != MicState::unavailable && audio_caps_.microphone;
  caps.mic_demand = caps.microphone && audio_caps_.mic_demand;
  caps.loopback_mix = audio_backend_ != nullptr && audio_caps_.loopback_mix;
  return caps;
}

AudioPolicy StreamHub::audioPolicy() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return audio_policy_;
}

std::string StreamHub::audioError() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return audio_error_;
}

void StreamHub::bumpAudioRevisionLocked() {
  nextNonZero(audio_revision_);
}

}  // namespace relay
