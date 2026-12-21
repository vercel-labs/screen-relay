#pragma once

#include "core/audio.hpp"
#include "core/capture.hpp"
#include "core/flow.hpp"
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace relay {

/** Explicit lifecycle state of a shared pipeline; StreamHub keeps one for video and an independent one for desktop audio. */
enum class HubState : uint8_t { stopped, idle, streaming, failed };

/** Explicit per-subscriber video delivery state inside StreamHub; suspended subscribers receive no video and never drive flow control. */
enum class ViewerState : uint8_t { disconnected, awaiting_idr, streaming, suspended, closing };

/** Explicit lifecycle of the engine virtual microphone. */
enum class MicState : uint8_t { unavailable, idle, demanded, live };

/** Role of a subscriber attached to StreamHub. */
enum class SubscriberRole : uint8_t { controller, watch, rtc };

/** Queued frame paired with the subscriber's wire sequence number and its delivery generation. */
struct ViewerPacket {
  uint32_t sequence = 0;
  std::shared_ptr<const EncodedFrame> frame;
  uint32_t generation = 0;
};

/** Queued audio frame paired with the subscriber's own monotonic audio sequence number. */
struct AudioPacket {
  uint32_t sequence = 0;
  std::shared_ptr<const AudioFrame> frame;
};

/** Tracks a subscriber asks for when it attaches. */
struct SubscriberTracks {
  bool video = true;
  AudioFormat audio = AudioFormat::none;
};

/** Outcome of one inbound mic packet. */
enum class MicResult : uint8_t { accepted, dropped, invalid };

/** Transport-independent shared stream broadcaster owning one CaptureEncoder for all viewers. */
class StreamHub {
 public:
  using WakeCallback = std::function<void()>;
  using RtcSink = std::function<void(const std::shared_ptr<const EncodedFrame>&, uint32_t generation, uint32_t sequence)>;

  struct SubscriberSinks {
    RtcSink frame;
    std::function<void(uint32_t generation, const CursorImage&)> cursor;
    std::function<void(uint32_t generation)> clipboard;
    std::function<void(uint32_t generation, const AudioPacket&)> audio;
  };

  using Tracks = SubscriberTracks;

  static constexpr size_t max_audio_pending = 10;

  struct Subscriber {
    uint64_t id = 0;
    SubscriberRole role = SubscriberRole::watch;
    ViewerState state = ViewerState::disconnected;
    uint32_t generation = 0;
    uint32_t previous_generation = 0;
    uint32_t wire_sequence = 0;
    uint32_t last_sent_sequence = 0;
    uint64_t attached_us = 0;
    uint64_t awaiting_idr_since_us = 0;
    uint64_t keyframe_requested_us = 0;
    FlowControl flow;
    std::deque<ViewerPacket> pending;
    std::optional<CursorImage> pending_cursor;
    bool last_write_cursor = false;
    bool clipboard_notices = false;
    bool clipboard_pending = false;
    bool failed = false;
    size_t buffered_bytes = 0;
    uint32_t notsent_lowat = 0;
    uint64_t flow_timer_due_us = 0;
    std::vector<uint8_t> received;
    std::deque<std::pair<uint32_t, uint32_t>> wire_to_encoder_seq;
    AudioFormat audio_format = AudioFormat::none;
    AudioFormat audio = AudioFormat::none;
    uint32_t audio_sequence = 0;
    std::deque<AudioPacket> audio_pending;
    SubscriberSinks sinks;
  };

  StreamHub(CaptureSettings settings, CaptureSourceFactory factory, WakeCallback wake,
            EncoderFactories encoder_factories = {});
  ~StreamHub();
  StreamHub(const StreamHub&) = delete;
  StreamHub& operator=(const StreamHub&) = delete;

  /** Starts the single capture and encode worker; transitions stopped -> idle. */
  bool start(std::string& error);
  /** Restarts the capture worker and reattaches desktop audio without dropping active subscribers. */
  bool restart(std::string& error);
  /** Configures whether recoverable capture errors defer viewer timeouts while external recovery runs. */
  void setRecoveryMode(bool enabled, bool owned_virtual_display);
  /** Marks recovery as exhausted so capture failures disconnect viewers immediately. */
  void setRecoveryExhausted(bool exhausted);
  /** Stops the capture and encode worker and clears all subscribers; transitions to stopped. */
  void stop();

  /** Attaches a subscriber; a video subscriber starts capture or requests an IDR, and tracks.video = false starts it suspended. Watch subscribers never receive clipboard notices. */
  std::shared_ptr<Subscriber> attach(SubscriberRole role, uint32_t viewer_generation, bool clipboard_notices,
                                     SubscriberSinks sinks = {}, Tracks tracks = {});
  /** Detaches a subscriber; seamlessly hands off flow control or transitions streaming -> idle when empty. */
  void detach(uint64_t subscriber_id);

  /** Updates a subscriber's flow control and forwards the driver's limits to the single encoder. */
  void updateFlow(const std::shared_ptr<Subscriber>& sub, uint64_t now_us,
                  const std::optional<FlowControl::TransportSample>& sample,
                  unsigned& out_window, uint64_t& out_deadline_us, uint32_t& out_lowat);

  /** Records a viewer ACK for sequence; advances encoder admission when this subscriber drives flow control. */
  bool acknowledge(const std::shared_ptr<Subscriber>& sub, uint32_t viewer_generation, uint32_t sequence,
                   uint64_t now_us, uint64_t wait_us);

  /** Returns the subscriber's current delivery generation, 0 when it is gone. */
  uint32_t generationFor(const std::shared_ptr<Subscriber>& sub) const;
  /** Whether gen is the subscriber's current generation or the one it is leaving during a resize. */
  bool acceptsGeneration(const std::shared_ptr<Subscriber>& sub, uint32_t gen) const;

  /** Moves a subscriber to suspended, dropping its unsent video and ending the capture session when no video subscriber remains. */
  void suspendVideo(const std::shared_ptr<Subscriber>& sub);
  /** Moves a suspended subscriber to awaiting_idr and requests an IDR, starting capture when it is the only video subscriber. */
  void resumeVideo(const std::shared_ptr<Subscriber>& sub);
  /** Starts or stops desktop audio for a subscriber that negotiated audio; legacy subscribers are ignored. */
  void setAudioTrack(const std::shared_ptr<Subscriber>& sub, bool enabled);

  /** Sets the host audio policy that type 10 and /capabilities report, with or without a backend. */
  void setAudioPolicy(AudioPolicy policy);
  /** Takes ownership of the audio backend and moves audio to idle and the mic to idle as its capabilities allow; never touches video. */
  bool startAudio(std::unique_ptr<AudioBackend> backend, std::string& error);
  /** Stops audio output and mic demand, releases the backend, and returns audio to stopped. */
  void stopAudio();
  /** Re-reads the backend's capabilities on the service thread and bumps the revision when availability changed. */
  void refreshAudioCapabilities();
  /** Records which subscriber owns input, 0 for none; an owner change moves live to demanded, flushes buffered mic audio, and resets the decoder. */
  void setInputOwner(uint64_t subscriber_id);
  /** Accepts one mic packet when sub owns input and the microphone is demanded or live, moving demanded to live. */
  MicResult writeMic(const std::shared_ptr<Subscriber>& sub, AudioFormat format, const uint8_t* data, size_t size);
  /** Pops the next audio packet for a WebSocket subscriber, discarding packets captured more than audio_max_age_us before now_us. */
  bool popAudio(const std::shared_ptr<Subscriber>& sub, uint64_t now_us, AudioPacket& packet, bool& more_pending);
  /** Returns the type 10 flags and hub-wide revision for sub. */
  AudioStatus audioStatus(const std::shared_ptr<Subscriber>& sub) const;
  HubState audioState() const;
  MicState micState() const;
  /** Backend capabilities limited to live availability: output only while audio is idle or streaming and the microphone only while the mic is usable, both as the backend reports them. */
  AudioCapabilities audioCapabilities() const;
  AudioPolicy audioPolicy() const;
  /** The last audio failure reason, empty while audio has not failed. */
  std::string audioError() const;

  /** Requests an IDR on the shared encoder without restarting the capture session. */
  void requestKeyframe();
  /// Installs the callback that receives metadata-only damage events while damage observation is active.
  /// Runs on the capture thread, must not call stop(), restart(), or setter methods, and replacing or clearing it waits for any in-flight call to finish.
  void setDamageSink(DamageCallback sink);
  /// Installs the callback that fires with the committed stream size when damage observation arms and stale damage has been discarded.
  /// Runs on the capture thread, must not call stop(), restart(), or setter methods, and replacing or clearing it waits for any in-flight call to finish.
  void setDamageReadySink(DamageReadyCallback on_ready);
  /// Enables or disables metadata-only damage observation on the shared capture worker; a nonzero generation identifies the observation epoch.
  void setDamageObserved(bool enabled, uint64_t generation = 0);
  void notifyClipboard();

  /** Pops the next cursor or video packet ready to write for sub; returns false if nothing is queued. */
  bool popOutbound(const std::shared_ptr<Subscriber>& sub, std::optional<ViewerPacket>& packet,
                   std::optional<CursorImage>& cursor, bool& failed, bool& more_pending);
  /** Records that sequence was handed to the socket so FlowControl can track wire age; ignores superseded generations. */
  bool markSent(const std::shared_ptr<Subscriber>& sub, uint32_t sequence, uint64_t now_us,
                uint32_t viewer_generation = 0);

  /** Reports whether this subscriber has timed out or encountered a fatal capture error. */
  bool timedOut(const std::shared_ptr<Subscriber>& sub, uint64_t now_us) const;

  /** Returns JSON flow metrics for the primary active subscriber (or default idle values). */
  std::string primaryMetrics(uint64_t now_us) const;
  std::string metricsFor(const std::shared_ptr<Subscriber>& sub, uint64_t now_us) const;

  HubState state() const;
  ViewerState viewerState(const std::shared_ptr<Subscriber>& sub) const;
  size_t subscriberCount() const;
  CaptureStats stats() const;
  std::pair<int, int> dimensions() const;
  std::string error() const;
  std::string profileLevelId() const;

 private:
  void onAudio(const int16_t* interleaved_stereo, size_t frames, uint64_t capture_us);
  void onAudioError(const std::string& message);
  void onMicDemand(bool demanded);
  void bumpAudioRevisionLocked();
  AudioCapabilities liveCapabilitiesLocked() const;
  void failAudioLocked(std::string_view message);
  void clearAudioPendingLocked();
  void startMicWatch();
  /** Moves audio between idle and streaming to match the subscribers that want audio while the backend reports output, starting or stopping backend output outside the lock. */
  void reconcileAudioOutput();
  /** Runs resumeVideo with the given timestamp, so a new subscriber waits for its first IDR from the moment it attached. */
  void resumeVideoAt(const std::shared_ptr<Subscriber>& sub, uint64_t now);
  bool onFrame(std::shared_ptr<const EncodedFrame> frame);
  void onCursor(uint32_t encoder_gen, CursorImage&& cursor);
  /** Starts a fresh encoder generation and makes every video subscriber wait for a new IDR after the surface resized. */
  void onResize(int width, int height);
  void resetVideoLocked(Subscriber& sub);
  /** Records the input owner and its mic consequences; returns true when the mic decoder must be reset. */
  bool assignInputOwnerLocked(uint64_t subscriber_id);
  /** Resets the mic decoder and drops buffered mic audio outside the lock after an input owner change. */
  void applyInputOwnerMic(bool reset);
  /** Reports whether sub owns input and its frame sink keeps acknowledging without stalling. */
  bool healthyRtcOwnerLocked(const Subscriber& sub, uint64_t now_us) const;
  uint64_t driverIdLocked(uint64_t now_us) const;
  void dropUnsentLocked(Subscriber& sub);

  /** Encoder session change decided under the hub lock and carried out once the caller releases it. */
  struct EncoderDirective {
    uint32_t start_generation = 0;
    uint32_t end_generation = 0;
    uint32_t ack_generation = 0, ack_sequence = 0;
    uint32_t flow_generation = 0;
    unsigned window = 1;
    uint64_t bitrate = 0, admit_until = 0;
    bool paused = false, push_flow = false;
    bool request_idr = false;
  };
  void pushDriverFlowLocked(uint64_t now_us, uint64_t driver_id, EncoderDirective& directive) const;
  /** Applies one directive to the encoder, outside the lock, in the order a session, an acknowledgement, flow limits and an IDR request must run. */
  void applyDirective(const EncoderDirective& directive);
  /** Decides under the lock whether a subscriber exit ends video or hands the driver to the remaining video subscribers. */
  EncoderDirective videoExitLocked(uint64_t now_us, uint64_t prev_driver);
  /** Asks the encoder for an IDR on behalf of one stalled subscriber, rate-limiting the driver by its own last request and other viewers globally. */
  bool requestStalledIdrLocked(Subscriber& sub, uint64_t driver_id, uint64_t now_us);

  bool recoverableFailureLocked(const std::string& error) const;
  CaptureSettings settings_;
  WakeCallback wake_;
  CaptureEncoder capture_;
  mutable std::mutex mutex_;
  HubState state_ = HubState::stopped;
  bool recovery_enabled_ = false;
  bool owned_virtual_display_ = false;
  bool recovery_exhausted_ = false;
  uint32_t encoder_generation_ = 0;
  uint32_t last_encoder_seq_ = 0;
  uint64_t active_driver_id_ = 0;
  uint64_t last_non_controller_idr_us_ = 0;
  uint64_t next_subscriber_id_ = 0;
  std::vector<std::shared_ptr<Subscriber>> subscribers_;
  std::unique_ptr<AudioBackend> audio_backend_;
  AudioPipeline audio_pipeline_;
  AudioCapabilities audio_caps_;
  AudioPolicy audio_policy_;
  HubState audio_state_ = HubState::stopped;
  MicState mic_state_ = MicState::unavailable;
  uint64_t input_owner_id_ = 0;
  uint16_t audio_revision_ = 1;
  std::string audio_error_;
  std::mutex mic_mutex_;
};

}  // namespace relay
