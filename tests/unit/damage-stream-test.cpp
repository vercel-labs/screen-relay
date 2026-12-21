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
  std::uint64_t epoch = 0;
  const std::uint64_t a = stream.subscribe(1920, 1080, epoch);
  require(a != 0 && epoch != 0 && !stream.hasPending(a) && stream.awaitingReady(a), "first subscribe unarmed");
  std::uint64_t second_epoch = 1;
  const std::uint64_t b = stream.subscribe(1280, 720, second_epoch);
  require(b > a && second_epoch == 0, "second subscribe does not start epoch");

  DamageEvent pre_ready{1, 100, 1920, 1080, DamageKind::rects, {{1, 2, 3, 4}}};
  require(!stream.publish(pre_ready), "publish before arming is ignored");
  require(!stream.markKeepalive(a), "keepalive blocked while awaiting ready");
  require(!stream.markArmed(epoch + 99, 1920, 1080), "stale epoch rejected");
  require(stream.markArmed(epoch, 1920, 1080) && stream.hasPending(a) && stream.hasPending(b), "arming queues ready");

  std::string payload;
  bool more = false;
  require(stream.nextPayload(a, payload, more) && payload == "event: ready\ndata: {\"width\":1920,\"height\":1080}\n\n" && !more,
          "ready payload mismatch");
  require(stream.markKeepalive(a) && stream.nextPayload(a, payload, more) && payload == ": keepalive\n\n", "keepalive mismatch");

  DamageEvent exact{2, 200, 1920, 1080, DamageKind::rects, {}};
  for (int i = 0; i < int(DamageStream::max_wire_rects); ++i) exact.rects.push_back({i, 0, 1, 1});
  require(stream.publish(exact) && stream.nextPayload(a, payload, more), "64-rect event published");
  require(payload.find("\"full\":false") != std::string::npos, "64 rects must stay rect list");

  DamageEvent over_rects = exact;
  over_rects.sequence = 3;
  over_rects.rects.push_back({99, 0, 1, 1});
  require(stream.publish(over_rects) && stream.nextPayload(a, payload, more), "65-rect event published");
  require(payload.find("\"full\":true,\"rects\":[]") != std::string::npos, "65 rects must collapse to full");

  DamageEvent resized{4, 300, 1024, 768, DamageKind::full, {}};
  require(stream.publish(resized), "resize event published");
  std::uint64_t late_epoch = 1;
  const std::uint64_t late = stream.subscribe(800, 600, late_epoch);
  require(late > b && late_epoch == 0 && stream.nextPayload(late, payload, more) &&
              payload == "event: ready\ndata: {\"width\":1024,\"height\":768}\n\n",
          "late subscriber must receive latest armed dimensions");

  for (std::size_t i = 0; i < DamageStream::max_queued_events + 5; ++i) {
    DamageEvent ev{10 + i, 1000 + std::int64_t(i), 1024, 768, DamageKind::rects, {{int(i), 0, 4, 4}}};
    require(stream.publish(ev), "overflow publish failed");
  }
  std::size_t drained = 0;
  std::string last_payload;
  while (stream.nextPayload(late, payload, more)) {
    last_payload = payload;
    ++drained;
  }
  require(drained == DamageStream::max_queued_events && last_payload.find("\"full\":true,\"rects\":[]") != std::string::npos,
          "queue overflow must cap at 64 and coalesce tail to full");

  bool last = true;
  require(stream.unsubscribe(a, last) && !last, "unsubscribe a");
  require(stream.unsubscribe(b, last) && !last, "unsubscribe b");
  require(stream.unsubscribe(late, last) && last, "unsubscribe last reports last");
  require(!stream.unsubscribe(late, last) && !last, "double unsubscribe returns false");

  DamageStream cap;
  std::vector<std::uint64_t> ids;
  for (std::size_t i = 0; i < DamageStream::max_subscribers; ++i) {
    std::uint64_t fe = 1;
    const std::uint64_t id = cap.subscribe(800, 600, fe);
    require(id != 0 && (fe != 0) == (i == 0), "capacity subscribe failed");
    ids.push_back(id);
  }
  std::uint64_t ninth_epoch = 1;
  require(cap.subscribe(800, 600, ninth_epoch) == 0 && ninth_epoch == 0, "ninth subscriber must be rejected");
  cap.closeAll();
  std::uint64_t next_epoch = 0;
  require(cap.subscribe(800, 600, next_epoch) != 0 && next_epoch != 0, "closeAll must clear subscribers and reset arming");

  std::puts("damage stream checks passed");
  return 0;
}
