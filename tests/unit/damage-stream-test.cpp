#include "server/damage-stream.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "damage-stream-test failed: %s\n", message);
    std::exit(1);
  }
}
}

int main() {
  using relay::DamageEvent;
  using relay::DamageKind;
  using relay::DamageStream;

  DamageStream stream;
  std::uint64_t first_epoch = 0;
  const std::uint64_t a = stream.subscribe(1920, 1080, first_epoch);
  require(a != 0, "first subscriber id is nonzero");
  require(first_epoch != 0, "first subscriber gets an epoch on 0 to 1 transition");
  require(!stream.hasPending(a), "unarmed subscriber has no queued payload");

  bool last = true;
  std::uint64_t second_epoch = 1;
  const std::uint64_t b = stream.subscribe(1280, 720, second_epoch);
  require(b != 0 && b > a, "second subscriber id is monotonic");
  require(second_epoch == 0, "second subscriber does not start an epoch");

  require(stream.unsubscribe(a, last), "unsubscribe first subscriber");
  require(!last, "second subscriber remains");
  require(!stream.unsubscribe(a, last), "unsubscribing twice fails");
  require(!last, "unknown unsubscribe clears last flag");
  last = true;
  require(stream.unsubscribe(b, last), "unsubscribe last subscriber");
  require(last, "last subscriber transition reported");

  DamageStream capacity;
  std::vector<std::uint64_t> ids;
  for (std::size_t i = 0; i < DamageStream::max_subscribers; ++i) {
    std::uint64_t was_first = 1;
    const std::uint64_t id = capacity.subscribe(800, 600, was_first);
    require(id != 0, "capacity subscriber id is nonzero");
    require((was_first != 0) == (i == 0), "capacity first subscriber epoch");
    if (!ids.empty()) require(id > ids.back(), "capacity ids are monotonic");
    ids.push_back(id);
  }
  std::uint64_t was_first = 1;
  require(capacity.subscribe(800, 600, was_first) == 0, "ninth subscribe is rejected");
  require(was_first == 0, "rejected subscribe clears first epoch");
  bool was_last = true;
  require(capacity.unsubscribe(ids[3], was_last), "unsubscribe frees a slot");
  require(!was_last, "capacity is not empty after one unsubscribe");
  was_first = 1;
  const std::uint64_t replacement = capacity.subscribe(800, 600, was_first);
  require(replacement != 0, "subscribe succeeds after freeing a slot");
  require(was_first == 0, "replacement is not first");

  require(DamageStream::formatReady(1920, 1080) ==
              "event: ready\ndata: {\"width\":1920,\"height\":1080}\n\n",
          "ready wire framing");
  require(DamageStream::formatKeepalive() == ": keepalive\n\n", "keepalive wire framing");

  DamageEvent with_rects;
  with_rects.sequence = 42;
  with_rects.timestamp_us = 1234567;
  with_rects.width = 1920;
  with_rects.height = 1080;
  with_rects.kind = DamageKind::rects;
  with_rects.rects = {{1, 2, 3, 4}, {10, 20, 30, 40}};
  require(DamageStream::formatDamage(with_rects) ==
              "id: 42\nevent: damage\ndata: {\"sequence\":42,\"timestamp_us\":1234567,\"width\":1920,"
              "\"height\":1080,\"full\":false,\"rects\":[{\"x\":1,\"y\":2,\"width\":3,\"height\":4},"
              "{\"x\":10,\"y\":20,\"width\":30,\"height\":40}]}\n\n",
          "damage with rects wire framing");

  DamageEvent full;
  full.sequence = 43;
  full.timestamp_us = 7654321;
  full.width = 1920;
  full.height = 1080;
  full.kind = DamageKind::full;
  full.rects = {{1, 1, 1, 1}};
  require(DamageStream::formatDamage(full) ==
              "id: 43\nevent: damage\ndata: {\"sequence\":43,\"timestamp_us\":7654321,\"width\":1920,"
              "\"height\":1080,\"full\":true,\"rects\":[]}\n\n",
          "full damage wire framing omits rects");

  DamageEvent oversized;
  oversized.sequence = 44;
  oversized.timestamp_us = 99;
  oversized.width = 640;
  oversized.height = 480;
  oversized.kind = DamageKind::rects;
  for (int i = 0; i < 65; ++i) oversized.rects.push_back({i, i, 2, 2});

  DamageEvent exactly_max;
  exactly_max.sequence = 45;
  exactly_max.timestamp_us = 100;
  exactly_max.width = 64;
  exactly_max.height = 64;
  exactly_max.kind = DamageKind::rects;
  for (int i = 0; i < 64; ++i) exactly_max.rects.push_back({i, i, 1, 1});

  DamageStream normalize_stream;
  std::uint64_t normalize_first = 0;
  const std::uint64_t normalize_id = normalize_stream.subscribe(640, 480, normalize_first);
  require(normalize_id != 0 && normalize_first != 0, "normalize subscriber registered");
  require(normalize_stream.markArmed(normalize_first, 640, 480), "normalize observation armed");
  std::string out;
  bool more_pending = true;
  require(normalize_stream.nextPayload(normalize_id, out, more_pending), "ready payload available");
  require(out == DamageStream::formatReady(640, 480), "ready payload matches framing");
  require(!more_pending, "ready payload leaves nothing pending");
  oversized.sequence = 7;
  oversized.timestamp_us = 700;
  require(normalize_stream.publish(oversized), "oversized publish accepted");
  require(normalize_stream.nextPayload(normalize_id, out, more_pending), "normalized payload available");
  require(out ==
              "id: 7\nevent: damage\ndata: {\"sequence\":7,\"timestamp_us\":700,\"width\":640,\"height\":480,"
              "\"full\":true,\"rects\":[]}\n\n",
          "publish collapses oversized rects");
  require(!more_pending && !normalize_stream.hasPending(normalize_id), "normalize queue is empty after drain");
  require(normalize_stream.publish(exactly_max), "exactly 64 rects publish accepted");
  require(normalize_stream.nextPayload(normalize_id, out, more_pending), "64 rect payload available");
  require(out.find("\"full\":false") != std::string::npos, "64 rects stays non-full");
  require(out.find("{\"x\":63,\"y\":63,\"width\":1,\"height\":1}") != std::string::npos,
          "64 rects are all formatted");
  require(!more_pending && !normalize_stream.hasPending(normalize_id), "64 rect queue is empty after drain");

  DamageStream empty_stream;
  DamageEvent none_event;
  none_event.kind = DamageKind::none;
  require(!empty_stream.publish(none_event), "publish with no subscribers fails");
  require(!empty_stream.publish(with_rects), "publish rects with no subscribers fails");

  DamageStream none_stream;
  std::uint64_t none_first = 0;
  const std::uint64_t none_id = none_stream.subscribe(320, 240, none_first);
  require(none_id != 0 && none_first != 0, "none subscriber registered");
  require(none_stream.markArmed(none_first, 320, 240), "none observation armed");
  std::string none_out = "stale";
  bool none_more = true;
  require(none_stream.nextPayload(none_id, none_out, none_more), "ready before none publish");
  none_out = "stale";
  none_more = true;
  require(!none_stream.publish(none_event), "publish none fails with subscribers");
  require(!none_stream.hasPending(none_id), "publish none queues nothing");
  require(!none_stream.nextPayload(none_id, none_out, none_more), "empty nextPayload returns false");
  require(none_out.empty() && !none_more, "empty nextPayload clears outputs");

  DamageStream overflow;
  std::uint64_t overflow_first = 0;
  const std::uint64_t overflow_id = overflow.subscribe(800, 600, overflow_first);
  require(overflow_id != 0 && overflow_first != 0, "overflow subscriber registered");
  require(overflow.markArmed(overflow_first, 800, 600), "overflow observation armed");
  std::string payload;
  bool overflow_more = true;
  require(overflow.nextPayload(overflow_id, payload, overflow_more), "overflow ready drained");
  require(!overflow_more, "overflow ready leaves nothing pending");

  std::int64_t latest_timestamp = 0;
  for (std::uint64_t seq = 1; seq <= 40; ++seq) {
    DamageEvent event;
    event.sequence = seq;
    event.timestamp_us = static_cast<std::int64_t>(seq) * 1000;
    event.width = 800;
    event.height = 600;
    event.kind = DamageKind::rects;
    event.rects = {{static_cast<int>(seq), static_cast<int>(seq) + 1, 10, 20}};
    latest_timestamp = event.timestamp_us;
    require(overflow.publish(event), "overflow publish accepted");
  }
  for (std::uint64_t seq = 1; seq <= 31; ++seq) {
    DamageEvent expected;
    expected.sequence = seq;
    expected.timestamp_us = static_cast<std::int64_t>(seq) * 1000;
    expected.width = 800;
    expected.height = 600;
    expected.kind = DamageKind::rects;
    expected.rects = {{static_cast<int>(seq), static_cast<int>(seq) + 1, 10, 20}};
    require(overflow.nextPayload(overflow_id, payload, overflow_more), "queued event payload available");
    require(payload == DamageStream::formatDamage(expected), "queued event preserves original payload");
    require(overflow_more, "queued events report more pending");
  }
  DamageEvent coalesced;
  coalesced.sequence = 40;
  coalesced.timestamp_us = latest_timestamp;
  coalesced.width = 800;
  coalesced.height = 600;
  coalesced.kind = DamageKind::full;
  require(overflow.nextPayload(overflow_id, payload, overflow_more), "coalesced payload available");
  require(payload == DamageStream::formatDamage(coalesced), "overflow coalesces tail into full event");
  require(payload.find("\"sequence\":40") != std::string::npos, "coalesced sequence is latest");
  require(payload.find("\"timestamp_us\":" + std::to_string(latest_timestamp)) != std::string::npos,
          "coalesced timestamp is latest");
  require(payload.find("\"full\":true") != std::string::npos && payload.find("\"rects\":[]") != std::string::npos,
          "coalesced event is full with no rects");
  require(!overflow_more, "last queued event reports no more pending");
  require(!overflow.hasPending(overflow_id), "overflow queue fully drained");
  require(!overflow.nextPayload(overflow_id, payload, overflow_more), "drained queue returns false");

  DamageStream keepalive;
  std::uint64_t keepalive_first = 0;
  const std::uint64_t keepalive_id = keepalive.subscribe(1024, 768, keepalive_first);
  require(keepalive_id != 0 && keepalive_first != 0, "keepalive subscriber registered");
  require(keepalive.markArmed(keepalive_first, 1024, 768), "keepalive observation armed");
  keepalive.markKeepalive(keepalive_id);
  require(keepalive.nextPayload(keepalive_id, payload, overflow_more), "ready precedes suppressed keepalive");
  require(payload == DamageStream::formatReady(1024, 768), "ready payload with suppressed keepalive");
  require(!overflow_more, "keepalive suppressed while ready pending");

  keepalive.markKeepalive(keepalive_id);
  require(keepalive.hasPending(keepalive_id), "idle keepalive is pending");
  require(keepalive.nextPayload(keepalive_id, payload, overflow_more), "idle keepalive payload");
  require(payload == ": keepalive\n\n", "idle keepalive framing");
  require(!overflow_more && !keepalive.hasPending(keepalive_id), "keepalive consumed");

  DamageEvent real_event;
  real_event.sequence = 9;
  real_event.timestamp_us = 9000;
  real_event.width = 1024;
  real_event.height = 768;
  real_event.kind = DamageKind::rects;
  real_event.rects = {{4, 4, 8, 8}};
  require(keepalive.publish(real_event), "publish real event");
  keepalive.markKeepalive(keepalive_id);
  require(keepalive.nextPayload(keepalive_id, payload, overflow_more), "real event beats keepalive");
  require(payload == DamageStream::formatDamage(real_event), "real event payload framing");
  require(!overflow_more && !keepalive.hasPending(keepalive_id), "keepalive suppressed while events queued");

  keepalive.markKeepalive(keepalive_id);
  require(keepalive.hasPending(keepalive_id), "keepalive pending before real event");
  require(keepalive.publish(real_event), "real event published while keepalive pending");
  require(keepalive.nextPayload(keepalive_id, payload, overflow_more), "real event takes priority over keepalive");
  require(payload == DamageStream::formatDamage(real_event), "damage payload resets keepalive");
  require(!overflow_more && !keepalive.hasPending(keepalive_id), "real event clears pending keepalive");

  keepalive.markKeepalive(9999);
  require(!keepalive.hasPending(9999), "unknown subscriber has no pending payload");
  payload = "stale";
  overflow_more = true;
  require(!keepalive.nextPayload(9999, payload, overflow_more), "unknown subscriber has no payload");
  require(payload.empty() && !overflow_more, "unknown subscriber clears outputs");

  keepalive.closeAll();
  require(!keepalive.hasPending(keepalive_id), "closeAll drops pending payloads");
  require(!keepalive.publish(real_event), "publish after closeAll fails");

  DamageStream broadcast;
  std::uint64_t broadcast_epoch = 0;
  const std::uint64_t one = broadcast.subscribe(100, 100, broadcast_epoch);
  std::uint64_t broadcast_second = 1;
  const std::uint64_t two = broadcast.subscribe(100, 100, broadcast_second);
  require(one != 0 && two != 0 && broadcast_epoch != 0 && broadcast_second == 0,
          "broadcast subscribers registered");
  require(broadcast.markArmed(broadcast_epoch, 100, 100), "broadcast observation armed");
  require(broadcast.nextPayload(one, payload, overflow_more), "broadcast ready one");
  require(broadcast.nextPayload(two, payload, overflow_more), "broadcast ready two");
  require(broadcast.publish(real_event), "broadcast publish");
  std::string first_payload;
  std::string second_payload;
  require(broadcast.nextPayload(one, first_payload, overflow_more), "broadcast first payload");
  require(broadcast.nextPayload(two, second_payload, overflow_more), "broadcast second payload");
  require(first_payload == DamageStream::formatDamage(real_event) &&
              second_payload == DamageStream::formatDamage(real_event),
          "broadcast delivers to every subscriber");

  DamageStream ready_gate;
  std::uint64_t ready_gate_first = 0;
  const std::uint64_t waiting = ready_gate.subscribe(1280, 720, ready_gate_first);
  require(waiting != 0 && ready_gate_first != 0, "waiting subscriber registered");
  require(!ready_gate.hasPending(waiting), "unarmed subscriber has no ready queued");
  std::string gated_payload = "stale";
  bool gated_more = true;
  require(!ready_gate.nextPayload(waiting, gated_payload, gated_more), "no payload before arming");
  require(gated_payload.empty() && !gated_more, "empty pre-arm nextPayload clears outputs");
  require(!ready_gate.publish(real_event), "pre-arm publish is ignored");
  require(!ready_gate.markKeepalive(waiting), "pre-arm keepalive is rejected");
  require(!ready_gate.hasPending(waiting), "pre-arm damage and keepalive queue nothing");
  require(ready_gate.markArmed(ready_gate_first, 1280, 720), "arming queues ready for waiting subscriber");
  require(ready_gate.hasPending(waiting), "armed subscriber owes ready");
  require(ready_gate.nextPayload(waiting, gated_payload, gated_more), "armed ready available");
  require(gated_payload == DamageStream::formatReady(1280, 720), "armed ready carries armed dimensions");
  require(!gated_more && !ready_gate.hasPending(waiting), "armed ready leaves nothing pending");
  require(ready_gate.publish(real_event), "post-arm publish accepted");
  require(ready_gate.nextPayload(waiting, gated_payload, gated_more), "post-arm damage delivered");
  require(gated_payload == DamageStream::formatDamage(real_event), "post-arm damage framing");

  DamageStream rearm;
  std::uint64_t rearm_first = 0;
  const std::uint64_t departing = rearm.subscribe(800, 600, rearm_first);
  require(departing != 0 && rearm_first != 0, "departing subscriber registered");
  bool rearm_last = false;
  require(rearm.unsubscribe(departing, rearm_last), "departing subscriber unsubscribed");
  require(rearm_last, "departing subscriber was last");
  require(!rearm.markArmed(rearm_first, 800, 600), "markArmed returns false with no subscribers");
  std::uint64_t rearm_next_first = 0;
  const std::uint64_t rearm_next = rearm.subscribe(1024, 768, rearm_next_first);
  require(rearm_next != 0 && rearm_next_first != 0, "next subscriber registered");
  require(!rearm.hasPending(rearm_next), "next subscriber waits for arming");
  std::string rearm_payload;
  bool rearm_more = true;
  require(!rearm.nextPayload(rearm_next, rearm_payload, rearm_more), "next subscriber has no pre-arm payload");
  require(rearm.markArmed(rearm_next_first, 1024, 768), "arming queues ready for next subscriber");
  require(rearm.nextPayload(rearm_next, rearm_payload, rearm_more), "next subscriber ready available");
  require(rearm_payload == DamageStream::formatReady(1024, 768), "next subscriber ready dimensions");
  require(!rearm_more && !rearm.hasPending(rearm_next), "next subscriber ready drained");

  bool rearm_last_after = false;
  require(rearm.unsubscribe(rearm_next, rearm_last_after), "armed subscriber unsubscribed");
  require(rearm_last_after, "armed subscriber was last");
  std::uint64_t reset_first = 0;
  const std::uint64_t reset_id = rearm.subscribe(640, 480, reset_first);
  require(reset_id != 0 && reset_first != 0, "subscriber after armed disconnect registered");
  require(!rearm.hasPending(reset_id), "subscriber after armed disconnect waits for arming");
  require(rearm.markArmed(reset_first, 640, 480), "re-arming queues ready after disconnect");
  require(rearm.nextPayload(reset_id, rearm_payload, rearm_more), "ready after re-arm available");
  require(rearm_payload == DamageStream::formatReady(640, 480), "ready after re-arm dimensions");
  rearm.closeAll();
  std::uint64_t closed_first = 0;
  const std::uint64_t closed_id = rearm.subscribe(1600, 900, closed_first);
  require(closed_id != 0 && closed_first != 0, "subscriber after closeAll registered");
  require(!rearm.hasPending(closed_id), "subscriber after closeAll waits for arming");
  require(rearm.markArmed(closed_first, 1600, 900), "arming after closeAll queues ready");

  DamageStream stale_arm;
  std::uint64_t stale_first = 0;
  const std::uint64_t stale_old = stale_arm.subscribe(800, 600, stale_first);
  require(stale_old != 0 && stale_first != 0, "stale arm subscriber registered");
  bool stale_last = false;
  require(stale_arm.unsubscribe(stale_old, stale_last) && stale_last, "stale arm subscriber disconnected");
  std::uint64_t reconnect_first = 0;
  const std::uint64_t reconnected = stale_arm.subscribe(1024, 768, reconnect_first);
  require(reconnected != 0 && reconnect_first != 0 && reconnect_first != stale_first,
          "reconnect gets a fresh epoch");
  require(stale_arm.awaitingReady(reconnected), "reconnected subscriber awaits ready");
  require(!stale_arm.markArmed(stale_first, 800, 600), "stale epoch markArmed is rejected");
  require(stale_arm.awaitingReady(reconnected), "stale epoch leaves subscriber awaiting ready");
  require(!stale_arm.hasPending(reconnected), "stale epoch queues no ready");
  std::uint64_t stale_late_first = 0;
  const std::uint64_t stale_late = stale_arm.subscribe(1024, 768, stale_late_first);
  require(stale_arm.awaitingReady(stale_late), "stale epoch did not arm the stream");
  require(stale_arm.markArmed(reconnect_first, 1024, 768), "current epoch markArmed succeeds");
  require(!stale_arm.awaitingReady(reconnected), "current epoch arms reconnected subscriber");
  require(!stale_arm.awaitingReady(stale_late), "current epoch arms late subscriber");
  std::string stale_payload;
  bool stale_more = true;
  require(stale_arm.nextPayload(reconnected, stale_payload, stale_more), "fresh epoch ready payload available");
  require(stale_payload == DamageStream::formatReady(1024, 768), "fresh epoch ready dimensions");
  require(!stale_more && !stale_arm.hasPending(reconnected), "fresh epoch ready drained");
  require(stale_arm.nextPayload(stale_late, stale_payload, stale_more), "late subscriber ready payload available");
  require(stale_payload == DamageStream::formatReady(1024, 768), "late subscriber ready dimensions");
  require(!stale_more && !stale_arm.hasPending(stale_late), "late subscriber ready drained");

  DamageStream resize;
  std::uint64_t resize_first = 0;
  const std::uint64_t resize_id = resize.subscribe(800, 600, resize_first);
  require(resize_id != 0 && resize_first != 0, "resize subscriber registered");
  require(resize.markArmed(resize_first, 800, 600), "resize observation armed");
  std::string resize_payload;
  bool resize_more = true;
  require(resize.nextPayload(resize_id, resize_payload, resize_more), "resize initial ready available");
  require(resize_payload == DamageStream::formatReady(800, 600), "resize initial ready dimensions");
  std::uint64_t live_resize_first = 0;
  const std::uint64_t live_resize = resize.subscribe(1024, 768, live_resize_first);
  require(live_resize != 0 && live_resize_first == 0, "live resize subscriber registered");
  require(resize.nextPayload(live_resize, resize_payload, resize_more), "live resize ready available");
  require(resize_payload == DamageStream::formatReady(1024, 768),
          "armed subscribe prefers live caller dimensions");
  require(!resize_more && !resize.hasPending(live_resize), "live resize ready drained");
  DamageEvent resized_event;
  resized_event.sequence = 60;
  resized_event.timestamp_us = 6000;
  resized_event.width = 1280;
  resized_event.height = 720;
  resized_event.kind = DamageKind::full;
  require(resize.publish(resized_event), "resize publish accepted");
  std::uint64_t resize_late_first = 0;
  const std::uint64_t resize_late = resize.subscribe(0, 0, resize_late_first);
  require(resize_late != 0 && resize_late_first == 0, "late resize subscriber registered");
  require(resize.nextPayload(resize_late, resize_payload, resize_more), "late resize ready available");
  require(resize_payload == DamageStream::formatReady(1280, 720),
          "late subscriber falls back to cached publish dimensions");
  require(!resize_more && !resize.hasPending(resize_late), "late resize ready drained");

  std::puts("damage stream checks passed");
  return 0;
}
