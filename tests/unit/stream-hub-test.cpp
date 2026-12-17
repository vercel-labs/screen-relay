#include "hub-fixtures.hpp"
#include "core/scaled-capture.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using hub_test::FakeSource;
using hub_test::FakeSourceState;
using hub_test::nowUs;
using hub_test::waitPacket;

using namespace std::chrono_literals;

/** Mutable state shared by every ResizingSource the capture worker builds, so a rebind reports new dimensions. */
struct ResizeState {
  relay::Wake wake;
  mutable std::mutex mutex;
  std::pair<int, int> dimensions{640, 360};
  std::atomic<relay::SourceChange> pending{relay::SourceChange::none};
  std::pair<int, int> size() const {
    std::lock_guard<std::mutex> lock(mutex);
    return dimensions;
  }
  void setSize(int width, int height) {
    std::lock_guard<std::mutex> lock(mutex);
    dimensions = {width, height};
  }
  void damage() { wake.signal(); }
};

/** Capture source whose surface can change size and signal a rebind, used to drive a dynamic resize. */
class ResizingSource final : public relay::CaptureSource {
 public:
  explicit ResizingSource(std::shared_ptr<ResizeState> state) : state_(std::move(state)) { resetPixels(); }
  relay::WaitHandle fd() const override { return state_->wake.handle(); }
  std::pair<int, int> dimensions() const override { return state_->size(); }
  bool drainDamage() override { return state_->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::SourceChange pollChange() override {
    return state_->pending.exchange(relay::SourceChange::none);
  }
  relay::FrameView capture() override {
    const auto [width, height] = state_->size();
    if (pixels_.size() != size_t(width) * size_t(height) * 4) resetPixels(width, height);
    return {pixels_.data(), width * 4, width, height, relay::PixelFormat::BGRA};
  }

 private:
  void resetPixels() {
    const auto [width, height] = state_->size();
    resetPixels(width, height);
  }
  void resetPixels(int width, int height) {
    pixels_.assign(size_t(width) * size_t(height) * 4, 0x40);
    for (size_t i = 3; i < pixels_.size(); i += 4) pixels_[i] = 255;
  }
  std::shared_ptr<ResizeState> state_;
  std::vector<uint8_t> pixels_;
};

/** Capture source with fixed geometry and scripted damage reports for ScaledCaptureSource tests. */
class DamageProbeSource final : public relay::CaptureSource {
 public:
  DamageProbeSource(int width, int height)
      : width_(width), height_(height), pixels_(size_t(width) * size_t(height) * 4u, 0) {}
  relay::WaitHandle fd() const override { return wake_.handle(); }
  std::pair<int, int> dimensions() const override { return {width_, height_}; }
  bool drainDamage() override { return wake_.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::FrameView capture() override {
    return {pixels_.data(), width_ * 4, width_, height_, relay::PixelFormat::BGRA};
  }
  relay::FrameView captureChanged(bool full) override {
    last_capture_changed_full = full;
    return capture();
  }
  void setDamageObserve(bool enabled) override { observe_enabled = enabled; }
  relay::DamageReport consumeDamage() override {
    ++consume_calls;
    relay::DamageReport report = std::move(pending_);
    pending_ = {};
    return report;
  }
  relay::DamageReport captureDamage() override {
    relay::DamageReport report = std::move(capture_damage_);
    capture_damage_ = {};
    return report;
  }
  void push(relay::DamageReport report) { pending_ = std::move(report); }
  void pushCaptureDamage(relay::DamageReport report) { capture_damage_ = std::move(report); }

  bool observe_enabled = false;
  unsigned consume_calls = 0;
  bool last_capture_changed_full = false;

 private:
  int width_ = 0;
  int height_ = 0;
  relay::Wake wake_;
  std::vector<uint8_t> pixels_;
  relay::DamageReport pending_;
  relay::DamageReport capture_damage_;
};

void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "stream-hub-test failed: %s\n", message);
    std::exit(1);
  }
}

using Sub = std::shared_ptr<relay::StreamHub::Subscriber>;
using Sample = relay::FlowControl::TransportSample;

template <typename Predicate>
bool waitUntil(Predicate predicate, std::chrono::milliseconds timeout = 3000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return predicate();
}

struct DamageWatch {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<relay::DamageEvent> events;
  std::vector<std::pair<int, int>> ready;
  std::vector<uint64_t> ready_generations;

  relay::DamageCallback sink() {
    return [this](relay::DamageEvent event) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(std::move(event));
      }
      cv.notify_all();
    };
  }
  relay::DamageReadyCallback readySink() {
    return [this](uint64_t generation, int width, int height) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        ready.emplace_back(width, height);
        ready_generations.push_back(generation);
      }
      cv.notify_all();
    };
  }
  bool waitEvents(std::size_t count, std::chrono::milliseconds timeout = 3000ms) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [&] { return events.size() >= count; });
  }
  bool waitReady(std::size_t count, std::chrono::milliseconds timeout = 3000ms) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [&] { return ready.size() >= count; });
  }
  std::size_t eventCount() {
    std::lock_guard<std::mutex> lock(mutex);
    return events.size();
  }
};

/** A subscriber plus the last wire sequence an RTC sink delivered to it. */
struct Peer {
  Sub sub;
  std::atomic<uint32_t> wire{0};
  relay::StreamHub::SubscriberSinks rtcSinks() {
    relay::StreamHub::SubscriberSinks out;
    out.frame = [this](const std::shared_ptr<const relay::EncodedFrame>&, uint32_t, uint32_t sequence) { wire = sequence; };
    return out;
  }
};

/** Acknowledges every queued packet of a WebSocket viewer; reports whether it took any. */
bool ackAll(relay::StreamHub& hub, const Sub& sub) {
  bool took = false;
  for (;;) {
    std::optional<relay::ViewerPacket> packet;
    std::optional<relay::CursorImage> cursor;
    bool failed = false, more = false;
    if (!hub.popOutbound(sub, packet, cursor, failed, more)) return took;
    if (packet && hub.markSent(sub, packet->sequence, nowUs())) {
      took = hub.acknowledge(sub, sub->generation, packet->sequence, nowUs(), 0) || took;
    }
    if (!more) return took;
  }
}

/** Waits for the peer's next frame and acknowledges it, whether it is a WebSocket viewer or an RTC sink. */
void awaitFrame(relay::StreamHub& hub, Peer& peer, const char* message, std::chrono::milliseconds timeout = 2000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  if (peer.sub->sinks.frame) {
    while (!peer.wire && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(5ms);
    const uint32_t sequence = peer.wire.exchange(0);
    require(sequence && hub.acknowledge(peer.sub, peer.sub->generation, sequence, nowUs(), 0), message);
    return;
  }
  bool got = false;
  while (!got && std::chrono::steady_clock::now() < deadline) {
    got = ackAll(hub, peer.sub);
    if (!got) std::this_thread::sleep_for(5ms);
  }
  require(got, message);
}

/** Runs one service pass for each given subscriber, returning the first subscriber's flow window. */
unsigned tick(relay::StreamHub& hub, std::initializer_list<Sub> subs, bool tcp = false) {
  const Sample sample{20000, 25000, 8000000, 0, 4096, 0, 10, 0, false};
  unsigned first_window = 1;
  bool first = true;
  for (const auto& sub : subs) {
    unsigned window = 1;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    hub.updateFlow(sub, nowUs(), tcp ? std::optional<Sample>(sample) : std::nullopt, window, deadline, lowat);
    if (first) { first_window = window; first = false; }
  }
  return first_window;
}

/** Requires the given subscriber to be the one driving shared flow control. */
void requireDriver(relay::StreamHub& hub, const Sub& sub, const char* message) {
  const uint64_t now = nowUs();
  require(hub.primaryMetrics(now) == hub.metricsFor(sub, now), message);
}

enum class Owner { controller, viewer, rtc };

/** Hands input from a released controller to a new owner and checks the owner keeps streaming and driving flow while the released peer withholds ACKs. */
void releasedPeer(relay::StreamHub& hub, std::shared_ptr<FakeSourceState> src, Owner owner_kind, bool rtc_released, bool tcp,
                  bool reset) {
  Peer released, owner;
  released.sub = rtc_released ? hub.attach(relay::SubscriberRole::rtc, 100, false, released.rtcSinks())
                              : hub.attach(relay::SubscriberRole::controller, 100, false);
  hub.setInputOwner(released.sub->id);
  awaitFrame(hub, released, "the released controller did not receive the initial IDR");
  owner.sub = owner_kind == Owner::rtc ? hub.attach(relay::SubscriberRole::rtc, 101, false, owner.rtcSinks())
      : hub.attach(owner_kind == Owner::controller ? relay::SubscriberRole::controller : relay::SubscriberRole::watch, 101, false);
  hub.setInputOwner(owner_kind == Owner::viewer ? 0 : owner.sub->id);
  awaitFrame(hub, owner, "the new owner did not receive the initial IDR");

  const uint32_t target = reset ? 3u : tick(hub, {released.sub, owner.sub}, tcp) + 2u;
  for (uint32_t i = 0; i < target; ++i) {
    if (reset) { hub.suspendVideo(released.sub); hub.resumeVideo(released.sub); }
    tick(hub, {released.sub, owner.sub}, tcp);
    src->shade = uint8_t(40 + i * 30);
    src->damage();
    awaitFrame(hub, owner, "the owner stalled while the released controller withheld ACKs");
  }
  const uint32_t released_window = tick(hub, {released.sub, owner.sub}, tcp);
  if (!reset) {
    require(released.sub->flow.paused(nowUs()) || released.sub->flow.frames.size() >= released_window,
            "the released controller backed up no flow");
  }
  requireDriver(hub, owner.sub, "the released controller still drove flow control");
  require(hub.state() == relay::HubState::streaming, "the released controller stopped the stream");

  hub.detach(released.sub->id);
  hub.detach(owner.sub->id);
  require(hub.state() == relay::HubState::idle, "the released controller did not release the hub");
}
}  // namespace

int main() {
  using namespace relay;
  auto src = std::make_shared<FakeSourceState>();
  std::atomic<unsigned> wakes{0};
  StreamHub hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                [src] { return std::make_unique<FakeSource>(src); },
                [&] { ++wakes; });

  require(hub.state() == HubState::stopped, "initial hub state must be stopped");
  std::string err;
  require(hub.start(err), "hub.start failed");
  require(hub.state() == HubState::idle, "started hub must be idle");
  require(src->captures == 0, "idle hub must not capture");

  auto ctrl = hub.attach(SubscriberRole::controller, 10, true);
  require(ctrl && hub.state() == HubState::streaming && hub.subscriberCount() == 1, "controller attach failed");
  ViewerPacket p1;
  require(waitPacket(hub, ctrl, p1), "controller did not receive initial IDR");
  require(p1.sequence == 1 && p1.frame && p1.frame->keyframe, "first controller packet must be IDR");
  require(hub.markSent(ctrl, 1, nowUs()), "markSent ctrl 1 failed");
  require(hub.acknowledge(ctrl, 10, 1, nowUs(), 0), "ack ctrl 1 failed");

  auto watch = hub.attach(SubscriberRole::watch, 11, false);
  require(watch && hub.subscriberCount() == 2, "watch attach failed");
  src->shade = 120;
  src->damage();
  ViewerPacket c2, w1;
  require(waitPacket(hub, ctrl, c2), "controller did not receive second frame");
  require(hub.markSent(ctrl, c2.sequence, nowUs()), "markSent ctrl 2 failed");
  require(hub.acknowledge(ctrl, 10, c2.sequence, nowUs(), 0), "ack ctrl 2 failed");
  require(waitPacket(hub, watch, w1), "watch did not receive initial IDR");
  require(w1.sequence == 1 && w1.frame && w1.frame->keyframe, "first watch packet must be IDR");
  require(hub.markSent(watch, 1, nowUs()), "markSent watch 1 failed");
  require(hub.acknowledge(watch, 11, 1, nowUs(), 0), "ack watch 1 failed");

  std::mutex rtc_mtx;
  std::condition_variable rtc_cv;
  std::vector<std::pair<uint32_t, ViewerPacket>> rtc_frames;
  std::optional<std::pair<uint32_t, CursorImage>> rtc_cursor;
  uint32_t rtc_clipboard_gen = 0;
  auto rtc = hub.attach(SubscriberRole::rtc, 12, true, {
      [&](const std::shared_ptr<const EncodedFrame>& frame, uint32_t generation, uint32_t sequence) {
        require(hub.subscriberCount() > 0, "rtc frame callback could not inspect subscribers");
        {
          std::lock_guard<std::mutex> lock(rtc_mtx);
          rtc_frames.emplace_back(generation, ViewerPacket{sequence, frame});
        }
        rtc_cv.notify_all();
      },
      [&](uint32_t generation, const CursorImage& cursor) {
        require(hub.state() == HubState::streaming, "rtc cursor callback could not inspect hub state");
        {
          std::lock_guard<std::mutex> lock(rtc_mtx);
          rtc_cursor.emplace(generation, cursor);
        }
        rtc_cv.notify_all();
      },
      [&](uint32_t generation) {
        require(hub.state() == HubState::streaming, "rtc clipboard callback could not inspect hub state");
        rtc_clipboard_gen = generation;
      },
      {},
  });
  require(rtc && hub.subscriberCount() == 3, "rtc attach failed");
  hub.notifyClipboard();
  require(rtc_clipboard_gen == 12 && ctrl->clipboard_pending && !watch->clipboard_pending,
          "clipboard notices did not reach the opted-in RTC and WebSocket viewers");
  src->shade = 180;
  src->damage();

  {
    std::unique_lock<std::mutex> lock(rtc_mtx);
    require(rtc_cv.wait_for(lock, 3000ms, [&] { return !rtc_frames.empty() && rtc_cursor; }),
            "rtc did not receive frame and cursor");
    const auto& [generation, packet] = rtc_frames.front();
    require(generation == 12 && packet.sequence == 1 && packet.frame && packet.frame->keyframe,
            "rtc first frame must be an IDR with its own generation and sequence");
    require(rtc_cursor->first == 12 && rtc_cursor->second.rgba == std::vector<uint8_t>{0x12, 0x34, 0x56, 0xff},
            "rtc cursor callback did not receive viewer generation and RGBA payload");
  }
  require(!hub.acknowledge(rtc, 11, 1, nowUs(), 0), "rtc accepted an ACK for another viewer generation");
  require(hub.acknowledge(rtc, 12, 1, nowUs(), 0), "rtc could not acknowledge a frame without a socket write");
  require(!hub.acknowledge(rtc, 12, 1, nowUs(), 0), "rtc accepted a duplicate ACK");

  hub.detach(ctrl->id);
  require(hub.state() == HubState::streaming && hub.subscriberCount() == 2, "detach controller broke streaming");
  src->shade = 210;
  src->damage();
  ViewerPacket w_after;
  require(waitPacket(hub, watch, w_after), "watch stalled after controller detach");
  require(w_after.sequence >= 2, "watch sequence did not advance");
  require(hub.markSent(watch, w_after.sequence, nowUs()), "markSent watch after handoff failed");
  require(hub.acknowledge(watch, 11, w_after.sequence, nowUs(), 0), "ack watch after handoff failed");

  hub.detach(watch->id);
  auto nextRtcSequence = [&] {
    std::unique_lock<std::mutex> lock(rtc_mtx);
    const uint32_t previous = rtc_frames.back().second.sequence;
    hub.requestKeyframe();
    require(rtc_cv.wait_for(lock, 3000ms, [&] { return rtc_frames.back().second.sequence > previous; }),
            "rtc-only stream stalled while waiting for another frame");
    return rtc_frames.back().second.sequence;
  };
  const uint32_t skipped = nextRtcSequence();
  const uint32_t latest = nextRtcSequence();
  require(hub.acknowledge(rtc, 12, latest, nowUs(), 100), "rtc could not acknowledge after skipping a frame");
  require(!hub.acknowledge(rtc, 12, skipped, nowUs(), 0), "rtc accepted an ACK older than the last ACK");
  hub.detach(rtc->id);
  require(hub.state() == HubState::idle && hub.subscriberCount() == 0, "hub did not return to idle");

  {
    auto slow_watch = hub.attach(SubscriberRole::watch, 20, false);
    require(slow_watch != nullptr, "proxy-mode slow_watch attach failed");
    unsigned window = 0;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    hub.updateFlow(slow_watch, nowUs(), std::nullopt, window, deadline, lowat);
    ViewerPacket sw1;
    require(waitPacket(hub, slow_watch, sw1), "slow_watch did not receive initial IDR");
    require(sw1.frame && sw1.frame->keyframe, "slow_watch initial frame must be IDR");
    require(hub.markSent(slow_watch, sw1.sequence, nowUs()), "markSent slow_watch 1 failed");

    auto joining_ctrl = hub.attach(SubscriberRole::controller, 22, false);
    require(joining_ctrl != nullptr, "joining_ctrl attach failed");
    hub.updateFlow(joining_ctrl, nowUs(), std::nullopt, window, deadline, lowat);
    ViewerPacket jc1;
    require(waitPacket(hub, joining_ctrl, jc1), "controller stalled when watch withheld first ACK");
    require(jc1.sequence == 1 && jc1.frame && jc1.frame->keyframe, "joining_ctrl first packet must be IDR");
    require(hub.viewerState(joining_ctrl) == ViewerState::streaming, "joining_ctrl did not transition to streaming");
    require(hub.markSent(joining_ctrl, jc1.sequence, nowUs()), "markSent joining_ctrl 1 failed");
    require(hub.acknowledge(joining_ctrl, 22, jc1.sequence, nowUs(), 0), "ack joining_ctrl 1 failed");

    src->shade = 90;
    src->damage();
    ViewerPacket jc2;
    require(waitPacket(hub, joining_ctrl, jc2), "controller stalled on second frame while watch withheld ACK");
    require(jc2.sequence == 2, "controller second frame sequence mismatch");

    hub.detach(slow_watch->id);
    hub.detach(joining_ctrl->id);
    require(hub.state() == HubState::idle && hub.subscriberCount() == 0, "proxy-mode cleanup failed");
  }

  {
    auto stalled_watch = hub.attach(SubscriberRole::watch, 30, false);
    auto healthy_watch = hub.attach(SubscriberRole::watch, 31, false);
    require(stalled_watch && healthy_watch, "multi-watch attach failed");
    ViewerPacket s1, h1;
    require(waitPacket(hub, stalled_watch, s1), "stalled_watch initial IDR missing");
    require(waitPacket(hub, healthy_watch, h1), "healthy_watch initial IDR missing");
    require(hub.markSent(stalled_watch, s1.sequence, nowUs()), "markSent stalled_watch failed");
    require(hub.markSent(healthy_watch, h1.sequence, nowUs()), "markSent healthy_watch failed");
    require(hub.acknowledge(healthy_watch, 31, h1.sequence, nowUs(), 0), "ack healthy_watch 1 failed");

    unsigned window = 0;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    hub.updateFlow(stalled_watch, nowUs(), std::nullopt, window, deadline, lowat);

    for (uint32_t i = 0; i < 3; ++i) {
      src->shade = uint8_t(40 + i * 35);
      src->damage();
      ViewerPacket next;
      require(waitPacket(hub, healthy_watch, next), "healthy watch stalled by paused spectator");
      require(hub.markSent(healthy_watch, next.sequence, nowUs()), "markSent healthy_watch next failed");
      require(hub.acknowledge(healthy_watch, 31, next.sequence, nowUs(), 0), "ack healthy_watch next failed");
    }

    hub.detach(stalled_watch->id);
    hub.detach(healthy_watch->id);
    require(hub.state() == HubState::idle, "multi-watch cleanup failed");
  }

  {
    auto aged = hub.attach(SubscriberRole::watch, 40, false);
    require(aged != nullptr, "aged watch attach failed");
    const uint64_t attached = aged->attached_us;
    require(!hub.timedOut(aged, attached), "freshly attached subscriber should not time out");
    require(hub.timedOut(aged, attached + FlowControl::timeout_us), "unfulfilled initial IDR must time out");
    ViewerPacket a1;
    require(waitPacket(hub, aged, a1), "aged watch did not receive initial IDR");
    require(hub.markSent(aged, a1.sequence, nowUs()), "markSent aged 1 failed");
    require(hub.acknowledge(aged, 40, a1.sequence, nowUs(), 0), "ack aged 1 failed");
    const uint64_t later = attached + FlowControl::timeout_us * 2;
    aged->state = ViewerState::awaiting_idr;
    aged->awaiting_idr_since_us = later;
    require(!hub.timedOut(aged, later), "established subscriber entering awaiting_idr timed out immediately");
    require(hub.timedOut(aged, later + FlowControl::timeout_us), "awaiting_idr recovery deadline was not enforced");
    hub.detach(aged->id);
  }

  {
    uint32_t watch_rtc_clipboard_gen = 0;
    auto watch_rtc = hub.attach(SubscriberRole::watch, 50, true, {
        [](const std::shared_ptr<const EncodedFrame>&, uint32_t, uint32_t) {},
        {},
        [&watch_rtc_clipboard_gen](uint32_t generation) { watch_rtc_clipboard_gen = generation; },
        {},
    });
    require(watch_rtc != nullptr, "view-only RTC attach failed");
    auto watch_ws = hub.attach(SubscriberRole::watch, 51, true);
    require(watch_ws != nullptr, "view-only WebSocket attach failed");
    hub.notifyClipboard();
    require(watch_rtc_clipboard_gen == 0, "view-only RTC subscriber received a clipboard notice");
    require(!watch_ws->clipboard_pending, "view-only WebSocket subscriber received a clipboard notice");
    hub.detach(watch_rtc->id);
    hub.detach(watch_ws->id);
    require(hub.state() == HubState::idle, "view-only clipboard cleanup failed");
  }

  {
    auto audio_src = std::make_shared<FakeSourceState>();
    StreamHub audio_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [audio_src] { return std::make_unique<FakeSource>(audio_src); }, [] {});
    std::string audio_err;
    require(audio_hub.start(audio_err), "audio-only hub start failed");
    auto audio_only = audio_hub.attach(SubscriberRole::watch, 20, false, {}, {false, AudioFormat::pcm});
    require(audio_only != nullptr, "audio-only attach failed");
    require(audio_hub.viewerState(audio_only) == ViewerState::suspended, "audio-only attach must start suspended");
    require(audio_hub.state() == HubState::idle, "audio-only attach must leave video idle");
    audio_src->shade = 200;
    audio_src->damage();
    std::this_thread::sleep_for(200ms);
    require(audio_src->captures == 0, "audio-only attach captured video");
    std::optional<ViewerPacket> audio_packet;
    std::optional<CursorImage> audio_cursor;
    bool audio_failed = true, audio_more = false;
    require(!audio_hub.popOutbound(audio_only, audio_packet, audio_cursor, audio_failed, audio_more),
            "suspended audio-only subscriber returned a packet");
    require(!audio_failed, "suspended audio-only subscriber reported failure");
    audio_hub.stop();
  }

  {
    auto suspend_src = std::make_shared<FakeSourceState>();
    StreamHub suspend_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                          [suspend_src] { return std::make_unique<FakeSource>(suspend_src); }, [] {});
    std::string suspend_err;
    require(suspend_hub.start(suspend_err), "suspend hub start failed");
    auto suspend_ctrl = suspend_hub.attach(SubscriberRole::controller, 50, true);
    ViewerPacket sus1;
    require(waitPacket(suspend_hub, suspend_ctrl, sus1), "suspend controller did not receive initial IDR");
    require(suspend_hub.markSent(suspend_ctrl, sus1.sequence, nowUs()), "markSent suspend controller failed");
    require(suspend_hub.acknowledge(suspend_ctrl, 50, sus1.sequence, nowUs(), 0), "ack suspend controller failed");
    suspend_hub.suspendVideo(suspend_ctrl);
    require(suspend_hub.viewerState(suspend_ctrl) == ViewerState::suspended, "suspendVideo did not suspend");
    require(suspend_hub.state() == HubState::idle, "suspendVideo did not stop video");
    std::this_thread::sleep_for(50ms);
    const unsigned suspend_captures = suspend_src->captures;
    suspend_src->shade = 100;
    suspend_src->damage();
    std::this_thread::sleep_for(200ms);
    require(suspend_src->captures == suspend_captures, "suspended subscriber kept video capturing");
    std::optional<ViewerPacket> sus_packet;
    std::optional<CursorImage> sus_cursor;
    bool sus_failed = true, sus_more = false;
    require(!suspend_hub.popOutbound(suspend_ctrl, sus_packet, sus_cursor, sus_failed, sus_more),
            "suspended subscriber returned a packet");
    require(!sus_failed, "suspended subscriber reported failure");
    require(!suspend_hub.acknowledge(suspend_ctrl, 50, sus1.sequence, nowUs(), 0),
            "suspended subscriber accepted an ACK");
    suspend_hub.detach(suspend_ctrl->id);
    suspend_hub.stop();
  }

  {
    auto resume_src = std::make_shared<FakeSourceState>();
    StreamHub resume_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                         [resume_src] { return std::make_unique<FakeSource>(resume_src); }, [] {});
    std::string resume_err;
    require(resume_hub.start(resume_err), "resume hub start failed");
    auto resume_ctrl = resume_hub.attach(SubscriberRole::controller, 51, true);
    ViewerPacket res1;
    require(waitPacket(resume_hub, resume_ctrl, res1), "resume controller did not receive initial IDR");
    require(resume_hub.markSent(resume_ctrl, res1.sequence, nowUs()), "markSent resume controller failed");
    require(resume_hub.acknowledge(resume_ctrl, 51, res1.sequence, nowUs(), 0), "ack resume controller failed");
    resume_hub.suspendVideo(resume_ctrl);
    require(resume_hub.viewerState(resume_ctrl) == ViewerState::suspended, "resume setup did not suspend");
    require(resume_hub.state() == HubState::idle, "resume setup did not stop video");
    resume_hub.resumeVideo(resume_ctrl);
    require(resume_hub.viewerState(resume_ctrl) == ViewerState::awaiting_idr, "resumeVideo did not await an IDR");
    require(resume_hub.state() == HubState::streaming, "resumeVideo did not restart video");
    ViewerPacket res2;
    require(waitPacket(resume_hub, resume_ctrl, res2), "resumed controller did not receive a frame");
    require(res2.frame && res2.frame->keyframe, "resumed stream must start with a keyframe");
    require(res2.sequence == res1.sequence + 1, "resumed stream must continue the wire sequence");
    resume_hub.detach(resume_ctrl->id);
    resume_hub.stop();
  }

  {
    auto pair_src = std::make_shared<FakeSourceState>();
    StreamHub pair_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                       [pair_src] { return std::make_unique<FakeSource>(pair_src); }, [] {});
    std::string pair_err;
    require(pair_hub.start(pair_err), "pair hub start failed");
    auto pair_keep = pair_hub.attach(SubscriberRole::watch, 60, false);
    auto pair_pause = pair_hub.attach(SubscriberRole::watch, 61, false);
    ViewerPacket pk1, pp1;
    require(waitPacket(pair_hub, pair_keep, pk1), "pair keep did not receive initial IDR");
    require(waitPacket(pair_hub, pair_pause, pp1), "pair pause did not receive initial IDR");
    require(pair_hub.markSent(pair_keep, pk1.sequence, nowUs()), "markSent pair keep failed");
    require(pair_hub.markSent(pair_pause, pp1.sequence, nowUs()), "markSent pair pause failed");
    require(pair_hub.acknowledge(pair_keep, 60, pk1.sequence, nowUs(), 0), "ack pair keep failed");
    require(pair_hub.acknowledge(pair_pause, 61, pp1.sequence, nowUs(), 0), "ack pair pause failed");
    pair_hub.suspendVideo(pair_pause);
    require(pair_hub.viewerState(pair_pause) == ViewerState::suspended, "pair pause did not suspend");
    require(pair_hub.state() == HubState::streaming, "suspending one of two video subscribers stopped video");
    pair_src->shade = 150;
    pair_src->damage();
    ViewerPacket pk2;
    require(waitPacket(pair_hub, pair_keep, pk2), "active subscriber stalled after peer suspension");
    require(pk2.sequence > pk1.sequence, "active subscriber sequence did not advance");
    std::optional<ViewerPacket> pair_packet;
    std::optional<CursorImage> pair_cursor;
    bool pair_failed = true, pair_more = false;
    require(!pair_hub.popOutbound(pair_pause, pair_packet, pair_cursor, pair_failed, pair_more),
            "suspended peer received a frame while the other streamed");
    pair_hub.detach(pair_pause->id);
    require(pair_hub.state() == HubState::streaming, "detaching a suspended subscriber stopped video");
    require(pair_hub.subscriberCount() == 1, "detaching a suspended subscriber lost the active one");
    pair_src->shade = 90;
    pair_src->damage();
    ViewerPacket pk3;
    require(waitPacket(pair_hub, pair_keep, pk3), "active subscriber stalled after suspended peer detach");
    pair_hub.detach(pair_keep->id);
    require(pair_hub.state() == HubState::idle, "pair hub did not return to idle");
    pair_hub.stop();
  }

  {
    auto skip_src = std::make_shared<FakeSourceState>();
    StreamHub skip_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                       [skip_src] { return std::make_unique<FakeSource>(skip_src); }, [] {});
    std::string skip_err;
    require(skip_hub.start(skip_err), "skip hub start failed");
    auto skip_ctrl = skip_hub.attach(SubscriberRole::controller, 70, false);
    ViewerPacket sk1;
    require(waitPacket(skip_hub, skip_ctrl, sk1), "skip controller did not receive initial IDR");
    require(skip_hub.markSent(skip_ctrl, sk1.sequence, nowUs()), "markSent skip controller failed");
    require(skip_hub.acknowledge(skip_ctrl, 70, sk1.sequence, nowUs(), 0), "ack skip controller failed");
    auto skip_watch = skip_hub.attach(SubscriberRole::watch, 71, false);
    ViewerPacket sw1;
    require(waitPacket(skip_hub, skip_watch, sw1), "skip watch did not receive initial IDR");
    require(sw1.frame && sw1.frame->keyframe, "skip watch initial frame must be IDR");
    require(skip_hub.markSent(skip_watch, sw1.sequence, nowUs()), "markSent skip watch failed");
    require(skip_hub.acknowledge(skip_watch, 71, sw1.sequence, nowUs(), 0), "ack skip watch failed");
    skip_hub.suspendVideo(skip_ctrl);
    require(skip_hub.viewerState(skip_ctrl) == ViewerState::suspended, "skip controller did not suspend");
    require(skip_hub.state() == HubState::streaming, "suspended controller stopped video for the watch");
    skip_src->shade = 130;
    skip_src->damage();
    ViewerPacket sw2;
    require(waitPacket(skip_hub, skip_watch, sw2), "watch stalled while a suspended controller held the driver");
    require(sw2.sequence > sw1.sequence, "watch sequence did not advance past the suspended controller");
    require(!skip_hub.acknowledge(skip_ctrl, 70, sk1.sequence, nowUs(), 0), "suspended controller ACKed a frame");
    skip_hub.detach(skip_ctrl->id);
    require(skip_hub.state() == HubState::streaming, "detaching the suspended controller stopped video");
    skip_hub.detach(skip_watch->id);
    require(skip_hub.state() == HubState::idle, "skip hub did not return to idle");
    skip_hub.stop();
  }

  {
    auto mixed_src = std::make_shared<FakeSourceState>();
    StreamHub mixed_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [mixed_src] { return std::make_unique<FakeSource>(mixed_src); }, [] {});
    std::string mixed_err;
    require(mixed_hub.start(mixed_err), "mixed hub start failed");
    auto mixed_ctrl = mixed_hub.attach(SubscriberRole::controller, 80, false);
    ViewerPacket mx1;
    require(waitPacket(mixed_hub, mixed_ctrl, mx1), "mixed controller did not receive initial IDR");
    require(mixed_hub.markSent(mixed_ctrl, mx1.sequence, nowUs()), "markSent mixed controller failed");
    require(mixed_hub.acknowledge(mixed_ctrl, 80, mx1.sequence, nowUs(), 0), "ack mixed controller failed");
    auto mixed_audio = mixed_hub.attach(SubscriberRole::watch, 81, false, {}, {false, AudioFormat::pcm});
    require(mixed_audio != nullptr && mixed_hub.viewerState(mixed_audio) == ViewerState::suspended,
            "mixed audio-only subscribe failed");
    require(mixed_hub.state() == HubState::streaming, "mixed hub stopped video with a video controller attached");
    mixed_hub.detach(mixed_ctrl->id);
    require(mixed_hub.state() == HubState::idle, "detaching the last video subscriber must stop video");
    require(mixed_hub.subscriberCount() == 1, "detaching the controller lost the suspended subscriber");
    std::this_thread::sleep_for(50ms);
    const unsigned mixed_captures = mixed_src->captures;
    mixed_src->shade = 170;
    mixed_src->damage();
    std::this_thread::sleep_for(200ms);
    require(mixed_src->captures == mixed_captures, "video kept capturing with only suspended subscribers left");
    mixed_hub.detach(mixed_audio->id);
    require(mixed_hub.state() == HubState::idle && mixed_hub.subscriberCount() == 0,
            "mixed hub did not stay idle after the suspended subscriber left");
    mixed_hub.stop();
  }

  {
    auto rec_src = std::make_shared<FakeSourceState>();
    std::atomic<int> starts{0};
    StreamHub rec_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                      [rec_src, &starts]() -> std::unique_ptr<CaptureSource> {
                        if (starts++ == 1) return nullptr;
                        return std::make_unique<FakeSource>(rec_src);
                      },
                      [] {});
    rec_hub.setRecoveryMode(true, false);
    std::string rec_err;
    require(rec_hub.start(rec_err), "recovery hub start failed");
    auto first_viewer = rec_hub.attach(SubscriberRole::controller, 90, false);
    ViewerPacket p1;
    require(waitPacket(rec_hub, first_viewer, p1), "first recovery viewer did not receive initial IDR");
    require(rec_hub.markSent(first_viewer, p1.sequence, nowUs()), "markSent first recovery viewer failed");
    require(rec_hub.acknowledge(first_viewer, 90, p1.sequence, nowUs(), 0), "ack first recovery viewer failed");
    rec_err.clear();
    require(!rec_hub.restart(rec_err) && !rec_err.empty(), "expected first restart to fail");
    require(!rec_hub.timedOut(first_viewer, nowUs() + FlowControl::timeout_us + 1000),
            "recoverable error must not time out an active viewer during recovery");
    rec_hub.detach(first_viewer->id);
    auto reconnected = rec_hub.attach(SubscriberRole::controller, 91, false);
    require(reconnected != nullptr, "viewer must be able to reconnect while capture is failed");
    require(!rec_hub.timedOut(reconnected, nowUs() + FlowControl::timeout_us + 1000),
            "reconnected viewer must not time out awaiting IDR during active recovery");
    unsigned w = 0;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    const uint64_t later = nowUs() + FlowControl::timeout_us + 1000;
    rec_hub.updateFlow(reconnected, later, std::nullopt, w, deadline, lowat);
    require(deadline > later, "awaiting_idr deadline must not fire early while recovery is active");
    rec_err.clear();
    require(rec_hub.restart(rec_err), "second recovery restart failed");
    rec_src->shade = 210;
    rec_src->damage();
    ViewerPacket p2;
    require(waitPacket(rec_hub, reconnected, p2), "reconnected viewer did not receive IDR after recovery");
    require(p2.frame && p2.frame->keyframe, "reconnected viewer first frame after recovery must be IDR");
    rec_hub.setRecoveryExhausted(true);
    rec_hub.detach(reconnected->id);
    rec_hub.stop();
  }
  for (const auto owner : {Owner::controller, Owner::viewer}) {
    releasedPeer(hub, src, owner, false, false, false);
    releasedPeer(hub, src, owner, false, true, false);
    releasedPeer(hub, src, owner, false, false, true);
  }
  releasedPeer(hub, src, Owner::rtc, false, false, false);
  releasedPeer(hub, src, Owner::viewer, true, false, true);

  {
    Peer ctrl, viewer;
    ctrl.sub = hub.attach(SubscriberRole::controller, 150, false);
    hub.setInputOwner(ctrl.sub->id);
    awaitFrame(hub, ctrl, "the handoff controller did not receive the initial IDR");
    viewer.sub = hub.attach(SubscriberRole::watch, 151, false);
    awaitFrame(hub, viewer, "the handoff spectator did not receive the initial IDR");

    auto stall = [&](uint32_t base) {
      ackAll(hub, ctrl.sub);
      ackAll(hub, viewer.sub);
      for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t window = tick(hub, {ctrl.sub, viewer.sub});
        if (ctrl.sub->flow.paused(nowUs()) || ctrl.sub->flow.frames.size() >= window) break;
        src->shade = uint8_t(base + i * 20);
        src->damage();
        awaitFrame(hub, viewer, "the spectator did not receive a frame while filling the owner window");
      }
      tick(hub, {ctrl.sub, viewer.sub});
      src->shade = uint8_t(base + 120);
      src->damage();
      std::this_thread::sleep_for(50ms);
      require(!ackAll(hub, viewer.sub), "a stalled input owner did not hold back the shared video");
    };

    stall(120);
    hub.setInputOwner(0);
    src->damage();
    awaitFrame(hub, viewer, "releasing input did not unstall capture immediately", 700ms);
    hub.setInputOwner(ctrl.sub->id);
    stall(160);
    hub.setInputOwner(viewer.sub->id);
    src->damage();
    awaitFrame(hub, viewer, "handing input to a new owner did not unstall capture immediately", 700ms);
    requireDriver(hub, viewer.sub, "the new input owner did not take flow control");

    hub.detach(ctrl.sub->id);
    hub.detach(viewer.sub->id);
    require(hub.state() == HubState::idle, "the input handoff did not release the hub");
  }

  {
    auto resize_state = std::make_shared<ResizeState>();
    StreamHub resize_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                         [resize_state] { return std::make_unique<ResizingSource>(resize_state); }, [] {});
    std::string resize_err;
    require(resize_hub.start(resize_err), "resize hub start failed");
    auto viewer = resize_hub.attach(SubscriberRole::watch, 200, false);
    require(viewer != nullptr, "resize viewer attach failed");
    ViewerPacket first;
    require(waitPacket(resize_hub, viewer, first), "resize viewer did not receive the initial IDR");
    require(first.frame && first.frame->width == 640 && first.frame->height == 360,
            "resize viewer first frame must be 640x360");
    const uint32_t old_generation = first.generation;
    require(old_generation == 200, "resize viewer generation mismatch");
    require(resize_hub.markSent(viewer, first.sequence, nowUs()), "markSent resize first frame failed");
    require(resize_hub.acknowledge(viewer, old_generation, first.sequence, nowUs(), 0), "ack resize first frame failed");

    resize_state->setSize(960, 540);
    resize_state->pending.store(SourceChange::rebind);
    resize_state->damage();

    ViewerPacket resized;
    bool got = false;
    const auto deadline = std::chrono::steady_clock::now() + 3000ms;
    while (!got && std::chrono::steady_clock::now() < deadline) {
      ViewerPacket next;
      if (!waitPacket(resize_hub, viewer, next)) continue;
      if (next.generation == old_generation) {
        resize_hub.markSent(viewer, next.sequence, nowUs());
        resize_hub.acknowledge(viewer, next.generation, next.sequence, nowUs(), 0);
        continue;
      }
      resized = next;
      got = true;
    }
    require(got, "resize viewer did not receive a frame on the new generation");
    require(resized.frame && resized.frame->keyframe, "first frame after resize must be an IDR");
    require(resized.frame->width == 960 && resized.frame->height == 540, "resized frame must be 960x540");
    require(resized.sequence == 1, "resize must reset the wire sequence");
    require(resized.generation != old_generation, "resize must bump the viewer generation");
    require(resize_hub.acceptsGeneration(viewer, old_generation),
            "the previous generation must be accepted before the first new ACK");
    require(resize_hub.markSent(viewer, resized.sequence, nowUs()), "markSent resized frame failed");
    require(resize_hub.acknowledge(viewer, resized.generation, resized.sequence, nowUs(), 0),
            "ack resized frame failed");
    require(!resize_hub.acceptsGeneration(viewer, old_generation),
            "the previous generation must be rejected after the new ACK");
    resize_hub.detach(viewer->id);
    require(resize_hub.state() == HubState::idle, "resize hub did not return to idle");
    resize_hub.stop();
  }

  {
    auto quiet_src = std::make_shared<FakeSourceState>();
    StreamHub quiet_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [quiet_src] { return std::make_unique<FakeSource>(quiet_src); }, [] {});
    std::string quiet_err;
    require(quiet_hub.start(quiet_err), "quiet damage hub start failed");
    quiet_src->pushDamage(DamageKind::rects, {{4, 4, 32, 32}});
    quiet_src->damage();
    std::this_thread::sleep_for(150ms);
    require(!quiet_src->damage_observe_enabled.load(), "damage observation enabled without an observer");
    require(quiet_src->consume_damage_calls == 0, "consumeDamage ran with zero observers");
    require(quiet_src->captures == 0 && quiet_hub.stats().captures == 0 && quiet_hub.stats().encoded == 0,
            "idle hub with pending damage captured or encoded");
    quiet_hub.stop();
  }

  {
    auto idle_src = std::make_shared<FakeSourceState>();
    StreamHub idle_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                       [idle_src] { return std::make_unique<FakeSource>(idle_src); }, [] {});
    std::string idle_err;
    require(idle_hub.start(idle_err), "idle observation hub start failed");

    idle_src->pushDamage(DamageKind::rects, {{1, 2, 3, 4}});
    idle_src->damage();

    std::mutex damage_mutex;
    std::condition_variable damage_cv;
    std::vector<DamageEvent> events;
    idle_hub.setDamageSink([&](DamageEvent event) {
      {
        std::lock_guard<std::mutex> lock(damage_mutex);
        events.push_back(std::move(event));
      }
      damage_cv.notify_all();
    });
    idle_hub.setDamageObserved(true);

    auto waitForEvents = [&](size_t count) {
      std::unique_lock<std::mutex> lock(damage_mutex);
      return damage_cv.wait_for(lock, 3000ms, [&] { return events.size() >= count; });
    };
    const auto settle_deadline = std::chrono::steady_clock::now() + 3000ms;
    while ((!idle_src->damage_observe_enabled.load() || idle_src->consume_damage_calls.load() == 0) &&
           std::chrono::steady_clock::now() < settle_deadline) {
      std::this_thread::sleep_for(5ms);
    }
    require(idle_src->damage_observe_enabled.load(), "idle observer did not enable source damage observation");
    require(idle_src->consume_damage_calls.load() > 0, "idle observer did not discard stale damage");
    std::this_thread::sleep_for(50ms);
    {
      std::lock_guard<std::mutex> lock(damage_mutex);
      require(events.empty(), "stale pre-subscription damage was emitted");
    }

    idle_src->pushDamage(DamageKind::rects, {{-10, -5, 100, 100}, {600, 340, 60, 40}, {700, 400, 10, 10}});
    idle_src->damage();
    require(waitForEvents(1), "idle observer did not receive rect damage event");
    {
      std::lock_guard<std::mutex> lock(damage_mutex);
      const DamageEvent& event = events[0];
      require(event.sequence == 1, "first damage event sequence must be 1");
      require(event.kind == DamageKind::rects, "first damage event must be rects");
      require(event.width == 640 && event.height == 360, "damage event geometry mismatch");
      require(event.timestamp_us > 0, "damage event timestamp missing");
      require(event.rects.size() == 2, "damage event did not clamp and drop rects");
      require(event.rects[0].x == 0 && event.rects[0].y == 0 && event.rects[0].width == 90 &&
              event.rects[0].height == 95, "damage event did not clamp negative rect");
      require(event.rects[1].x == 600 && event.rects[1].y == 340 && event.rects[1].width == 40 &&
              event.rects[1].height == 20, "damage event did not clamp bottom-right rect");
    }

    idle_src->pushDamage(DamageKind::full);
    idle_src->damage();
    require(waitForEvents(2), "idle observer did not receive full damage event");
    {
      std::lock_guard<std::mutex> lock(damage_mutex);
      require(events[1].sequence == 2 && events[1].kind == DamageKind::full && events[1].rects.empty(),
              "full damage event mismatch");
    }

    const unsigned clipped_calls = idle_src->consume_damage_calls.load();
    idle_src->pushDamage(DamageKind::rects, {{700, 400, 10, 10}});
    idle_src->damage();
    const auto clipped_deadline = std::chrono::steady_clock::now() + 3000ms;
    while (idle_src->consume_damage_calls.load() == clipped_calls &&
           std::chrono::steady_clock::now() < clipped_deadline) {
      std::this_thread::sleep_for(5ms);
    }
    require(idle_src->consume_damage_calls.load() > clipped_calls, "clipped damage report was not consumed");
    std::this_thread::sleep_for(50ms);
    {
      std::lock_guard<std::mutex> lock(damage_mutex);
      require(events.size() == 2, "fully clipped damage rect emitted an event");
    }

    idle_src->pushDamage(DamageKind::rects, {{10, 10, 20, 20}});
    idle_src->damage();
    require(waitForEvents(3), "idle observer did not receive second rect damage event");
    {
      std::lock_guard<std::mutex> lock(damage_mutex);
      require(events[2].sequence == 3, "dropped empty rect event incremented the damage sequence");
      require(events[2].kind == DamageKind::rects && events[2].rects.size() == 1 &&
              events[2].rects[0].x == 10 && events[2].rects[0].y == 10 &&
              events[2].rects[0].width == 20 && events[2].rects[0].height == 20,
              "second rect damage event mismatch");
    }

    require(idle_src->captures == 0, "idle observation read pixels");
    require(idle_hub.stats().captures == 0 && idle_hub.stats().encoded == 0,
            "idle damage observation captured or encoded frames");
    require(idle_hub.state() == HubState::idle, "idle observation hub left idle state");
    idle_hub.stop();
  }

  {
    auto live_src = std::make_shared<FakeSourceState>();
    StreamHub live_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                       [live_src] { return std::make_unique<FakeSource>(live_src); }, [] {});
    std::string live_err;
    require(live_hub.start(live_err), "live damage hub start failed");
    auto live_viewer = live_hub.attach(SubscriberRole::watch, 300, false);
    require(live_viewer != nullptr, "live damage viewer attach failed");
    ViewerPacket live_first;
    require(waitPacket(live_hub, live_viewer, live_first), "live damage viewer did not receive initial IDR");
    require(live_first.frame && live_first.frame->keyframe, "live damage initial frame must be IDR");
    require(live_hub.markSent(live_viewer, live_first.sequence, nowUs()),
            "markSent live damage initial frame failed");
    require(live_hub.acknowledge(live_viewer, 300, live_first.sequence, nowUs(), 0),
            "ack live damage initial frame failed");

    std::mutex damage_mutex;
    std::condition_variable damage_cv;
    std::vector<DamageEvent> events;
    std::atomic<int> live_ready{0};
    live_hub.setDamageSink([&](DamageEvent event) {
      {
        std::lock_guard<std::mutex> lock(damage_mutex);
        events.push_back(std::move(event));
      }
      damage_cv.notify_all();
    });
    live_hub.setDamageReadySink([&](uint64_t, int, int) { ++live_ready; });
    live_hub.setDamageObserved(true);
    require(waitUntil([&] { return live_ready.load() > 0; }), "live damage observation did not arm");
    live_src->setChangedRects({{32, 32, 64, 64}});

    size_t seen_events = 0;
    uint64_t last_damage_sequence = 0;
    for (uint32_t i = 0; i < 3; ++i) {
      live_src->shade = uint8_t(90 + i * 40);
      live_src->pushDamage(DamageKind::rects, {{32, 32, 64, 64}});
      live_src->damage();
      ViewerPacket packet;
      require(waitPacket(live_hub, live_viewer, packet),
              "streaming viewer starved while damage observation was active");
      require(live_hub.markSent(live_viewer, packet.sequence, nowUs()),
              "markSent streaming damage frame failed");
      require(live_hub.acknowledge(live_viewer, 300, packet.sequence, nowUs(), 0),
              "ack streaming damage frame failed");
      bool got_damage = false;
      {
        std::unique_lock<std::mutex> lock(damage_mutex);
        require(damage_cv.wait_for(lock, 3000ms, [&] {
                  for (size_t idx = seen_events; idx < events.size(); ++idx) {
                    if (events[idx].kind == DamageKind::rects) return true;
                  }
                  return false;
                }),
                "streaming capture did not emit a matching rect damage event");
        for (size_t idx = seen_events; idx < events.size(); ++idx) {
          const DamageEvent& event = events[idx];
          require(event.sequence > last_damage_sequence, "streaming damage event sequence did not advance");
          last_damage_sequence = event.sequence;
          require(event.width == 640 && event.height == 360, "streaming damage event geometry mismatch");
          require(event.rects.size() == 1 && event.rects[0].x == 32 && event.rects[0].y == 32 &&
                  event.rects[0].width == 64 && event.rects[0].height == 64,
                  "streaming damage event did not match the dirty rect");
          got_damage = true;
        }
        seen_events = events.size();
      }
      require(got_damage, "streaming capture did not emit a matching rect damage event");
    }
    require(live_hub.stats().captures >= 4 && live_hub.stats().encoded >= 4,
            "streaming observation did not encode every captured frame");
    const uint64_t encoded_before_same = live_hub.stats().encoded;
    live_src->pushDamage(DamageKind::rects, {{32, 32, 64, 64}});
    live_src->damage();
    {
      std::unique_lock<std::mutex> lock(damage_mutex);
      require(damage_cv.wait_for(lock, 3000ms, [&] { return events.size() > seen_events; }),
              "unchanged-plane streaming damage did not emit");
      const DamageEvent& event = events.back();
      require(event.sequence > last_damage_sequence && event.kind == DamageKind::rects &&
                  event.rects.size() == 1 && event.rects[0].x == 32 && event.rects[0].y == 32,
              "unchanged-plane streaming damage payload mismatch");
      last_damage_sequence = event.sequence;
      seen_events = events.size();
    }
    require(live_hub.stats().encoded == encoded_before_same,
            "unchanged-plane streaming damage unexpectedly encoded a frame");

    live_src->setChangedRects({});
    live_src->damage();
    std::this_thread::sleep_for(60ms);
    {
      std::lock_guard<std::mutex> lock(damage_mutex);
      require(events.size() == seen_events, "empty-region wakeup emitted phantom damage");
    }

    live_hub.detach(live_viewer->id);
    require(live_hub.state() == HubState::idle, "live damage hub did not return to idle after detach");
    std::this_thread::sleep_for(50ms);
    const uint64_t encoded_before_idle = live_hub.stats().encoded;
    const unsigned captures_before_idle = live_src->captures.load();
    const unsigned consume_before_idle = live_src->consume_damage_calls.load();
    size_t idle_events_before = 0;
    {
      std::lock_guard<std::mutex> lock(damage_mutex);
      idle_events_before = events.size();
    }
    live_src->pushDamage(DamageKind::rects, {{8, 8, 16, 16}});
    live_src->damage();
    {
      std::unique_lock<std::mutex> lock(damage_mutex);
      require(damage_cv.wait_for(lock, 3000ms, [&] { return events.size() > idle_events_before; }),
              "idle damage after viewer detach was not emitted");
      const DamageEvent& event = events[idle_events_before];
      require(event.kind == DamageKind::rects && event.rects.size() == 1 && event.rects[0].x == 8 &&
              event.rects[0].y == 8 && event.rects[0].width == 16 && event.rects[0].height == 16,
              "idle damage after viewer detach had wrong rects");
      require(event.sequence > last_damage_sequence,
              "idle damage sequence did not continue monotonically after detach");
    }
    require(live_src->consume_damage_calls.load() > consume_before_idle,
            "idle damage after viewer detach did not use consumeDamage");
    require(live_src->captures.load() == captures_before_idle,
            "idle damage after viewer detach captured pixels");
    require(live_hub.stats().encoded == encoded_before_idle,
            "idle damage after viewer detach encoded frames");
    live_hub.stop();
  }

  {
    auto baseline_src = std::make_shared<FakeSourceState>();
    StreamHub baseline_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                           [baseline_src] { return std::make_unique<FakeSource>(baseline_src); }, [] {});
    std::string baseline_err;
    require(baseline_hub.start(baseline_err), "admitted baseline hub start failed");
    auto baseline_viewer = baseline_hub.attach(SubscriberRole::watch, 310, false);
    require(baseline_viewer != nullptr, "admitted baseline viewer attach failed");
    ViewerPacket baseline_first;
    require(waitPacket(baseline_hub, baseline_viewer, baseline_first),
            "admitted baseline viewer did not receive initial IDR");
    require(baseline_first.frame && baseline_first.frame->keyframe,
            "admitted baseline initial frame must be IDR");
    require(baseline_hub.markSent(baseline_viewer, baseline_first.sequence, nowUs()),
            "markSent admitted baseline initial frame failed");
    require(baseline_hub.acknowledge(baseline_viewer, 310, baseline_first.sequence, nowUs(), 0),
            "ack admitted baseline initial frame failed");

    baseline_src->pushDamage(DamageKind::rects, {{8, 8, 24, 24}});
    const unsigned baseline_captures = baseline_src->captures.load();
    const unsigned baseline_consumes = baseline_src->consume_damage_calls.load();

    DamageWatch watch;
    baseline_hub.setDamageSink(watch.sink());
    baseline_hub.setDamageReadySink(watch.readySink());
    baseline_hub.setDamageObserved(true);
    require(watch.waitReady(1), "admitted baseline observation did not arm");
    require(baseline_src->consume_damage_calls.load() > baseline_consumes,
            "admitted baseline did not discard pre-subscription damage before ready");
    ViewerPacket baseline_refresh;
    require(waitPacket(baseline_hub, baseline_viewer, baseline_refresh),
            "admitted baseline did not refresh video for discarded damage");
    require(baseline_refresh.frame && baseline_refresh.frame->keyframe,
            "admitted baseline refresh must be a full IDR");
    require(baseline_src->captures.load() > baseline_captures,
            "admitted baseline did not capture a refresh frame");
    require(baseline_hub.markSent(baseline_viewer, baseline_refresh.sequence, nowUs()),
            "markSent admitted baseline refresh failed");
    require(baseline_hub.acknowledge(baseline_viewer, 310, baseline_refresh.sequence, nowUs(), 0),
            "ack admitted baseline refresh failed");
    std::this_thread::sleep_for(50ms);
    require(watch.eventCount() == 0,
            "pre-subscription damage emitted an event during an admitted video session");

    baseline_src->setChangedRects({{16, 16, 32, 32}});
    baseline_src->pushDamage(DamageKind::rects, {{16, 16, 32, 32}});
    baseline_src->shade = 150;
    baseline_src->damage();
    ViewerPacket baseline_after;
    require(waitPacket(baseline_hub, baseline_viewer, baseline_after),
            "admitted baseline viewer stalled after post-arm damage");
    require(watch.waitEvents(1), "admitted baseline observer did not receive post-arm damage");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      require(watch.events[0].kind == DamageKind::rects && watch.events[0].rects.size() == 1 &&
              watch.events[0].rects[0].x == 16 && watch.events[0].rects[0].y == 16 &&
              watch.events[0].rects[0].width == 32 && watch.events[0].rects[0].height == 32,
              "admitted baseline post-arm damage event mismatch");
    }
    baseline_hub.markSent(baseline_viewer, baseline_after.sequence, nowUs());
    baseline_hub.acknowledge(baseline_viewer, 310, baseline_after.sequence, nowUs(), 0);
    baseline_hub.detach(baseline_viewer->id);
    baseline_hub.stop();
  }

  {
    SurfacePlan plan;
    plan.state = SurfaceFitState::scaled_requested;
    plan.source_width = 1280;
    plan.source_height = 720;
    plan.stream_width = 640;
    plan.stream_height = 360;
    auto probe = std::make_unique<DamageProbeSource>(1280, 720);
    auto* raw_probe = probe.get();
    ScaledCaptureSource scaled(std::move(probe), plan);
    scaled.setDamageObserve(true);
    require(raw_probe->observe_enabled, "ScaledCaptureSource did not forward setDamageObserve");
    require(scaled.dimensions() == std::pair<int, int>{640, 360}, "ScaledCaptureSource dimensions mismatch");

    raw_probe->push({DamageKind::none, {}});
    const DamageReport none_report = scaled.consumeDamage();
    require(none_report.kind == DamageKind::none && none_report.rects.empty(),
            "ScaledCaptureSource turned none damage into something else");

    raw_probe->push({DamageKind::full, {}});
    const DamageReport full_report = scaled.consumeDamage();
    require(full_report.kind == DamageKind::full && full_report.rects.empty(),
            "ScaledCaptureSource did not preserve full damage");

    raw_probe->push({DamageKind::rects, {{100, 50, 200, 100}, {-20, -10, 30, 20}}});
    const DamageReport mapped = scaled.consumeDamage();
    require(mapped.kind == DamageKind::rects && mapped.rects.size() == 2,
            "ScaledCaptureSource did not map inner damage rects");
    require(mapped.rects[0].x == 50 && mapped.rects[0].y == 24 && mapped.rects[0].width == 100 &&
            mapped.rects[0].height == 52, "ScaledCaptureSource mapped rect coordinates incorrectly");
    require(mapped.rects[1].x == 0 && mapped.rects[1].y == 0 && mapped.rects[1].width == 6 &&
            mapped.rects[1].height == 6, "ScaledCaptureSource did not clamp the negative rect before mapping");

    raw_probe->push({DamageKind::rects, {{2000, 2000, 10, 10}}});
    const DamageReport clipped = scaled.consumeDamage();
    require(clipped.kind == DamageKind::none && clipped.rects.empty(),
            "ScaledCaptureSource emitted damage for fully clipped rects");
    require(raw_probe->consume_calls == 4,
            "ScaledCaptureSource did not forward consumeDamage to the inner source");

    raw_probe->pushCaptureDamage({DamageKind::rects, {{100, 50, 200, 100}}});
    const DamageReport capture_mapped = scaled.captureDamage();
    require(capture_mapped.kind == DamageKind::rects && capture_mapped.rects.size() == 1,
            "ScaledCaptureSource did not map captureDamage rects");
    require(capture_mapped.rects[0].x == 50 && capture_mapped.rects[0].y == 24 &&
            capture_mapped.rects[0].width == 100 && capture_mapped.rects[0].height == 52,
            "ScaledCaptureSource mapped captureDamage rect coordinates incorrectly");
  }

  {
    SurfacePlan plan;
    plan.state = SurfaceFitState::scaled_requested;
    plan.source_width = 1280;
    plan.source_height = 720;
    plan.stream_width = 640;
    plan.stream_height = 360;
    auto probe = std::make_unique<DamageProbeSource>(1280, 720);
    auto* raw_probe = probe.get();
    ScaledCaptureSource scaled(std::move(probe), plan);
    const auto first = scaled.captureChanged(true);
    require(first.width == 640 && first.height == 360, "ScaledCaptureSource direct-mode initial frame mismatch");
    require(raw_probe->last_capture_changed_full, "ScaledCaptureSource initial capture must request a full frame");
    raw_probe->last_capture_changed_full = false;
    raw_probe->push({DamageKind::rects, {{100, 50, 200, 100}}});
    const DamageReport consumed = scaled.consumeDamage();
    require(consumed.kind == DamageKind::rects && consumed.rects.size() == 1,
            "ScaledCaptureSource direct-mode consumeDamage did not map rects");
    const auto refreshed = scaled.captureChanged(false);
    require(refreshed.width == 640 && refreshed.height == 360, "ScaledCaptureSource refresh frame mismatch");
    require(raw_probe->last_capture_changed_full,
            "ScaledCaptureSource direct-mode consumeDamage left scaled output stale");
  }

  {
    auto ready_src = std::make_shared<FakeSourceState>();
    StreamHub ready_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [ready_src] { return std::make_unique<FakeSource>(ready_src); }, [] {});
    std::string ready_err;
    require(ready_hub.start(ready_err), "damage ready hub start failed");
    ready_src->pushDamage(DamageKind::full);
    ready_src->damage();

    std::mutex ready_mutex;
    std::condition_variable ready_cv;
    std::vector<std::pair<int, int>> ready_sizes;
    std::vector<unsigned> ready_consume_calls;
    std::vector<DamageEvent> ready_events;
    ready_hub.setDamageSink([&](DamageEvent event) {
      {
        std::lock_guard<std::mutex> lock(ready_mutex);
        ready_events.push_back(std::move(event));
      }
      ready_cv.notify_all();
    });
    ready_hub.setDamageReadySink([&](uint64_t, int width, int height) {
      {
        std::lock_guard<std::mutex> lock(ready_mutex);
        ready_sizes.emplace_back(width, height);
        ready_consume_calls.push_back(ready_src->consume_damage_calls.load());
      }
      ready_cv.notify_all();
    });
    auto waitReadyCount = [&](std::size_t count) {
      std::unique_lock<std::mutex> lock(ready_mutex);
      return ready_cv.wait_for(lock, 3000ms, [&] { return ready_sizes.size() >= count; });
    };
    ready_hub.setDamageObserved(true);
    require(waitReadyCount(1), "damage ready callback did not fire when observation armed");
    {
      std::lock_guard<std::mutex> lock(ready_mutex);
      require(ready_sizes[0] == std::pair<int, int>{640, 360},
              "damage ready callback reported wrong dimensions");
      require(ready_consume_calls[0] >= 1,
              "damage ready callback fired before stale damage was discarded");
      require(ready_events.empty(), "stale pre-subscription damage was emitted");
    }
    require(ready_hub.dimensions() == std::pair<int, int>{640, 360},
            "damage ready hub dimensions mismatch");

    ready_hub.setDamageObserved(false);
    ready_src->pushDamage(DamageKind::rects, {{4, 4, 8, 8}});
    ready_src->damage();
    ready_hub.setDamageObserved(true);
    require(waitReadyCount(2), "damage ready callback did not fire again after re-subscribe");
    {
      std::lock_guard<std::mutex> lock(ready_mutex);
      require(ready_sizes[1] == std::pair<int, int>{640, 360},
              "re-subscribed ready callback reported wrong dimensions");
      require(ready_consume_calls[1] > ready_consume_calls[0],
              "re-subscribe did not discard stale damage before ready");
      require(ready_events.empty(), "stale damage was emitted after re-subscribe");
    }
    ready_hub.stop();
  }

  {
    auto token_src = std::make_shared<FakeSourceState>();
    StreamHub token_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [token_src] { return std::make_unique<FakeSource>(token_src); }, [] {});
    std::string token_err;
    require(token_hub.start(token_err), "generation ready hub start failed");

    DamageWatch watch;
    token_hub.setDamageSink(watch.sink());
    token_hub.setDamageReadySink(watch.readySink());
    token_hub.setDamageObserved(true, 41);
    require(watch.waitReady(1), "explicit damage generation token did not fire ready");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      require(watch.ready_generations.size() == 1 && watch.ready_generations[0] == 41,
              "damage ready callback did not echo the explicit generation token");
    }

    token_src->blockNextObserveEnable();
    token_hub.setDamageObserved(false);
    token_hub.setDamageObserved(true, 51);
    require(token_src->waitObserveEnableGated(), "damage worker did not reach the observe gate");
    token_hub.setDamageObserved(false);
    token_hub.setDamageObserved(true, 52);
    token_src->releaseObserveEnable();
    require(watch.waitReady(2), "new generation token did not fire ready after stale re-arm");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      require(watch.ready_generations.size() == 2 && watch.ready_generations[0] == 41 &&
              watch.ready_generations[1] == 52,
              "stale damage generation token fired ready");
    }
    token_hub.setDamageObserved(false);
    token_hub.stop();
  }

  {
    auto pause_src = std::make_shared<FakeSourceState>();
    StreamHub pause_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [pause_src] { return std::make_unique<FakeSource>(pause_src); }, [] {});
    std::string pause_err;
    require(pause_hub.start(pause_err), "paused damage hub start failed");
    auto pause_viewer = pause_hub.attach(SubscriberRole::watch, 320, false);
    ViewerPacket paused_first;
    require(waitPacket(pause_hub, pause_viewer, paused_first), "paused viewer did not receive initial IDR");
    require(pause_hub.markSent(pause_viewer, paused_first.sequence, nowUs()),
            "markSent paused initial frame failed");
    require(pause_hub.acknowledge(pause_viewer, 320, paused_first.sequence, nowUs(), 0),
            "ack paused initial frame failed");

    unsigned paused_window = 0;
    uint64_t paused_deadline = 0;
    uint32_t paused_lowat = 0;
    const Sample paused_sample{20000, 25000, 8000000, 60000, 4096, 0, 10, 0, false};
    pause_hub.updateFlow(pause_viewer, nowUs(), paused_sample, paused_window, paused_deadline, paused_lowat);
    require(pause_viewer->flow.paused(nowUs()), "viewer flow did not enter the paused state");
    std::this_thread::sleep_for(50ms);

    DamageWatch watch;
    pause_hub.setDamageSink(watch.sink());
    pause_hub.setDamageReadySink(watch.readySink());
    pause_hub.setDamageObserved(true);
    require(watch.waitReady(1), "paused observation did not arm");
    require(waitUntil([&] { return pause_src->damage_observe_enabled.load(); }),
            "paused observation did not enable source damage observation");

    const unsigned paused_captures_before = pause_src->captures.load();
    const uint64_t paused_encoded_before = pause_hub.stats().encoded;
    pause_src->pushDamage(DamageKind::rects, {{12, 16, 24, 32}});
    pause_src->damage();
    require(watch.waitEvents(1), "paused observer did not receive damage event");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      const DamageEvent& event = watch.events[0];
      require(event.kind == DamageKind::rects && event.rects.size() == 1 &&
              event.rects[0].x == 12 && event.rects[0].y == 16 && event.rects[0].width == 24 &&
              event.rects[0].height == 32, "paused damage event geometry mismatch");
    }
    std::this_thread::sleep_for(50ms);
    require(pause_src->captures.load() == paused_captures_before,
            "paused viewer captured a frame for damage metadata");
    require(pause_hub.stats().encoded == paused_encoded_before,
            "paused viewer encoded a frame for damage metadata");

    pause_hub.updateFlow(pause_viewer, nowUs(), std::nullopt, paused_window, paused_deadline, paused_lowat);
    require(!pause_viewer->flow.paused(nowUs()), "viewer flow stayed paused after removing transport pressure");
    ViewerPacket paused_refresh;
    require(waitPacket(pause_hub, pause_viewer, paused_refresh),
            "paused viewer did not receive an IDR refresh after unpausing");
    require(paused_refresh.frame && paused_refresh.frame->keyframe,
            "refresh after unpausing must be an IDR");
    require(pause_src->captures.load() >= paused_captures_before + 1,
            "unpausing did not capture a refresh frame");
    require(watch.eventCount() == 1, "unpausing emitted a duplicate damage event");
    pause_hub.markSent(pause_viewer, paused_refresh.sequence, nowUs());
    pause_hub.acknowledge(pause_viewer, 320, paused_refresh.sequence, nowUs(), 0);
    pause_hub.detach(pause_viewer->id);
    pause_hub.stop();
  }

  {
    auto back_src = std::make_shared<FakeSourceState>();
    StreamHub back_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                       [back_src] { return std::make_unique<FakeSource>(back_src); }, [] {});
    std::string back_err;
    require(back_hub.start(back_err), "backpressure damage hub start failed");
    auto back_viewer = back_hub.attach(SubscriberRole::watch, 330, false);
    ViewerPacket back_first;
    require(waitPacket(back_hub, back_viewer, back_first), "backpressure viewer did not receive initial IDR");

    DamageWatch watch;
    back_hub.setDamageSink(watch.sink());
    back_hub.setDamageReadySink(watch.readySink());
    back_hub.setDamageObserved(true);
    require(watch.waitReady(1), "backpressure observation did not arm");
    require(waitUntil([&] { return back_src->damage_observe_enabled.load(); }),
            "backpressure observation did not enable source damage observation");

    const unsigned back_captures_before = back_src->captures.load();
    const uint64_t back_encoded_before = back_hub.stats().encoded;
    back_src->pushDamage(DamageKind::rects, {{18, 22, 40, 44}});
    back_src->damage();
    require(watch.waitEvents(1, 1000ms), "backpressured observer stalled on video acknowledgement");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      const DamageEvent& event = watch.events[0];
      require(event.kind == DamageKind::rects && event.rects.size() == 1 &&
              event.rects[0].x == 18 && event.rects[0].y == 22 && event.rects[0].width == 40 &&
              event.rects[0].height == 44, "backpressured damage event geometry mismatch");
    }
    require(back_src->captures.load() == back_captures_before,
            "backpressured viewer captured a frame while awaiting ACK");
    require(back_hub.stats().encoded == back_encoded_before,
            "backpressured viewer encoded a frame while awaiting ACK");

    require(back_hub.markSent(back_viewer, back_first.sequence, nowUs()),
            "markSent backpressure initial frame failed");
    require(back_hub.acknowledge(back_viewer, 330, back_first.sequence, nowUs(), 0),
            "ack backpressure initial frame failed");
    ViewerPacket back_refresh;
    require(waitPacket(back_hub, back_viewer, back_refresh),
            "backpressured viewer did not receive an IDR refresh after ACK");
    require(back_refresh.frame && back_refresh.frame->keyframe, "refresh after ACK must be an IDR");
    require(back_refresh.sequence > back_first.sequence, "refresh after ACK did not advance the wire sequence");
    require(back_src->captures.load() == back_captures_before + 1,
            "backpressured refresh did not capture a single frame");
    require(watch.eventCount() == 1, "backpressured refresh emitted a duplicate damage event");
    back_hub.markSent(back_viewer, back_refresh.sequence, nowUs());
    back_hub.acknowledge(back_viewer, 330, back_refresh.sequence, nowUs(), 0);
    back_hub.detach(back_viewer->id);
    back_hub.stop();
  }

  {
    auto queued_src = std::make_shared<FakeSourceState>();
    StreamHub queued_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                         [queued_src] { return std::make_unique<FakeSource>(queued_src); }, [] {});
    std::string queued_err;
    require(queued_hub.start(queued_err), "queued damage hub start failed");
    DamageWatch watch;
    queued_hub.setDamageSink(watch.sink());
    queued_hub.setDamageReadySink(watch.readySink());
    queued_hub.setDamageObserved(true);
    require(watch.waitReady(1), "queued damage observation did not arm");

    queued_src->queueDamageOnConsume(DamageKind::rects, {{100, 50, 30, 40}});
    queued_src->pushDamage(DamageKind::rects, {{10, 20, 30, 40}});
    queued_src->damage();
    require(watch.waitEvents(2, 2000ms), "damage queued during consumeDamage stalled on the wait fd");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      require(watch.events[0].kind == DamageKind::rects && watch.events[0].rects.size() == 1 &&
              watch.events[0].rects[0].x == 10 && watch.events[0].rects[0].y == 20 &&
              watch.events[0].rects[0].width == 30 && watch.events[0].rects[0].height == 40,
              "first queued damage event mismatch");
      require(watch.events[1].kind == DamageKind::rects && watch.events[1].rects.size() == 1 &&
              watch.events[1].rects[0].x == 100 && watch.events[1].rects[0].y == 50 &&
              watch.events[1].rects[0].width == 30 && watch.events[1].rects[0].height == 40,
              "second queued damage event mismatch");
      require(watch.events[1].sequence > watch.events[0].sequence,
              "queued damage event sequence did not advance");
    }
    require(queued_hub.state() == HubState::idle, "queued damage observation changed hub state");
    queued_hub.stop();
  }

  {
    auto idr_src = std::make_shared<FakeSourceState>();
    StreamHub idr_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                      [idr_src] { return std::make_unique<FakeSource>(idr_src); }, [] {});
    std::string idr_err;
    require(idr_hub.start(idr_err), "forced IDR damage hub start failed");
    auto idr_viewer = idr_hub.attach(SubscriberRole::watch, 370, false);
    require(idr_viewer != nullptr, "forced IDR damage viewer attach failed");
    ViewerPacket idr_first;
    require(waitPacket(idr_hub, idr_viewer, idr_first),
            "forced IDR damage viewer did not receive initial IDR");
    require(idr_hub.markSent(idr_viewer, idr_first.sequence, nowUs()),
            "markSent forced IDR initial frame failed");
    require(idr_hub.acknowledge(idr_viewer, 370, idr_first.sequence, nowUs(), 0),
            "ack forced IDR initial frame failed");

    DamageWatch watch;
    idr_hub.setDamageSink(watch.sink());
    idr_hub.setDamageReadySink(watch.readySink());
    idr_hub.setDamageObserved(true);
    require(watch.waitReady(1), "forced IDR damage observation did not arm");

    idr_hub.requestKeyframe();
    ViewerPacket idr_plain;
    require(waitPacket(idr_hub, idr_viewer, idr_plain),
            "forced IDR on a quiet source did not emit a frame");
    require(idr_plain.frame && idr_plain.frame->keyframe,
            "forced IDR on a quiet source must be an IDR");
    require(idr_hub.markSent(idr_viewer, idr_plain.sequence, nowUs()),
            "markSent quiet forced IDR failed");
    require(idr_hub.acknowledge(idr_viewer, 370, idr_plain.sequence, nowUs(), 0),
            "ack quiet forced IDR failed");
    std::this_thread::sleep_for(80ms);
    require(watch.eventCount() == 0, "forced IDR without real damage emitted damage events");
    require(idr_hub.state() == HubState::streaming, "forced IDR stopped the stream");

    idr_src->setChangedRects({{20, 30, 40, 50}});
    idr_hub.requestKeyframe();
    ViewerPacket idr_damaged;
    require(waitPacket(idr_hub, idr_viewer, idr_damaged),
            "forced IDR with real damage did not emit a frame");
    require(idr_damaged.frame && idr_damaged.frame->keyframe,
            "forced IDR with real damage must still be an IDR");
    require(watch.waitEvents(1), "forced IDR failed to emit real damage captured during the IDR frame");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      require(watch.events.size() == 1, "forced IDR emitted extra damage events");
      require(watch.events[0].kind == DamageKind::rects && watch.events[0].rects.size() == 1 &&
              watch.events[0].rects[0].x == 20 && watch.events[0].rects[0].y == 30 &&
              watch.events[0].rects[0].width == 40 && watch.events[0].rects[0].height == 50,
              "forced IDR damage event mismatch");
    }
    idr_hub.markSent(idr_viewer, idr_damaged.sequence, nowUs());
    idr_hub.acknowledge(idr_viewer, 370, idr_damaged.sequence, nowUs(), 0);
    idr_hub.detach(idr_viewer->id);
    idr_hub.stop();
  }

  {
    auto epoch_src = std::make_shared<FakeSourceState>();
    StreamHub epoch_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [epoch_src] { return std::make_unique<FakeSource>(epoch_src); }, [] {});
    std::string epoch_err;
    require(epoch_hub.start(epoch_err), "epoch switch hub start failed");
    auto epoch_viewer = epoch_hub.attach(SubscriberRole::watch, 380, false);
    require(epoch_viewer != nullptr, "epoch switch viewer attach failed");
    ViewerPacket epoch_first;
    require(waitPacket(epoch_hub, epoch_viewer, epoch_first), "epoch switch viewer did not receive initial IDR");
    require(epoch_hub.markSent(epoch_viewer, epoch_first.sequence, nowUs()),
            "markSent epoch switch initial frame failed");
    require(epoch_hub.acknowledge(epoch_viewer, 380, epoch_first.sequence, nowUs(), 0),
            "ack epoch switch initial frame failed");

    DamageWatch old_watch;
    epoch_hub.setDamageSink(old_watch.sink());
    epoch_hub.setDamageReadySink(old_watch.readySink());
    epoch_hub.setDamageObserved(true, 1);
    require(old_watch.waitReady(1), "epoch switch observation did not arm");

    epoch_src->setChangedRects({{14, 18, 22, 26}});
    epoch_src->pushDamage(DamageKind::rects, {{14, 18, 22, 26}});
    epoch_src->shade = 130;
    epoch_src->blockNextFullCapture();
    epoch_hub.requestKeyframe();
    require(epoch_src->waitFullCaptureBlocked(), "epoch switch capture did not reach the gate");

    epoch_hub.setDamageObserved(false);
    DamageWatch new_watch;
    epoch_hub.setDamageSink(new_watch.sink());
    epoch_hub.setDamageReadySink(new_watch.readySink());
    epoch_hub.setDamageObserved(true, 2);
    epoch_src->releaseFullCapture();

    require(new_watch.waitReady(1), "new epoch observation did not arm");
    {
      std::lock_guard<std::mutex> lock(new_watch.mutex);
      require(new_watch.ready_generations.size() == 1 && new_watch.ready_generations[0] == 2,
              "new epoch ready callback used the wrong generation token");
    }
    ViewerPacket epoch_second;
    require(waitPacket(epoch_hub, epoch_viewer, epoch_second),
            "epoch switch viewer did not receive the forced IDR");
    require(epoch_second.frame && epoch_second.frame->keyframe, "epoch switch frame must be the forced IDR");
    require(epoch_hub.markSent(epoch_viewer, epoch_second.sequence, nowUs()),
            "markSent epoch switch forced IDR failed");
    require(epoch_hub.acknowledge(epoch_viewer, 380, epoch_second.sequence, nowUs(), 0),
            "ack epoch switch forced IDR failed");
    require(old_watch.eventCount() == 0, "retired sink received old epoch damage");
    require(new_watch.eventCount() == 0, "old epoch damage reached the new sink");

    epoch_src->setChangedRects({{6, 8, 10, 12}});
    epoch_src->pushDamage(DamageKind::rects, {{6, 8, 10, 12}});
    epoch_src->shade = 160;
    epoch_src->damage();
    ViewerPacket epoch_third;
    require(waitPacket(epoch_hub, epoch_viewer, epoch_third),
            "epoch switch viewer did not receive the new damage frame");
    require(new_watch.waitEvents(1), "new epoch did not emit its own damage event");
    {
      std::lock_guard<std::mutex> lock(new_watch.mutex);
      require(new_watch.events.size() == 1, "new epoch emitted extra damage events");
      require(new_watch.events[0].kind == DamageKind::rects && new_watch.events[0].rects.size() == 1 &&
              new_watch.events[0].rects[0].x == 6 && new_watch.events[0].rects[0].y == 8 &&
              new_watch.events[0].rects[0].width == 10 && new_watch.events[0].rects[0].height == 12,
              "new epoch damage event mismatch");
    }
    epoch_hub.markSent(epoch_viewer, epoch_third.sequence, nowUs());
    epoch_hub.acknowledge(epoch_viewer, 380, epoch_third.sequence, nowUs(), 0);
    epoch_hub.detach(epoch_viewer->id);
    epoch_hub.stop();
  }

  {
    auto resize_state = std::make_shared<ResizeState>();
    StreamHub order_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [resize_state] { return std::make_unique<ResizingSource>(resize_state); }, [] {});
    std::string order_err;
    require(order_hub.start(order_err), "resize ordering hub start failed");
    auto order_viewer = order_hub.attach(SubscriberRole::watch, 350, false);
    ViewerPacket order_first;
    require(waitPacket(order_hub, order_viewer, order_first),
            "resize ordering viewer did not receive initial IDR");
    require(order_first.frame && order_first.frame->width == 640 && order_first.frame->height == 360,
            "resize ordering initial frame mismatch");
    require(order_hub.markSent(order_viewer, order_first.sequence, nowUs()),
            "markSent resize ordering initial frame failed");
    require(order_hub.acknowledge(order_viewer, 350, order_first.sequence, nowUs(), 0),
            "ack resize ordering initial frame failed");

    std::mutex order_mutex;
    std::condition_variable order_cv;
    std::vector<DamageEvent> order_events;
    std::vector<std::pair<int, int>> order_dims;
    int order_ready = 0;
    order_hub.setDamageSink([&](DamageEvent event) {
      const std::pair<int, int> dims = order_hub.dimensions();
      {
        std::lock_guard<std::mutex> lock(order_mutex);
        order_events.push_back(std::move(event));
        order_dims.push_back(dims);
      }
      order_cv.notify_all();
    });
    order_hub.setDamageReadySink([&](uint64_t, int, int) {
      {
        std::lock_guard<std::mutex> lock(order_mutex);
        ++order_ready;
      }
      order_cv.notify_all();
    });
    order_hub.setDamageObserved(true);
    {
      std::unique_lock<std::mutex> lock(order_mutex);
      require(order_cv.wait_for(lock, 3000ms, [&] { return order_ready > 0; }),
              "resize ordering observation did not arm");
    }

    resize_state->setSize(960, 540);
    resize_state->pending.store(SourceChange::rebind);
    resize_state->damage();
    {
      std::unique_lock<std::mutex> lock(order_mutex);
      require(order_cv.wait_for(lock, 3000ms, [&] { return !order_events.empty(); }),
              "resize did not emit a damage event");
      require(order_dims[0] == std::pair<int, int>{960, 540},
              "damage callback observed stale hub dimensions during resize");
      require(order_events[0].width == 960 && order_events[0].height == 540,
              "resize damage event reported stale geometry");
      require(order_events[0].kind == DamageKind::full, "resize damage event must be full");
    }
    order_hub.detach(order_viewer->id);
    require(order_hub.state() == HubState::idle, "resize ordering hub did not return to idle");
    order_hub.stop();
  }

  {
    auto seq_src = std::make_shared<FakeSourceState>();
    StreamHub seq_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                      [seq_src] { return std::make_unique<FakeSource>(seq_src); }, [] {});
    std::string seq_err;
    require(seq_hub.start(seq_err), "sequence restart hub start failed");
    DamageWatch watch;
    seq_hub.setDamageSink(watch.sink());
    seq_hub.setDamageReadySink(watch.readySink());
    seq_hub.setDamageObserved(true);
    require(watch.waitReady(1), "sequence restart observation did not arm");
    seq_src->pushDamage(DamageKind::rects, {{6, 8, 10, 12}});
    seq_src->damage();
    require(watch.waitEvents(1), "sequence restart first damage event missing");
    uint64_t first_sequence = 0;
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      first_sequence = watch.events[0].sequence;
      require(first_sequence == 1, "initial damage sequence must be 1");
    }
    seq_err.clear();
    require(seq_hub.restart(seq_err), "sequence restart hub restart failed");
    require(watch.waitReady(2), "damage observation did not re-arm after restart");
    seq_src->pushDamage(DamageKind::rects, {{20, 30, 10, 10}});
    seq_src->damage();
    require(watch.waitEvents(2), "sequence restart second damage event missing");
    {
      std::lock_guard<std::mutex> lock(watch.mutex);
      require(watch.events[1].sequence > first_sequence,
              "damage sequence reset across capture worker restart");
    }
    seq_hub.stop();
  }

  {
    auto throw_src = std::make_shared<FakeSourceState>();
    StreamHub throw_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [throw_src] { return std::make_unique<FakeSource>(throw_src); }, [] {});
    std::string throw_err;
    require(throw_hub.start(throw_err), "throwing sink hub start failed");
    auto throw_viewer = throw_hub.attach(SubscriberRole::watch, 360, false);
    ViewerPacket throw_first;
    require(waitPacket(throw_hub, throw_viewer, throw_first),
            "throwing sink viewer did not receive initial IDR");
    require(throw_hub.markSent(throw_viewer, throw_first.sequence, nowUs()),
            "markSent throwing sink initial frame failed");
    require(throw_hub.acknowledge(throw_viewer, 360, throw_first.sequence, nowUs(), 0),
            "ack throwing sink initial frame failed");

    std::mutex throw_mutex;
    std::condition_variable throw_cv;
    std::vector<DamageEvent> throw_events;
    int throw_calls = 0;
    bool threw = false;
    throw_hub.setDamageSink([&](DamageEvent event) {
      bool should_throw = false;
      {
        std::lock_guard<std::mutex> lock(throw_mutex);
        ++throw_calls;
        should_throw = !threw;
        threw = true;
        if (!should_throw) throw_events.push_back(std::move(event));
      }
      throw_cv.notify_all();
      if (should_throw) throw std::runtime_error("damage sink failure");
    });
    throw_hub.setDamageObserved(true);
    require(waitUntil([&] {
              return throw_src->damage_observe_enabled.load() && throw_src->consume_damage_calls.load() > 0;
            }), "throwing sink observation did not arm");

    throw_src->shade = 140;
    throw_src->setChangedRects({{24, 24, 32, 32}});
    throw_src->pushDamage(DamageKind::rects, {{24, 24, 32, 32}});
    throw_src->damage();
    ViewerPacket throw_after;
    require(waitPacket(throw_hub, throw_viewer, throw_after), "stream stalled after damage sink threw");
    require(waitUntil([&] {
              std::lock_guard<std::mutex> lock(throw_mutex);
              return throw_calls >= 1;
            }), "damage sink was not invoked");
    require(throw_hub.markSent(throw_viewer, throw_after.sequence, nowUs()),
            "markSent after sink throw failed");
    require(throw_hub.acknowledge(throw_viewer, 360, throw_after.sequence, nowUs(), 0),
            "ack after sink throw failed");
    require(throw_hub.error().empty(), "damage sink exception killed the capture worker");

    throw_src->shade = 200;
    throw_src->pushDamage(DamageKind::rects, {{24, 24, 32, 32}});
    throw_src->damage();
    ViewerPacket throw_recovered;
    require(waitPacket(throw_hub, throw_viewer, throw_recovered), "stream stalled after damage sink recovered");
    require(waitUntil([&] {
              std::lock_guard<std::mutex> lock(throw_mutex);
              return !throw_events.empty();
            }), "damage sink stopped receiving events after throwing");
    require(throw_hub.markSent(throw_viewer, throw_recovered.sequence, nowUs()),
            "markSent recovered damage frame failed");
    require(throw_hub.acknowledge(throw_viewer, 360, throw_recovered.sequence, nowUs(), 0),
            "ack recovered damage frame failed");
    require(throw_hub.state() == HubState::streaming && throw_hub.error().empty(),
            "capture worker did not stay alive after sink exception");
    throw_hub.detach(throw_viewer->id);
    throw_hub.stop();
  }

  hub.stop();
  require(hub.state() == HubState::stopped, "stopped hub must report stopped");
  std::puts("stream hub state machine checks passed");
  return 0;
}
