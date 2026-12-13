#include "hub-fixtures.hpp"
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
  std::pair<int, int> dimensions{640, 360};
  relay::SourceChange pending = relay::SourceChange::none;
  void damage() { wake.signal(); }
};

/** Capture source whose surface can change size and signal a rebind, used to drive a dynamic resize. */
class ResizingSource final : public relay::CaptureSource {
 public:
  explicit ResizingSource(std::shared_ptr<ResizeState> state) : state_(std::move(state)) { resetPixels(); }
  relay::WaitHandle fd() const override { return state_->wake.handle(); }
  std::pair<int, int> dimensions() const override { return state_->dimensions; }
  bool drainDamage() override { return state_->wake.consume(); }
  relay::PixelFormat pixelFormat() const override { return relay::PixelFormat::BGRA; }
  relay::SourceChange pollChange() override {
    const relay::SourceChange change = state_->pending;
    state_->pending = relay::SourceChange::none;
    return change;
  }
  relay::FrameView capture() override {
    const int width = state_->dimensions.first, height = state_->dimensions.second;
    if (pixels_.size() != size_t(width) * size_t(height) * 4) resetPixels();
    return {pixels_.data(), width * 4, width, height, relay::PixelFormat::BGRA};
  }

 private:
  void resetPixels() {
    const int width = state_->dimensions.first, height = state_->dimensions.second;
    pixels_.assign(size_t(width) * size_t(height) * 4, 0x40);
    for (size_t i = 3; i < pixels_.size(); i += 4) pixels_[i] = 255;
  }
  std::shared_ptr<ResizeState> state_;
  std::vector<uint8_t> pixels_;
};

void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "stream-hub-test failed: %s\n", message);
    std::exit(1);
  }
}

using Sub = std::shared_ptr<relay::StreamHub::Subscriber>;
using Sample = relay::FlowControl::TransportSample;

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

/** A peer created by the interleaving property test, keeping its sinks alive through shared counters. */
struct PeerState {
  Sub sub;
  relay::SubscriberRole role = relay::SubscriberRole::watch;
  uint32_t generation = 0;
  std::shared_ptr<std::atomic<uint32_t>> wire{std::make_shared<std::atomic<uint32_t>>(0)};
  std::shared_ptr<std::atomic<unsigned>> clipboard{std::make_shared<std::atomic<unsigned>>(0)};
};

/** Mirrors the documented driver rule so the test can predict which subscriber owns shared flow control. */
Sub expectedDriver(const std::vector<PeerState>& peers, uint64_t owner, uint64_t now_us) {
  auto video_active = [](relay::ViewerState state) {
    return state == relay::ViewerState::awaiting_idr || state == relay::ViewerState::streaming ||
           state == relay::ViewerState::closing;
  };
  Sub healthy_rtc_owner, healthy_streaming_viewer, healthy_viewer, fallback_rtc, fallback_viewer;
  for (const auto& peer : peers) {
    const Sub& sub = peer.sub;
    if (!sub || !video_active(sub->state) || sub->failed) continue;
    if (sub->sinks.frame) {
      const bool healthy = sub->id == owner && sub->flow.acknowledged && !sub->flow.paused(now_us) &&
                           !sub->flow.timedOut(now_us);
      if (!healthy_rtc_owner && healthy) healthy_rtc_owner = sub;
      if (!fallback_rtc) fallback_rtc = sub;
      continue;
    }
    if (sub->id == owner) return sub;
    if (!fallback_viewer) fallback_viewer = sub;
    const bool blocked = sub->flow.paused(now_us) || sub->flow.timedOut(now_us) ||
                         sub->flow.frames.size() >= sub->flow.window;
    if (blocked) continue;
    if (!healthy_viewer) healthy_viewer = sub;
    if (sub->state == relay::ViewerState::streaming && !healthy_streaming_viewer) healthy_streaming_viewer = sub;
  }
  if (healthy_rtc_owner) return healthy_rtc_owner;
  if (healthy_streaming_viewer) return healthy_streaming_viewer;
  if (healthy_viewer) return healthy_viewer;
  if (fallback_rtc) return fallback_rtc;
  return fallback_viewer;
}

/** Acknowledges whatever a peer has queued, whether it is a WebSocket viewer or an RTC sink. */
bool ackPeer(relay::StreamHub& hub, PeerState& peer) {
  if (peer.sub->sinks.frame) {
    const uint32_t sequence = peer.wire->exchange(0);
    return sequence && hub.acknowledge(peer.sub, peer.sub->generation, sequence, nowUs(), 0);
  }
  return ackAll(hub, peer.sub);
}

/** Mixes attach, detach, ownership, suspension, flow and frame ops across 2-4 subscribers per seed and checks the hub invariants after every step. */
void interleavingProperty(relay::StreamHub& hub, const std::shared_ptr<FakeSourceState>& src) {
  using namespace relay;
  const SubscriberRole roles[] = {SubscriberRole::controller, SubscriberRole::watch, SubscriberRole::rtc};
  for (unsigned seed = 0; seed < 200; ++seed) {
    uint64_t rng = 0x853c49e6748fea9bULL ^ (uint64_t(seed) * 0x9e3779b97f4a7c15ULL);
    auto random = [&rng]() {
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      return rng >> 33;
    };
    std::vector<PeerState> peers;
    uint64_t owner = 0;
    uint32_t next_generation = uint32_t(1 + seed * 1000);
    for (unsigned op = 0; op < 200; ++op) {
      const unsigned choice = unsigned(random() % 100);
      const bool can_attach = peers.size() < 4, can_detach = peers.size() > 2;
      if (peers.size() < 2 || (choice < 22 && can_attach)) {
        PeerState peer;
        peer.role = roles[random() % 3];
        peer.generation = ++next_generation;
        StreamHub::SubscriberSinks sinks;
        if (peer.role == SubscriberRole::rtc) {
          auto wire = peer.wire;
          auto clipboard = peer.clipboard;
          sinks.frame = [wire](const std::shared_ptr<const EncodedFrame>&, uint32_t, uint32_t sequence) { *wire = sequence; };
          sinks.clipboard = [clipboard](uint32_t) { ++*clipboard; };
        }
        peer.sub = hub.attach(peer.role, peer.generation, random() % 2 == 0, std::move(sinks));
        require(peer.sub != nullptr, "property attach failed");
        peers.push_back(peer);
      } else if (choice < 40 && can_detach) {
        const size_t index = size_t(random() % peers.size());
        const uint64_t id = peers[index].sub->id;
        hub.detach(id);
        if (owner == id) owner = 0;
        peers.erase(peers.begin() + std::ptrdiff_t(index));
      } else if (choice < 55) {
        const uint64_t id = random() % 4 == 0 ? 0 : peers[random() % peers.size()].sub->id;
        hub.setInputOwner(id);
        owner = id;
      } else if (choice < 65) {
        PeerState& peer = peers[random() % peers.size()];
        if (random() % 2 == 0) hub.suspendVideo(peer.sub);
        else hub.resumeVideo(peer.sub);
      } else if (choice < 78) {
        unsigned window = 1;
        uint64_t deadline = 0;
        uint32_t lowat = 0;
        const Sample sample{20000, 25000, 8000000, 0, 4096, 0, 10, 0, false};
        hub.updateFlow(peers[random() % peers.size()].sub, nowUs(), random() % 2 == 0 ? std::optional<Sample>(sample)
                                                                                     : std::nullopt,
                       window, deadline, lowat);
        require(window >= 1 && window <= FlowControl::max_frames, "property flow window out of range");
      } else if (choice < 90) {
        for (auto& peer : peers) ackPeer(hub, peer);
      } else if (choice < 96) {
        hub.notifyClipboard();
      } else {
        src->shade = uint8_t(30 + random() % 200);
        src->damage();
        std::this_thread::sleep_for(1ms);
      }
      if (op % 32 == 31) std::this_thread::sleep_for(1ms);

      for (const auto& peer : peers) {
        if (peer.role != SubscriberRole::watch) continue;
        require(!peer.sub->clipboard_pending, "a watch subscriber was queued a clipboard notice");
        require(peer.clipboard->load() == 0, "a watch RTC sink received a clipboard notice");
      }
      bool matched = false;
      for (unsigned attempt = 0; attempt < 3 && !matched; ++attempt) {
        const uint64_t now = nowUs();
        const Sub expected = expectedDriver(peers, owner, now);
        matched = hub.primaryMetrics(now) == hub.metricsFor(expected, now);
        if (!matched) std::this_thread::sleep_for(1ms);
      }
      require(matched, "the subscriber driving flow control did not match the documented rule");
    }

    Sub watched;
    for (const auto& peer : peers) {
      if (peer.sub->state != ViewerState::suspended) { watched = peer.sub; break; }
    }
    if (watched && seed % 10 == 0) {
      auto awaitFrame = [&](const Sub& target) {
        const auto until = std::chrono::steady_clock::now() + 1500ms;
        unsigned window = 1;
        uint64_t deadline = 0;
        uint32_t lowat = 0;
        while (std::chrono::steady_clock::now() < until) {
          bool got = false;
          for (auto& peer : peers) {
            const bool acked = ackPeer(hub, peer);
            if (peer.sub == target) got = acked;
          }
          if (got) return true;
          hub.updateFlow(target, nowUs(), std::nullopt, window, deadline, lowat);
          src->damage();
          std::this_thread::sleep_for(2ms);
        }
        return false;
      };
      hub.setInputOwner(0);
      hub.requestKeyframe();
      require(awaitFrame(watched), "releasing input did not unstall capture for the remaining viewers");
    }
    for (const auto& peer : peers) hub.detach(peer.sub->id);
    require(hub.state() == HubState::idle, "the property seed did not release the hub");
  }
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
    StreamHub mode_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                       [] { return std::unique_ptr<CaptureSource>(); }, [] {});
    require(mode_hub.recoveryMode() == RecoveryMode::disabled, "a new hub must report recovery disabled");
    mode_hub.setRecoveryMode(true, false);
    require(mode_hub.recoveryMode() == RecoveryMode::active_external, "external recovery mode was not recorded");
    mode_hub.setRecoveryMode(true, true);
    require(mode_hub.recoveryMode() == RecoveryMode::active_virtual, "virtual recovery mode was not recorded");
    mode_hub.setRecoveryExhausted(true);
    require(mode_hub.recoveryMode() == RecoveryMode::exhausted_virtual, "exhaustion must keep the virtual display flavor");
    mode_hub.setRecoveryExhausted(false);
    require(mode_hub.recoveryMode() == RecoveryMode::active_virtual, "clearing exhaustion must restore virtual recovery");
    mode_hub.setRecoveryExhausted(true);
    mode_hub.setRecoveryMode(true, false);
    require(mode_hub.recoveryMode() == RecoveryMode::exhausted_external,
            "switching display flavor must keep recovery exhausted");
    mode_hub.setRecoveryMode(true, true);
    require(mode_hub.recoveryMode() == RecoveryMode::exhausted_virtual,
            "switching display flavor back must keep recovery exhausted");
    mode_hub.setRecoveryMode(false, true);
    require(mode_hub.recoveryMode() == RecoveryMode::disabled_exhausted,
            "disabling recovery must keep the exhaustion recorded");
    mode_hub.setRecoveryMode(true, false);
    require(mode_hub.recoveryMode() == RecoveryMode::exhausted_external,
            "enabling recovery while exhausted must stay exhausted on the new display flavor");
    mode_hub.setRecoveryExhausted(false);
    require(mode_hub.recoveryMode() == RecoveryMode::active_external,
            "clearing exhaustion must leave external recovery active");
    mode_hub.setRecoveryMode(false, false);
    require(mode_hub.recoveryMode() == RecoveryMode::disabled, "disabling a healthy recovery must clear the mode");
    mode_hub.setRecoveryExhausted(true);
    require(mode_hub.recoveryMode() == RecoveryMode::disabled_exhausted,
            "exhausting a disabled hub must be remembered");
    mode_hub.setRecoveryExhausted(false);
    require(mode_hub.recoveryMode() == RecoveryMode::disabled, "clearing exhaustion must leave the hub disabled");
    mode_hub.setRecoveryExhausted(true);
    mode_hub.setRecoveryMode(true, true);
    require(mode_hub.recoveryMode() == RecoveryMode::exhausted_virtual,
            "exhausting before enabling must still block recovery");
    mode_hub.setRecoveryExhausted(false);
    require(mode_hub.recoveryMode() == RecoveryMode::active_virtual,
            "clearing exhaustion must restore virtual recovery");
    mode_hub.stop();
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

    resize_state->dimensions = {960, 540};
    resize_state->pending = SourceChange::rebind;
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
    auto budget_src = std::make_shared<FakeSourceState>();
    StreamHub budget_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                         [budget_src] { return std::make_unique<FakeSource>(budget_src); }, [] {});
    std::string budget_err;
    require(budget_hub.start(budget_err), "byte budget hub start failed");
    auto owner = budget_hub.attach(SubscriberRole::controller, 390, false);
    require(owner != nullptr, "byte budget owner attach failed");
    budget_hub.setInputOwner(owner->id);
    ViewerPacket first;
    require(waitPacket(budget_hub, owner, first), "byte budget owner did not receive the initial IDR");
    require(budget_hub.markSent(owner, first.sequence, nowUs()), "markSent byte budget owner failed");
    const uint32_t generation = owner->generation;
    require(budget_hub.acknowledge(owner, generation, first.sequence, nowUs(), 0), "ack of the initial IDR failed");
    unsigned window = 1;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    budget_hub.updateFlow(owner, nowUs(), std::nullopt, window, deadline, lowat);
    require(window > 1, "the owner did not open a flow window after acknowledging the initial IDR");
    const size_t chunk = FlowControl::max_bytes / 4;
    std::vector<uint32_t> inflight;
    while (owner->flow.frames.size() + 2 < owner->flow.frameLimit() &&
           owner->flow.bytes + chunk <= FlowControl::max_bytes) {
      const uint32_t sequence = owner->wire_sequence + 1;
      require(owner->flow.enqueue(sequence, chunk, nowUs(), nowUs()), "an injected frame did not fit the byte budget");
      require(owner->flow.sent(sequence, nowUs()), "an injected frame could not be marked sent");
      owner->wire_sequence = sequence;
      inflight.push_back(sequence);
    }
    require(!inflight.empty() && FlowControl::max_bytes - owner->flow.bytes < chunk, "the byte budget did not fill");
    budget_src->shade = 44;
    budget_src->damage();
    bool recovered = false;
    const auto recover_until = std::chrono::steady_clock::now() + 2000ms;
    while (!recovered && std::chrono::steady_clock::now() < recover_until) {
      recovered = budget_hub.viewerState(owner) == ViewerState::awaiting_idr;
      if (!recovered) std::this_thread::sleep_for(5ms);
    }
    require(recovered, "a full byte budget did not move the WebSocket owner into awaiting_idr");
    require(!owner->failed, "a full byte budget closed the WebSocket owner");
    require(budget_hub.state() == HubState::streaming, "a full byte budget stopped the stream");
    require(owner->flow.frames.size() == inflight.size(), "a full byte budget dropped the inflight frames");

    for (const uint32_t sequence : inflight) {
      require(budget_hub.acknowledge(owner, generation, sequence, nowUs(), 0), "ack of an injected frame failed");
    }
    require(owner->flow.bytes == 0 && owner->flow.frames.empty(), "acking did not release the byte budget");
    budget_hub.updateFlow(owner, nowUs(), std::nullopt, window, deadline, lowat);
    budget_hub.requestKeyframe();
    ViewerPacket resumed;
    require(waitPacket(budget_hub, owner, resumed), "the recovered owner did not receive a new IDR");
    require(resumed.frame && resumed.frame->keyframe, "the recovered owner resumed on a non-keyframe");
    require(budget_hub.viewerState(owner) == ViewerState::streaming, "the recovered owner did not resume streaming");
    require(budget_hub.markSent(owner, resumed.sequence, nowUs()), "markSent after the byte budget recovery failed");
    require(budget_hub.acknowledge(owner, generation, resumed.sequence, nowUs(), 0),
            "ack after the byte budget recovery failed");
    budget_hub.detach(owner->id);
    require(budget_hub.state() == HubState::idle, "the byte budget hub did not return to idle");
    budget_hub.stop();
  }

  {
    auto owner_src = std::make_shared<FakeSourceState>();
    StreamHub owner_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                        [owner_src] { return std::make_unique<FakeSource>(owner_src); }, [] {});
    std::string owner_err;
    require(owner_hub.start(owner_err), "owner IDR hub start failed");
    auto owner = owner_hub.attach(SubscriberRole::controller, 401, false);
    require(owner != nullptr, "the input owner attach failed");
    owner_hub.setInputOwner(owner->id);
    ViewerPacket first;
    require(waitPacket(owner_hub, owner, first), "the input owner did not receive the initial IDR");
    require(owner_hub.markSent(owner, first.sequence, nowUs()), "markSent the input owner failed");
    const uint32_t owner_generation = owner->generation;
    require(owner_hub.acknowledge(owner, owner_generation, first.sequence, nowUs(), 0), "ack the input owner failed");
    unsigned window = 1;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    owner_hub.updateFlow(owner, nowUs(), std::nullopt, window, deadline, lowat);
    require(window > 1, "the input owner did not open a flow window after its first ack");

    auto other = owner_hub.attach(SubscriberRole::watch, 402, false);
    require(other != nullptr, "the second viewer attach failed");
    ViewerPacket joined;
    require(waitPacket(owner_hub, owner, joined), "the input owner did not receive the second viewer's IDR");
    require(owner_hub.markSent(owner, joined.sequence, nowUs()), "markSent the second viewer's IDR failed");
    require(owner_hub.acknowledge(owner, owner_generation, joined.sequence, nowUs(), 0),
            "ack of the second viewer's IDR failed");
    require(owner->flow.frames.empty(), "the input owner queue must be empty before the byte budget fills");

    const size_t chunk = FlowControl::max_bytes / 4;
    while (owner->flow.frames.size() + 2 < owner->flow.frameLimit() &&
           owner->flow.bytes + chunk <= FlowControl::max_bytes) {
      const uint32_t sequence = owner->wire_sequence + 1;
      require(owner->flow.enqueue(sequence, chunk, nowUs(), nowUs()),
              "an injected owner frame did not fit the byte budget");
      require(owner->flow.sent(sequence, nowUs()), "an injected owner frame could not be marked sent");
      owner->wire_sequence = sequence;
    }
    require(FlowControl::max_bytes - owner->flow.bytes < chunk, "the owner byte budget did not fill");

    const uint64_t request_at = nowUs();
    other->state = ViewerState::awaiting_idr;
    other->awaiting_idr_since_us = request_at;
    other->keyframe_requested_us = 0;
    owner_hub.updateFlow(other, request_at, std::nullopt, window, deadline, lowat);
    require(other->keyframe_requested_us == request_at, "the second viewer did not take the IDR slot");

    const auto owner_until = std::chrono::steady_clock::now() + 1000ms;
    while (owner->state != ViewerState::awaiting_idr && std::chrono::steady_clock::now() < owner_until) {
      std::this_thread::sleep_for(2ms);
    }
    require(owner->state == ViewerState::awaiting_idr,
            "the owner did not overflow its byte budget on the second viewer's IDR");
    require(!owner->failed, "a full byte budget closed the input owner");
    require(owner->keyframe_requested_us >= request_at,
            "the owner IDR was throttled by another viewer's recent IDR request");

    owner_hub.detach(other->id);
    owner_hub.detach(owner->id);
    require(owner_hub.state() == HubState::idle, "the owner IDR hub did not return to idle");
    owner_hub.stop();
  }

  {
    auto idr_src = std::make_shared<FakeSourceState>();
    StreamHub idr_hub(CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
                      [idr_src] { return std::make_unique<FakeSource>(idr_src); }, [] {});
    std::string idr_err;
    require(idr_hub.start(idr_err), "stalled IDR hub start failed");
    auto stalled = idr_hub.attach(SubscriberRole::watch, 400, false);
    require(stalled != nullptr, "stalled IDR viewer attach failed");
    ViewerPacket idr_first;
    require(waitPacket(idr_hub, stalled, idr_first), "the stalled viewer did not receive the initial IDR");
    require(idr_hub.markSent(stalled, idr_first.sequence, nowUs()), "markSent stalled viewer failed");
    require(idr_hub.acknowledge(stalled, 400, idr_first.sequence, nowUs(), 0), "ack stalled viewer failed");
    const uint64_t since = nowUs();
    stalled->state = ViewerState::awaiting_idr;
    stalled->awaiting_idr_since_us = since;
    stalled->keyframe_requested_us = since;
    unsigned window = 1;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    idr_hub.updateFlow(stalled, since + 1000000, std::nullopt, window, deadline, lowat);
    require(stalled->keyframe_requested_us == since, "an IDR was requested again inside the 2 s cooldown");
    const uint64_t retry_at = since + 2000000 + 1;
    idr_hub.updateFlow(stalled, retry_at, std::nullopt, window, deadline, lowat);
    require(stalled->keyframe_requested_us == retry_at, "a stalled initial IDR was never requested again");
    ViewerPacket retried;
    require(waitPacket(idr_hub, stalled, retried), "the stalled viewer never received the retried IDR");
    require(retried.frame && retried.frame->keyframe, "the retried IDR was not a keyframe");
    require(idr_hub.viewerState(stalled) == ViewerState::streaming, "the stalled viewer did not resume streaming");
    idr_hub.detach(stalled->id);
    require(idr_hub.state() == HubState::idle, "the stalled IDR hub did not return to idle");
    idr_hub.stop();
  }

  interleavingProperty(hub, src);

  hub.stop();
  require(hub.state() == HubState::stopped, "stopped hub must report stopped");
  std::puts("stream hub state machine checks passed");
  return 0;
}
