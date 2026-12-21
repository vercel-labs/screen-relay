#include "backends/linux/android/damage.hpp"
#include "core/capture-source.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#endif

namespace {

unsigned long checks = 0;

void require(bool condition, const char* format, ...) {
  if (condition) {
    ++checks;
    return;
  }
  va_list args;
  va_start(args, format);
  std::fprintf(stderr, "android-damage-test failed: ");
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fputc('\n', stderr);
  std::exit(1);
}

/// Written from the ABI comment alone, so it validates the kernel rather than mirroring its code.
uint64_t referenceMask(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint64_t nbytes) {
  const uint64_t limit = nbytes & ~uint64_t(15);
  uint64_t mask = 0;
  for (uint64_t block = 0; block < 64; ++block) {
    const uint64_t begin = block * 64;
    if (begin >= limit) break;
    const uint64_t end = std::min<uint64_t>(begin + 64, limit);
    for (uint64_t i = begin; i < end; ++i) {
      if (a[size_t(i)] != b[size_t(i)]) {
        mask |= uint64_t(1) << block;
        break;
      }
    }
  }
  return mask;
}

relay::android::KernelLoadOptions fallbackOptions() {
  relay::android::KernelLoadOptions options;
  options.path = "/nonexistent/zerolang/row_dirty_mask64.bin";
  options.require_root_owned = false;
  options.enable_execution = false;
  options.log_errors = false;
  return options;
}

struct Frame {
  int width = 0, height = 0;
  std::vector<uint8_t> pixels;

  Frame(int w, int h) : width(w), height(h), pixels(size_t(w) * size_t(h) * 4, 0) {}

  size_t offset(int x, int y) const { return (size_t(y) * size_t(width) + size_t(x)) * 4; }

  void set(int x, int y, uint8_t value) {
    uint8_t* pixel = pixels.data() + offset(x, y);
    pixel[0] = value;
    pixel[1] = static_cast<uint8_t>(value ^ 0x55);
    pixel[2] = static_cast<uint8_t>(value ^ 0xAA);
    pixel[3] = 0xFF;
  }

  void fill(uint8_t value) {
    for (int y = 0; y < height; ++y)
      for (int x = 0; x < width; ++x) set(x, y, value);
  }
};

bool coversOne(const std::vector<relay::DamageRect>& rects, int x, int y) {
  for (const relay::DamageRect& rect : rects)
    if (x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height) return true;
  return false;
}

void requireRectsInside(const std::vector<relay::DamageRect>& rects, int width, int height, const char* what) {
  for (const relay::DamageRect& rect : rects) {
    require(rect.width > 0 && rect.height > 0, "%s: empty rect %d,%d %dx%d", what, rect.x, rect.y, rect.width,
            rect.height);
    require(rect.x >= 0 && rect.y >= 0, "%s: negative rect %d,%d", what, rect.x, rect.y);
    require(rect.x + rect.width <= width && rect.y + rect.height <= height,
            "%s: rect %d,%d %dx%d exceeds %dx%d", what, rect.x, rect.y, rect.width, rect.height, width, height);
  }
}

void requireSynced(const std::vector<uint8_t>& front, const std::vector<uint8_t>& ready, const char* what) {
  require(front.size() == ready.size(), "%s: front has %zu bytes, ready has %zu", what, front.size(), ready.size());
  require(std::memcmp(front.data(), ready.data(), ready.size()) == 0, "%s: front buffer differs from ready", what);
}

bool equalRect(const relay::DamageRect& rect, int x, int y, int width, int height) {
  return rect.x == x && rect.y == y && rect.width == width && rect.height == height;
}

void testRowMaskReference() {
  using relay::android::row_dirty_mask64_fallback;
  const uint64_t sizes[] = {0, 1, 15, 16, 63, 64, 2880, 4096};
  for (const uint64_t nbytes : sizes) {
    std::vector<uint8_t> a(size_t(nbytes) + 32, 0x40);
    std::vector<uint8_t> b = a;
    require(row_dirty_mask64_fallback(a.data(), b.data(), nbytes) == 0, "identical bytes at nbytes=%llu must be clean",
            static_cast<unsigned long long>(nbytes));

    std::vector<uint64_t> indices;
    for (uint64_t i = 0; i < std::min<uint64_t>(nbytes, 140); ++i) indices.push_back(i);
    if (nbytes > 140) {
      const uint64_t limit = nbytes & ~uint64_t(15);
      for (uint64_t i = limit > 3 ? limit - 3 : 0; i < std::min<uint64_t>(limit + 3, nbytes); ++i) indices.push_back(i);
      for (uint64_t i = nbytes > 8 ? nbytes - 8 : 0; i < nbytes; ++i) indices.push_back(i);
    }
    for (const uint64_t index : indices) {
      b = a;
      b[size_t(index)] ^= 0xFF;
      const uint64_t expected = referenceMask(a, b, nbytes);
      require(row_dirty_mask64_fallback(a.data(), b.data(), nbytes) == expected,
              "single byte diff at %llu of %llu must match the reference", static_cast<unsigned long long>(index),
              static_cast<unsigned long long>(nbytes));
      require(row_dirty_mask64_fallback(b.data(), a.data(), nbytes) == expected,
              "the mask must not depend on argument order at %llu", static_cast<unsigned long long>(index));
    }

    if (nbytes > 0) {
      const uint64_t limit = nbytes & ~uint64_t(15);
      if (limit < nbytes) {
        b = a;
        b[size_t(nbytes - 1)] ^= 0xFF;
        require(row_dirty_mask64_fallback(a.data(), b.data(), nbytes) == 0,
                "a trailing byte past the aligned prefix must not set a bit at nbytes=%llu",
                static_cast<unsigned long long>(nbytes));
      }
    }

    if (nbytes >= 64) {
      b = a;
      for (uint64_t i = 0; i < 64; ++i) b[size_t(i)] ^= 0x01;
      require(row_dirty_mask64_fallback(a.data(), b.data(), nbytes) == 1, "a full first block must set bit 0 only");
    }
  }

  std::vector<uint8_t> a(4096, 0x20), b(4096, 0x20);
  for (uint64_t block = 0; block < 64; ++block) {
    std::fill(b.begin(), b.end(), 0x20);
    b[size_t(block * 64)] = 0x21;
    require(row_dirty_mask64_fallback(a.data(), b.data(), 4096) == (uint64_t(1) << block),
            "dirty bit %llu must be reported alone", static_cast<unsigned long long>(block));
    b[size_t(block * 64)] = 0x20;
    b[size_t(std::min<uint64_t>(block * 64 + 63, 4095))] = 0x21;
    require(row_dirty_mask64_fallback(a.data(), b.data(), 4096) == (uint64_t(1) << block),
            "the last byte of block %llu must be reported", static_cast<unsigned long long>(block));
  }
}

void testSha256Vectors() {
  using relay::android::sha256Hex;
  require(sha256Hex(nullptr, 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "empty digest mismatch");
  const uint8_t abc[3] = {'a', 'b', 'c'};
  require(sha256Hex(abc, sizeof(abc)) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "abc digest mismatch");
  std::vector<uint8_t> long_input(1000);
  for (size_t i = 0; i < long_input.size(); ++i) long_input[i] = static_cast<uint8_t>(i);
  require(sha256Hex(long_input.data(), long_input.size()).size() == 64, "long digest must be 64 hex characters");
}

void testFirstFrameReportsFull() {
  relay::android::AndroidDamageTracker tracker(fallbackOptions());
  Frame ready(720, 1280);
  ready.fill(0x33);
  std::vector<uint8_t> front(ready.pixels.size(), 0x00);
  std::vector<relay::DamageRect> rects;

  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects),
          "the first frame must report a full frame");
  require(rects.empty(), "a full frame must not carry rects");
  requireSynced(front, ready.pixels, "first frame");
  const relay::android::DamageStats first = tracker.stats();
  require(first.frames_total == 1, "frames_total must count the first frame");
  require(first.frames_full == 1, "frames_full must count the first frame");
  require(first.frames_partial == 0, "frames_partial must stay 0 on a full frame");
  require(first.frames_since_dirty == 0, "a full frame must clear the settled counter");
  require(first.total_mbs == 45 * 80, "720x1280 must report 45x80 macroblocks, got %d", first.total_mbs);
  require(first.last_dirty_mbs == first.total_mbs, "a full frame must report every macroblock dirty");
  require(first.last_dirty_pct == 100.0, "a full frame must report 100 percent dirty");
  require(first.last_rects.size() == 1 && equalRect(first.last_rects[0], 0, 0, 720, 1280),
          "a full frame must report its own rect");
  require(first.kernel_mode == "cpp-fallback", "an unpinned kernel must report cpp-fallback, got %s",
          first.kernel_mode.c_str());
}

void testIdenticalFramesSettle() {
  relay::android::AndroidDamageTracker tracker(fallbackOptions());
  Frame ready(720, 1280);
  ready.fill(0x11);
  std::vector<uint8_t> front(ready.pixels.size(), 0);
  std::vector<relay::DamageRect> rects;
  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "first frame is full");

  for (uint64_t expected = 1; expected <= 3; ++expected) {
    rects.push_back(relay::DamageRect{1, 2, 3, 4});
    require(tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects),
            "an unchanged frame must report known damage");
    require(rects.empty(), "an unchanged frame must report 0 rects");
    const relay::android::DamageStats stats = tracker.stats();
    require(stats.frames_since_dirty == expected, "frames_since_dirty must count up to %llu, got %llu",
            static_cast<unsigned long long>(expected), static_cast<unsigned long long>(stats.frames_since_dirty));
    require(stats.last_dirty_mbs == 0, "an unchanged frame must report 0 dirty macroblocks");
    require(stats.last_dirty_pct == 0.0, "an unchanged frame must report 0 percent dirty");
    require(stats.last_rects.empty(), "an unchanged frame must clear the reported rects");
    require(stats.frames_partial == 0, "an unchanged frame is not a partial frame");
    requireSynced(front, ready.pixels, "unchanged frame");
  }
}

void testSinglePixelDamage() {
  struct Case {
    int width, height, x, y, rect_x, rect_y, rect_width, rect_height;
  };
  const Case cases[] = {
      {720, 1280, 0, 0, 0, 0, 16, 16},
      {720, 1280, 719, 1279, 704, 1264, 16, 16},
      {720, 1280, 700, 40, 688, 32, 16, 16},
      {722, 1080, 0, 0, 0, 0, 16, 16},
      {722, 1080, 721, 1079, 720, 1072, 2, 8},
      {722, 1080, 240, 543, 240, 528, 16, 16},
  };
  for (const Case& current : cases) {
    relay::android::AndroidDamageTracker tracker(fallbackOptions());
    Frame ready(current.width, current.height);
    ready.fill(0x60);
    std::vector<uint8_t> front(ready.pixels.size(), 0);
    std::vector<relay::DamageRect> rects;
    require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "first frame is full");
    requireSynced(front, ready.pixels, "first frame");

    ready.set(current.x, current.y, 0xF0);
    require(tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects),
            "%dx%d damage at %d,%d must be partial", current.width, current.height, current.x, current.y);
    require(rects.size() == 1, "%dx%d damage at %d,%d must report exactly 1 rect, got %zu", current.width,
            current.height, current.x, current.y, rects.size());
    require(equalRect(rects[0], current.rect_x, current.rect_y, current.rect_width, current.rect_height),
            "%dx%d damage at %d,%d must report %d,%d %dx%d, got %d,%d %dx%d", current.width, current.height,
            current.x, current.y, current.rect_x, current.rect_y, current.rect_width, current.rect_height, rects[0].x,
            rects[0].y, rects[0].width, rects[0].height);
    requireSynced(front, ready.pixels, "single pixel damage");

    const relay::android::DamageStats stats = tracker.stats();
    require(stats.frames_partial == 1, "a partial frame must increment frames_partial");
    require(stats.last_dirty_mbs == 1, "a single pixel must dirty 1 macroblock, got %d", stats.last_dirty_mbs);
    require(stats.last_diff_ns > 0, "a diff must report its duration");
    require(stats.last_rects.size() == 1, "stats must keep the last rects");
  }
}

void testWideFrameStrips() {
  relay::android::AndroidDamageTracker tracker(fallbackOptions());
  Frame ready(1080, 1920);
  ready.fill(0x22);
  std::vector<uint8_t> front(ready.pixels.size(), 0);
  std::vector<relay::DamageRect> rects;
  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "first frame is full");
  require(tracker.stats().total_mbs == 68 * 120, "1080x1920 must report 68x120 macroblocks, got %d",
          tracker.stats().total_mbs);

  struct Case {
    int x, rect_x, rect_width;
  };
  const Case cases[] = {{1020, 1008, 16}, {1024, 1024, 16}, {1079, 1072, 8}, {0, 0, 16}, {1031, 1024, 16}};
  for (const Case& current : cases) {
    Frame next = ready;
    next.set(current.x, 600, 0xEE);
    require(tracker.diffAndCopy(front, next.pixels, next.width, next.height, rects),
            "1080-wide damage at x=%d must be partial", current.x);
    require(rects.size() == 1, "1080-wide damage at x=%d must report 1 rect, got %zu", current.x, rects.size());
    require(equalRect(rects[0], current.rect_x, 600 / 16 * 16, current.rect_width, 16),
            "1080-wide damage at x=%d must report %d,%d %dx16, got %d,%d %dx%d", current.x, current.rect_x,
            600 / 16 * 16, current.rect_width, rects[0].x, rects[0].y, rects[0].width, rects[0].height);
    requireSynced(front, next.pixels, "wide frame damage");
    ready = next;
  }

  Frame next = ready;
  next.set(1020, 600, 0x10);
  next.set(1024, 600, 0x20);
  require(tracker.diffAndCopy(front, next.pixels, next.width, next.height, rects), "two column damage is partial");
  require(rects.size() == 1 && equalRect(rects[0], 1008, 592, 32, 16),
          "adjacent columns across the strip boundary must coalesce, got %zu rects", rects.size());
  requireSynced(front, next.pixels, "strip boundary coalesce");
}

void testVerticalCoalescing() {
  struct Result {
    bool partial = false;
    std::vector<relay::DamageRect> rects;
    uint64_t frames_full = 0;
  };
  auto measure = [](const Frame& mutated) {
    Result result;
    relay::android::AndroidDamageTracker tracker(fallbackOptions());
    Frame base(mutated.width, mutated.height);
    base.fill(0x50);
    std::vector<uint8_t> front(base.pixels.size(), 0);
    require(!tracker.diffAndCopy(front, base.pixels, base.width, base.height, result.rects), "first frame is full");
    result.partial = tracker.diffAndCopy(front, mutated.pixels, mutated.width, mutated.height, result.rects);
    requireSynced(front, mutated.pixels, "vertical coalescing");
    result.frames_full = tracker.stats().frames_full;
    return result;
  };

  {
    Frame tall(720, 1520);
    tall.fill(0x50);
    for (int y = 0; y < 80 * 16; ++y) tall.set(100, y, 0xC0);
    const Result result = measure(tall);
    require(result.partial, "a tall dirty column must stay partial");
    require(result.rects.size() == 1, "a tall dirty column must coalesce into 1 rect, got %zu", result.rects.size());
    require(equalRect(result.rects[0], 96, 0, 16, 1280), "the merged rect must be 96,0 16x1280, got %d,%d %dx%d",
            result.rects[0].x, result.rects[0].y, result.rects[0].width, result.rects[0].height);
    requireRectsInside(result.rects, 720, 1520, "vertical coalescing");
    require(result.frames_full == 1, "vertical coalescing must not fall back to a full frame");
  }

  {
    Frame tall(720, 1520);
    tall.fill(0x50);
    for (int y = 0; y < 80 * 16; ++y) {
      tall.set(100, y, 0xC0);
      tall.set(400, y, 0xC0);
    }
    const Result result = measure(tall);
    require(result.rects.size() == 2, "two separated columns must stay 2 rects, got %zu", result.rects.size());
    require(equalRect(result.rects[0], 96, 0, 16, 1280) && equalRect(result.rects[1], 400, 0, 16, 1280),
            "each column must stay its own merged rect");
    require(result.frames_full == 1, "two columns must not fall back to a full frame");
  }

  {
    Frame tall(720, 1520);
    tall.fill(0x50);
    for (int y = 0; y < 40 * 16; ++y) tall.set(100, y, 0xC0);
    for (int y = 41 * 16; y < 80 * 16; ++y) tall.set(100, y, 0xC0);
    const Result result = measure(tall);
    require(result.rects.size() == 2, "a one-band gap must leave 2 rects, got %zu", result.rects.size());
    require(equalRect(result.rects[0], 96, 0, 16, 640) && equalRect(result.rects[1], 96, 656, 16, 624),
            "a gap must stop the merge at the band edge");
  }

  {
    Frame bottom(722, 1080);
    bottom.fill(0x50);
    for (int y = 66 * 16; y < 1080; ++y) bottom.set(100, y, 0xC0);
    const Result result = measure(bottom);
    require(result.rects.size() == 1, "a column ending in the partial band must merge into 1 rect, got %zu",
            result.rects.size());
    require(equalRect(result.rects[0], 96, 1056, 16, 24), "the merged rect must be 96,1056 16x24, got %d,%d %dx%d",
            result.rects[0].x, result.rects[0].y, result.rects[0].width, result.rects[0].height);
    requireRectsInside(result.rects, 722, 1080, "partial bottom band");
  }
}

void testHalfFrameCap() {
  relay::android::AndroidDamageTracker tracker(fallbackOptions());
  Frame ready(720, 1280);
  ready.fill(0x08);
  std::vector<uint8_t> front(ready.pixels.size(), 0);
  std::vector<relay::DamageRect> rects;
  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "first frame is full");
  const uint64_t full_after_first = tracker.stats().frames_full;

  Frame next = ready;
  for (int y = 0; y < 45 * 16; ++y)
    for (int x = 0; x < 720; ++x) next.set(x, y, 0x90);
  require(!tracker.diffAndCopy(front, next.pixels, next.width, next.height, rects),
          "damage above half the frame must report the whole frame");
  require(rects.empty(), "a capped frame must not carry rects");
  requireSynced(front, next.pixels, "half frame cap");
  const relay::android::DamageStats stats = tracker.stats();
  require(stats.frames_full == full_after_first + 1, "the cap must increment frames_full");
  require(stats.frames_partial == 0, "the cap must not count as partial");
  require(stats.last_dirty_pct > 50.0, "the cap must report the measured dirty percentage, got %f",
          stats.last_dirty_pct);
  require(stats.frames_since_dirty == 0, "the cap must clear the settled counter");

  relay::android::AndroidDamageTracker half(fallbackOptions());
  Frame even(720, 1280);
  even.fill(0x08);
  std::vector<uint8_t> half_front(even.pixels.size(), 0);
  std::vector<relay::DamageRect> half_rects;
  require(!half.diffAndCopy(half_front, even.pixels, even.width, even.height, half_rects), "first frame is full");
  Frame next_half = even;
  for (int y = 0; y < 40 * 16; ++y)
    for (int x = 0; x < 720; ++x) next_half.set(x, y, 0x90);
  require(half.diffAndCopy(half_front, next_half.pixels, next_half.width, next_half.height, half_rects),
          "exactly half the frame must stay partial");
  require(half.stats().last_dirty_pct == 50.0, "exactly half must report 50 percent, got %f",
          half.stats().last_dirty_pct);
  require(!half_rects.empty(), "a partial frame must report rects");
  requireRectsInside(half_rects, 720, 1280, "half frame");
  requireSynced(half_front, next_half.pixels, "half frame");
}

void testResetForcesFullFrame() {
  relay::android::AndroidDamageTracker tracker(fallbackOptions());
  Frame ready(722, 1080);
  ready.fill(0x44);
  std::vector<uint8_t> front(ready.pixels.size(), 0);
  std::vector<relay::DamageRect> rects;
  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "first frame is full");
  require(tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "unchanged frame is known");
  require(tracker.stats().frames_since_dirty == 1, "the unchanged frame settles");

  tracker.reset();
  require(tracker.stats().frames_since_dirty == 0, "reset must clear the settled counter");
  const uint64_t full_before = tracker.stats().frames_full;
  ready.set(10, 10, 0x99);
  front.assign(ready.pixels.size(), 0);  // the front buffer is discarded on reconnect
  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects),
          "the frame after reset must report a full frame");
  require(tracker.stats().frames_full == full_before + 1, "the frame after reset must count as full");
  requireSynced(front, ready.pixels, "reset frame");
}

void testRandomDamageSoak() {
  relay::android::AndroidDamageTracker tracker(fallbackOptions());
  Frame ready(722, 1080);
  ready.fill(0x70);
  std::vector<uint8_t> front(ready.pixels.size(), 0);
  std::vector<relay::DamageRect> rects;
  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "first frame is full");

  uint32_t state = 0x12345678u;
  auto nextRandom = [&state] {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  };
  for (int iteration = 0; iteration < 40; ++iteration) {
    const std::vector<uint8_t> previous = front;
    const int count = 1 + int(nextRandom() % 40);
    for (int i = 0; i < count; ++i)
      ready.set(int(nextRandom() % uint32_t(ready.width)), int(nextRandom() % uint32_t(ready.height)),
                static_cast<uint8_t>(nextRandom()));
    const bool partial = tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects);
    requireSynced(front, ready.pixels, "random soak");
    requireRectsInside(rects, ready.width, ready.height, "random soak");
    if (!partial) continue;
    int uncovered = 0;
    for (int y = 0; y < ready.height; ++y) {
      for (int x = 0; x < ready.width; ++x) {
        const size_t offset = ready.offset(x, y);
        if (std::memcmp(&previous[offset], &ready.pixels[offset], 4) == 0) continue;
        if (!coversOne(rects, x, y)) ++uncovered;
      }
    }
    require(uncovered == 0, "iteration %d must cover every changed pixel, %d uncovered", iteration, uncovered);
  }
}

void testInvalidKernelMaskFallsBack() {
  relay::android::AndroidDamageTracker tracker(fallbackOptions());
  Frame ready(1080, 1920);
  ready.fill(0x22);
  std::vector<uint8_t> front(ready.pixels.size(), 0);
  std::vector<relay::DamageRect> rects;
  require(!tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects), "first frame is full");

  tracker.setKernelFunctionForTest([](const uint8_t* a, const uint8_t* b, uint64_t nbytes) -> uint64_t {
    if (nbytes == 224) return uint64_t(1) << 63;
    return relay::android::row_dirty_mask64_fallback(a, b, nbytes);
  });
  require(tracker.diffAndCopy(front, ready.pixels, ready.width, ready.height, rects),
          "an out-of-range mask on an unchanged frame must fall back to no damage");
  require(rects.empty(), "an out-of-range mask must not report a phantom rect, got %zu", rects.size());
  require(tracker.stats().last_dirty_mbs == 0, "an out-of-range mask must not report dirty macroblocks");
  requireSynced(front, ready.pixels, "out-of-range mask on an unchanged frame");

  tracker.setKernelFunctionForTest([](const uint8_t* a, const uint8_t* b, uint64_t nbytes) -> uint64_t {
    if (nbytes == 224) return ~uint64_t(0);
    return relay::android::row_dirty_mask64_fallback(a, b, nbytes);
  });
  Frame last = ready;
  last.set(1079, 1919, 0xEE);
  require(tracker.diffAndCopy(front, last.pixels, last.width, last.height, rects),
          "the last row must report partial damage through the fallback");
  require(rects.size() == 1 && equalRect(rects[0], 1072, 1904, 8, 16),
          "the fallback must report 1072,1904 8x16 for the last row, got %zu rects", rects.size());
  requireSynced(front, last.pixels, "out-of-range mask on the last row");
  requireRectsInside(rects, last.width, last.height, "out-of-range mask");
  ready = last;

  Frame middle = ready;
  middle.set(1031, 600, 0x11);
  require(tracker.diffAndCopy(front, middle.pixels, middle.width, middle.height, rects), "the middle row is partial");
  require(rects.size() == 1 && equalRect(rects[0], 1024, 592, 16, 16),
          "the fallback must report 1024,592 16x16, got %zu rects", rects.size());
  requireSynced(front, middle.pixels, "out-of-range mask on a middle row");
}

void testScreenshotDoesNotOverwriteTelemetry() {
  using namespace relay::android;
  const DamageStats entry = androidDamageTelemetry();
  require(entry.frames_total == 0, "the telemetry slot must start empty, got %llu",
          static_cast<unsigned long long>(entry.frames_total));

  {
    AndroidDamageTracker screenshot(fallbackOptions());
    require(!screenshot.telemetryEnabled(), "a one-shot source must not publish telemetry");
    Frame frame(720, 1280);
    frame.fill(0x90);
    std::vector<uint8_t> front(frame.pixels.size(), 0);
    std::vector<relay::DamageRect> rects;
    require(!screenshot.diffAndCopy(front, frame.pixels, frame.width, frame.height, rects), "screenshot first frame");
  }
  require(androidDamageTelemetry().frames_total == 0, "a one-shot source must not publish frames");

  AndroidDamageTracker live(fallbackOptions());
  live.enableTelemetry();
  require(live.telemetryEnabled(), "the live stream must opt in");
  Frame live_frame(720, 1280);
  live_frame.fill(0x10);
  std::vector<uint8_t> live_front(live_frame.pixels.size(), 0);
  std::vector<relay::DamageRect> live_rects;
  require(!live.diffAndCopy(live_front, live_frame.pixels, live_frame.width, live_frame.height, live_rects),
          "live first frame");
  live_frame.set(3, 3, 0x99);
  require(live.diffAndCopy(live_front, live_frame.pixels, live_frame.width, live_frame.height, live_rects),
          "live partial frame");
  const DamageStats published = androidDamageTelemetry();
  require(published.frames_total == 2, "the live stream must publish both frames, got %llu",
          static_cast<unsigned long long>(published.frames_total));
  require(published.frames_full == 1 && published.frames_partial == 1, "the published counters must match the stream");
  require(published.last_rects.size() == 1, "the published rects must come from the live stream");

  AndroidDamageTracker screenshot(fallbackOptions());
  Frame shot_frame(720, 1280);
  shot_frame.fill(0x90);
  std::vector<uint8_t> shot_front(shot_frame.pixels.size(), 0);
  std::vector<relay::DamageRect> shot_rects;
  for (int i = 0; i < 5; ++i)
    screenshot.diffAndCopy(shot_front, shot_frame.pixels, shot_frame.width, shot_frame.height, shot_rects);
  screenshot.reset();

  const DamageStats after = androidDamageTelemetry();
  require(after.frames_total == published.frames_total, "a screenshot source must not overwrite frames_total");
  require(after.frames_full == published.frames_full && after.frames_partial == published.frames_partial,
          "a screenshot source must not overwrite the frame counters");
  require(after.frames_since_dirty == published.frames_since_dirty,
          "a screenshot source must not overwrite the settled counter");
  require(after.last_dirty_mbs == published.last_dirty_mbs && after.total_mbs == published.total_mbs,
          "a screenshot source must not overwrite the macroblock counts");
  require(after.last_dirty_pct == published.last_dirty_pct, "a screenshot source must not overwrite the percentage");
  require(after.last_rects.size() == published.last_rects.size(), "a screenshot source must not overwrite the rects");
  require(after.kernel_mode == published.kernel_mode && after.kernel_sha256 == published.kernel_sha256,
          "a screenshot source must not overwrite the kernel identity");
}

#if !defined(_WIN32)
struct TempDir {
  std::string path;

  TempDir() {
    char name[] = "/tmp/relay-android-damage-XXXXXX";
    char* created = ::mkdtemp(name);
    require(created != nullptr, "mkdtemp failed");
    path = created;
    require(::chmod(path.c_str(), 0700) == 0, "chmod temp dir failed");
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
};

void writeFile(const std::string& path, const std::vector<uint8_t>& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  out.close();
  require(out.good(), "writing %s failed", path.c_str());
}

void testKernelSecurityFallbacks() {
  using namespace relay::android;
  TempDir dir;
  const std::vector<uint8_t> blob = {0x00, 0x00, 0x80, 0xD2, 0xC0, 0x03, 0x5F, 0xD6};  // mov x0,#0; ret
  const std::string good_path = dir.path + "/row_dirty_mask64.bin";
  writeFile(good_path, blob);
  const std::string digest = sha256Hex(blob.data(), blob.size());
  require(digest.size() == 64, "a written blob must hash to 64 hex characters");

  std::vector<KernelLoadOptions> rejected;
  KernelLoadOptions missing;
  missing.path = dir.path + "/absent.bin";
  missing.expected_sha256 = digest;
  missing.require_root_owned = false;
  missing.log_errors = false;
  rejected.push_back(missing);

  const std::string link_path = dir.path + "/link.bin";
  require(::symlink(good_path.c_str(), link_path.c_str()) == 0, "symlink creation failed");
  KernelLoadOptions link;
  link.path = link_path;
  link.expected_sha256 = digest;
  link.require_root_owned = false;
  link.log_errors = false;
  rejected.push_back(link);

  const std::string odd_path = dir.path + "/odd.bin";
  writeFile(odd_path, {0x01, 0x02, 0x03, 0x04, 0x05, 0x06});
  KernelLoadOptions odd;
  odd.path = odd_path;
  odd.expected_sha256 = std::string(64, 'a');
  odd.require_root_owned = false;
  odd.log_errors = false;
  rejected.push_back(odd);

  const std::string empty_path = dir.path + "/empty.bin";
  writeFile(empty_path, {});
  KernelLoadOptions empty;
  empty.path = empty_path;
  empty.expected_sha256 = sha256Hex(nullptr, 0);
  empty.require_root_owned = false;
  empty.log_errors = false;
  rejected.push_back(empty);

  KernelLoadOptions bad_digest;
  bad_digest.path = good_path;
  bad_digest.expected_sha256 = std::string(64, '0');
  bad_digest.require_root_owned = false;
  bad_digest.log_errors = false;
  rejected.push_back(bad_digest);

  KernelLoadOptions unpinned;
  unpinned.path = good_path;
  unpinned.expected_sha256.clear();
  unpinned.require_root_owned = false;
  unpinned.log_errors = false;
  rejected.push_back(unpinned);

  KernelLoadOptions disabled;
  disabled.path = good_path;
  disabled.expected_sha256 = digest;
  disabled.require_root_owned = false;
  disabled.enable_execution = false;
  disabled.log_errors = false;
  rejected.push_back(disabled);

  for (const KernelLoadOptions& options : rejected) {
    ZeroLangDirtyKernel kernel(options);
    require(!kernel.verified(), "%s must not verify a kernel", options.path.c_str());
    require(std::strcmp(kernel.mode(), "cpp-fallback") == 0, "%s must report cpp-fallback", options.path.c_str());
    require(!kernel.error().empty(), "%s must explain the fallback", options.path.c_str());
    require(kernel.kernelBytes() == 0 && kernel.kernelSha256().empty(), "%s must not report a kernel identity",
            options.path.c_str());
    const uint8_t a[16] = {0};
    const uint8_t b[16] = {1, 0};
    require(kernel.function()(a, b, 16) == 1, "%s must still diff through the fallback", options.path.c_str());
  }

  KernelLoadOptions accepted;
  accepted.path = good_path;
  accepted.expected_sha256 = digest;
  accepted.require_root_owned = false;
  accepted.enable_execution = false;
  accepted.log_errors = false;
  std::vector<uint8_t> loaded;
  std::string loaded_digest, error;
  require(loadRowDirtyMask64Blob(accepted, loaded, loaded_digest, error),
          "a pinned digest must accept the blob: %s", error.c_str());
  require(loaded == blob, "the loader must return the exact bytes it hashed");
  require(loaded_digest == digest, "the loader must return the blob digest");

  require(!loadRowDirtyMask64Blob(link, loaded, loaded_digest, error), "O_NOFOLLOW must reject a symlink");
  require(!loadRowDirtyMask64Blob(odd, loaded, loaded_digest, error), "a size that is not a multiple of 4 is rejected");
  require(!loadRowDirtyMask64Blob(empty, loaded, loaded_digest, error), "an empty blob is rejected");
  require(!loadRowDirtyMask64Blob(bad_digest, loaded, loaded_digest, error), "a wrong digest is rejected");
  require(!loadRowDirtyMask64Blob(unpinned, loaded, loaded_digest, error), "an unpinned blob is rejected");

#if defined(__linux__)
  if (::geteuid() != 0) {
    KernelLoadOptions owned = accepted;
    owned.require_root_owned = true;
    require(!loadRowDirtyMask64Blob(owned, loaded, loaded_digest, error),
            "a user-owned blob must be rejected when root ownership is required");
  }
#endif

  const std::string sidecar = good_path + ".sha256";
  writeFile(sidecar, std::vector<uint8_t>(digest.begin(), digest.end()));
  KernelLoadOptions sidecar_options = unpinned;
  sidecar_options.allow_sha256_sidecar = true;
  require(loadRowDirtyMask64Blob(sidecar_options, loaded, loaded_digest, error),
          "an opted-in sidecar digest must accept the blob: %s", error.c_str());
  require(loaded_digest == digest, "the sidecar path must report the blob digest");

  writeFile(sidecar, {'0', '0', '\n'});
  KernelLoadOptions bogus = sidecar_options;
  require(!loadRowDirtyMask64Blob(bogus, loaded, loaded_digest, error), "a bogus sidecar digest must be rejected");

  if (std::string(kPinnedRowDirtyMask64Sha256).empty()) {
    KernelLoadOptions production_options;
    production_options.log_errors = false;
    ZeroLangDirtyKernel production(production_options);
    require(!production.verified() && std::strcmp(production.mode(), "cpp-fallback") == 0,
            "the production kernel must fall back while the pinned digest is empty");
    require(!production.error().empty(), "the production fallback must explain itself");
  }
}

void testFifoPathDoesNotHang() {
  using namespace relay::android;
  TempDir dir;
  const std::string fifo_path = dir.path + "/row_dirty_mask64.bin";
  require(::mkfifo(fifo_path.c_str(), 0600) == 0, "mkfifo failed");
  KernelLoadOptions options;
  options.path = fifo_path;
  options.expected_sha256 = std::string(64, 'a');
  options.require_root_owned = false;
  options.log_errors = false;

  std::vector<uint8_t> bytes;
  std::string digest, error;
  const auto started = std::chrono::steady_clock::now();
  require(!loadRowDirtyMask64Blob(options, bytes, digest, error), "a FIFO at the kernel path must be rejected");
  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  require(elapsed_ms < 1000.0, "a FIFO must be rejected without blocking, took %.1f ms", elapsed_ms);
  require(error.find("regular file") != std::string::npos, "a FIFO must be rejected as non-regular, got %s",
          error.c_str());

  ZeroLangDirtyKernel kernel(options);
  require(!kernel.verified() && std::strcmp(kernel.mode(), "cpp-fallback") == 0, "a FIFO must fall back to cpp");
  const uint8_t first[16] = {0};
  const uint8_t second[16] = {1, 0};
  require(kernel.function()(first, second, 16) == 1, "the fallback must still diff after a FIFO path");

  const std::string blob_path = dir.path + "/blob.bin";
  writeFile(blob_path, {0x00, 0x00, 0x80, 0xD2});
  require(::mkfifo((blob_path + ".sha256").c_str(), 0600) == 0, "mkfifo sidecar failed");
  KernelLoadOptions sidecar = options;
  sidecar.path = blob_path;
  sidecar.expected_sha256.clear();
  sidecar.allow_sha256_sidecar = true;
  const auto sidecar_started = std::chrono::steady_clock::now();
  require(!loadRowDirtyMask64Blob(sidecar, bytes, digest, error), "a FIFO sidecar must be rejected");
  const double sidecar_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sidecar_started).count();
  require(sidecar_ms < 1000.0, "a FIFO sidecar must be rejected without blocking, took %.1f ms", sidecar_ms);
}

void testEmptyPinSkipsFilesystem() {
  using namespace relay::android;
  TempDir dir;
  const std::string fifo_path = dir.path + "/row_dirty_mask64.bin";
  require(::mkfifo(fifo_path.c_str(), 0600) == 0, "mkfifo failed");
  KernelLoadOptions options;
  options.path = fifo_path;
  options.expected_sha256.clear();
  options.require_root_owned = false;
  options.log_errors = false;

  std::vector<uint8_t> bytes;
  std::string digest, error;
  const auto started = std::chrono::steady_clock::now();
  require(!loadRowDirtyMask64Blob(options, bytes, digest, error), "an empty pin must fail closed");
  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
  require(elapsed_ms < 1000.0, "an empty pin must fail without blocking, took %.1f ms", elapsed_ms);
  require(error.find("pinned sha256") != std::string::npos, "an empty pin must be reported, got %s", error.c_str());
  require(error.find("open ") == std::string::npos, "an empty pin must fail before open(), got %s", error.c_str());

  const std::string blob_path = dir.path + "/blob.bin";
  writeFile(blob_path, {0x00, 0x00, 0x80, 0xD2});
  KernelLoadOptions regular = options;
  regular.path = blob_path;
  require(!loadRowDirtyMask64Blob(regular, bytes, digest, error), "a valid blob must be rejected without a pin");
  require(error.find("pinned sha256") != std::string::npos, "the rejection must name the pin, got %s", error.c_str());

  KernelLoadOptions invalid = options;
  invalid.expected_sha256 = "not-a-digest";
  require(!loadRowDirtyMask64Blob(invalid, bytes, digest, error), "a malformed pin must be rejected");
  require(error.find("invalid pinned sha256") != std::string::npos, "the rejection must name the bad pin, got %s",
          error.c_str());

  require(validSha256Hex(std::string(64, '0')), "64 lowercase hex digits are a valid digest");
  require(validSha256Hex("ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789"),
          "uppercase hex digits are a valid digest");
  require(!validSha256Hex(std::string(63, '0')), "63 digits are not a valid digest");
  require(!validSha256Hex(std::string(64, 'z')), "non-hex characters are not a valid digest");
  require(!validSha256Hex(std::string()), "an empty digest is not valid");
}
#endif

}  // namespace

int main() {
  testScreenshotDoesNotOverwriteTelemetry();
  testRowMaskReference();
  testSha256Vectors();
  testFirstFrameReportsFull();
  testIdenticalFramesSettle();
  testSinglePixelDamage();
  testWideFrameStrips();
  testVerticalCoalescing();
  testHalfFrameCap();
  testResetForcesFullFrame();
  testRandomDamageSoak();
  testInvalidKernelMaskFallsBack();
#if !defined(_WIN32)
  testKernelSecurityFallbacks();
  testFifoPathDoesNotHang();
  testEmptyPinSkipsFilesystem();
#else
  std::puts("android-damage-test: kernel loader tests skipped on this platform");
#endif
  std::printf("android-damage-test ok (%lu checks)\n", checks);
  return 0;
}
