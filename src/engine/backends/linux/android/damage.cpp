#include "backends/linux/android/damage.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

namespace relay::android {
namespace {

constexpr uint32_t kSha256Round[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t rotateRight(uint32_t value, int bits) {
  return (value >> bits) | (value << (32 - bits));
}

void sha256Block(uint32_t state[8], const uint8_t block[64]) {
  uint32_t word[64];
  for (int i = 0; i < 16; ++i)
    word[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
              (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
  for (int i = 16; i < 64; ++i) {
    const uint32_t s0 = rotateRight(word[i - 15], 7) ^ rotateRight(word[i - 15], 18) ^ (word[i - 15] >> 3);
    const uint32_t s1 = rotateRight(word[i - 2], 17) ^ rotateRight(word[i - 2], 19) ^ (word[i - 2] >> 10);
    word[i] = word[i - 16] + s0 + word[i - 7] + s1;
  }
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
  for (int i = 0; i < 64; ++i) {
    const uint32_t s1 = rotateRight(e, 6) ^ rotateRight(e, 11) ^ rotateRight(e, 25);
    const uint32_t choose = (e & f) ^ (~e & g);
    const uint32_t temp1 = h + s1 + choose + kSha256Round[i] + word[i];
    const uint32_t s0 = rotateRight(a, 2) ^ rotateRight(a, 13) ^ rotateRight(a, 22);
    const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t temp2 = s0 + majority;
    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

std::string hexDigest(const uint8_t digest[32]) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string text(64, '0');
  for (size_t i = 0; i < 32; ++i) {
    text[i * 2] = kHex[digest[i] >> 4];
    text[i * 2 + 1] = kHex[digest[i] & 0x0f];
  }
  return text;
}

inline unsigned char lowerHexDigit(unsigned char value) {
  return value >= 'A' && value <= 'F' ? static_cast<unsigned char>(value + 32) : value;
}

bool hexDigitsEqual(const std::string& actual, const std::string& expected) {
  if (actual.size() != 64 || expected.size() != 64) return false;
  unsigned diff = 0;
  for (size_t i = 0; i < 64; ++i)
    diff |= unsigned(lowerHexDigit(static_cast<unsigned char>(actual[i])) ^
                     lowerHexDigit(static_cast<unsigned char>(expected[i])));
  return diff == 0;
}

std::string trimmed(const std::vector<uint8_t>& bytes) {
  size_t begin = 0, end = bytes.size();
  while (begin < end && (bytes[begin] == ' ' || bytes[begin] == '\n' || bytes[begin] == '\r' || bytes[begin] == '\t'))
    ++begin;
  while (end > begin &&
         (bytes[end - 1] == ' ' || bytes[end - 1] == '\n' || bytes[end - 1] == '\r' || bytes[end - 1] == '\t'))
    --end;
  return std::string(bytes.begin() + static_cast<std::ptrdiff_t>(begin),
                     bytes.begin() + static_cast<std::ptrdiff_t>(end));
}

std::mutex& telemetryMutex() {
  static std::mutex mutex;
  return mutex;
}

DamageStats& telemetrySlot() {
  static DamageStats stats;
  return stats;
}

}  // namespace

std::string sha256Hex(const uint8_t* data, size_t size) {
  uint32_t state[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                       0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  size_t offset = 0;
  for (; offset + 64 <= size; offset += 64) sha256Block(state, data + offset);
  uint8_t tail[128] = {0};
  const size_t rest = size - offset;
  if (rest > 0) std::memcpy(tail, data + offset, rest);
  tail[rest] = 0x80;
  const size_t tail_blocks = rest + 9 <= 64 ? 64 : 128;
  const uint64_t bits = uint64_t(size) * 8;
  for (int i = 0; i < 8; ++i)
    tail[tail_blocks - 1 - size_t(i)] = static_cast<uint8_t>((bits >> (i * 8)) & 0xffu);
  sha256Block(state, tail);
  if (tail_blocks == 128) sha256Block(state, tail + 64);
  uint8_t digest[32];
  for (int i = 0; i < 8; ++i) {
    digest[size_t(i) * 4] = static_cast<uint8_t>(state[i] >> 24);
    digest[size_t(i) * 4 + 1] = static_cast<uint8_t>(state[i] >> 16);
    digest[size_t(i) * 4 + 2] = static_cast<uint8_t>(state[i] >> 8);
    digest[size_t(i) * 4 + 3] = static_cast<uint8_t>(state[i]);
  }
  return hexDigest(digest);
}

uint64_t row_dirty_mask64_fallback(const uint8_t* a, const uint8_t* b, uint64_t nbytes) {
  if (a == nullptr || b == nullptr) return 0;
  const uint64_t limit = nbytes & ~uint64_t(15);
  uint64_t mask = 0;
#ifdef __aarch64__
  for (uint64_t block = 0; block < limit; block += 64) {
    const uint64_t end = std::min<uint64_t>(block + 64, limit);
    uint8_t accumulator = 0;
    for (uint64_t i = block; i < end; i += 16)
      accumulator |= vmaxvq_u8(veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
    if (accumulator) mask |= uint64_t(1) << (block >> 6);
  }
#else
  for (uint64_t block = 0; block < limit; block += 64) {
    const uint64_t end = std::min<uint64_t>(block + 64, limit);
    if (std::memcmp(a + block, b + block, static_cast<size_t>(end - block)) != 0)
      mask |= uint64_t(1) << (block >> 6);
  }
#endif
  return mask;
}

bool validSha256Hex(const std::string& text) {
  if (text.size() != 64) return false;
  for (const char digit : text) {
    const bool hex = (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f') || (digit >= 'A' && digit <= 'F');
    if (!hex) return false;
  }
  return true;
}

#if defined(__APPLE__) || defined(__linux__)
namespace {

bool readHardenedFile(const std::string& path, bool require_root_owned, uint64_t max_bytes, bool multiple_of_four,
                      std::vector<uint8_t>& out, std::string& error) {
  out.clear();
  if (path.empty()) {
    error = "empty path";
    return false;
  }
#if !defined(__linux__)
  (void)require_root_owned;
#endif
  const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    error = "open " + path + " failed: " + std::strerror(errno);
    return false;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    error = "fstat " + path + " failed: " + std::strerror(errno);
    ::close(fd);
    return false;
  }
  const uint64_t size = static_cast<uint64_t>(st.st_size);
  if (!S_ISREG(st.st_mode)) {
    error = path + " is not a regular file";
  } else if (size == 0 || size > max_bytes) {
    error = path + " size is outside 1.." + std::to_string(max_bytes);
  } else if (multiple_of_four && size % 4 != 0) {
    error = path + " size is not a multiple of 4";
#if defined(__linux__)
  } else if (require_root_owned && st.st_uid != 0) {
    error = path + " is not owned by root";
  } else if (require_root_owned && (st.st_mode & 0022) != 0) {
    error = path + " is group or world writable";
#endif
  }
  if (!error.empty()) {
    ::close(fd);
    return false;
  }
  out.resize(static_cast<size_t>(size));
  size_t done = 0;
  while (done < out.size()) {
    const ssize_t read_size = ::read(fd, out.data() + done, out.size() - done);
    if (read_size > 0) {
      done += static_cast<size_t>(read_size);
      continue;
    }
    if (read_size < 0 && errno == EINTR) continue;
    error = read_size == 0 ? path + " shrank while reading" : path + " read failed: " + std::strerror(errno);
    break;
  }
  ::close(fd);
  if (!error.empty()) {
    out.clear();
    return false;
  }
  return true;
}

}  // namespace

bool loadRowDirtyMask64Blob(const KernelLoadOptions& options, std::vector<uint8_t>& bytes, std::string& sha_hex,
                            std::string& error) {
  bytes.clear();
  sha_hex.clear();
  error.clear();
  if (!options.expected_sha256.empty() && !validSha256Hex(options.expected_sha256)) {
    error = "invalid pinned sha256 for " + options.path;
    return false;
  }
  if (options.expected_sha256.empty() && !options.allow_sha256_sidecar) {
    error = "no pinned sha256 for " + options.path;
    return false;
  }
  if (!readHardenedFile(options.path, options.require_root_owned, kRowDirtyMask64MaxBytes, true, bytes, error))
    return false;
  sha_hex = sha256Hex(bytes.data(), bytes.size());
  std::string expected = options.expected_sha256;
  if (expected.empty()) {
    std::vector<uint8_t> sidecar;
    std::string sidecar_error;
    if (!readHardenedFile(options.path + ".sha256", options.require_root_owned, 128, false, sidecar, sidecar_error)) {
      error = sidecar_error;
      bytes.clear();
      return false;
    }
    expected = trimmed(sidecar);
    if (!validSha256Hex(expected)) {
      error = "invalid sha256 sidecar for " + options.path;
      bytes.clear();
      return false;
    }
  }
  if (!hexDigitsEqual(sha_hex, expected)) {
    error = "digest mismatch for " + options.path;
    bytes.clear();
    return false;
  }
  return true;
}
#else
bool loadRowDirtyMask64Blob(const KernelLoadOptions& options, std::vector<uint8_t>& bytes, std::string& sha_hex,
                            std::string& error) {
  bytes.clear();
  sha_hex.clear();
  error = "kernel loading is unsupported on this platform: " + options.path;
  return false;
}
#endif

namespace {

constexpr uint64_t kRowChunkBytes = 4096;
constexpr size_t kMaxDamageRects = 64;

int64_t elapsedNs(std::chrono::steady_clock::time_point started) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count();
}

void publishTelemetry(const DamageStats& stats) {
  std::lock_guard<std::mutex> lock(telemetryMutex());
  telemetrySlot() = stats;
}

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
bool mapExecutable(const std::vector<uint8_t>& blob, RowDirtyMask64Fn& function, void*& mapping, size_t& mapping_bytes,
                   std::string& error) {
  const long page = ::sysconf(_SC_PAGESIZE);
  if (page <= 0) {
    error = "page size unavailable";
    return false;
  }
  const size_t size = static_cast<size_t>(page);
  if (blob.size() > size) {
    error = "kernel exceeds one page";
    return false;
  }
#if defined(__APPLE__)
  void* memory = ::mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
#else
  void* memory = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
  if (memory == MAP_FAILED) {
    error = std::string("mmap failed: ") + std::strerror(errno);
    return false;
  }
#if defined(__APPLE__)
  ::pthread_jit_write_protect_np(0);
#endif
  std::memcpy(memory, blob.data(), blob.size());
#if defined(__APPLE__)
  ::pthread_jit_write_protect_np(1);
  ::sys_icache_invalidate(memory, blob.size());
#else
  if (::mprotect(memory, size, PROT_READ | PROT_EXEC) != 0) {
    error = std::string("mprotect failed: ") + std::strerror(errno);
    ::munmap(memory, size);
    return false;
  }
  __builtin___clear_cache(static_cast<char*>(memory), static_cast<char*>(memory) + blob.size());
#endif
  RowDirtyMask64Fn loaded = nullptr;
  static_assert(sizeof(loaded) == sizeof(memory), "function pointers must match a data pointer");
  std::memcpy(&loaded, &memory, sizeof(loaded));
  function = loaded;
  mapping = memory;
  mapping_bytes = size;
  return true;
}
#endif

}  // namespace

ZeroLangDirtyKernel::ZeroLangDirtyKernel(KernelLoadOptions options) {
  std::vector<uint8_t> blob;
  std::string digest;
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
  if (!options.enable_execution) {
    error_ = "kernel execution disabled for " + options.path;
  } else if (loadRowDirtyMask64Blob(options, blob, digest, error_)) {
    if (mapExecutable(blob, function_, mapping_, mapping_bytes_, error_)) {
      kernel_bytes_ = blob.size();
      kernel_sha256_ = digest;
      error_.clear();
    }
  }
#else
  (void)options;
  error_ = "zerolang kernels run only on arm64";
#endif
  if (!verified() && options.log_errors && !error_.empty())
    std::fprintf(stderr, "android damage: %s; using cpp fallback\n", error_.c_str());
}

ZeroLangDirtyKernel::~ZeroLangDirtyKernel() {
#if defined(__APPLE__) || defined(__linux__)
  if (mapping_ != nullptr) ::munmap(mapping_, mapping_bytes_);
#endif
}

AndroidDamageTracker::AndroidDamageTracker(KernelLoadOptions options) : kernel_(std::move(options)) {
  stats_.kernel_mode = kernel_.mode();
  stats_.kernel_bytes = kernel_.kernelBytes();
  stats_.kernel_sha256 = kernel_.kernelSha256();
}

void AndroidDamageTracker::publish() {
  if (!publish_telemetry_) return;
  publishTelemetry(stats_);
}

void AndroidDamageTracker::enableTelemetry() {
  publish_telemetry_ = true;
  publish();
}

void AndroidDamageTracker::reset() {
  synced_ = false;
  synced_bytes_ = 0;
  columns_ = 0;
  bands_ = 0;
  band_dirty_.clear();
  stats_.frames_since_dirty = 0;
  stats_.last_rects.clear();
  publish();
}

bool AndroidDamageTracker::diffAndCopy(std::vector<uint8_t>& front_buf, const std::vector<uint8_t>& ready_buf,
                                       int width, int height, std::vector<DamageRect>& out_rects) {
  const auto started = std::chrono::steady_clock::now();
  out_rects.clear();
  const size_t row_bytes = width > 0 ? static_cast<size_t>(width) * 4 : 0;
  const size_t needed = height > 0 ? row_bytes * static_cast<size_t>(height) : 0;
  const int columns = width > 0 ? (width + 15) / 16 : 0;
  const int bands = height > 0 ? (height + 15) / 16 : 0;
  const int total_mbs = columns * bands;

  if (!synced_ || needed == 0 || synced_bytes_ != needed || front_buf.size() != needed || ready_buf.size() < needed) {
    if (needed > 0 && ready_buf.size() >= needed) {
      if (front_buf.size() != needed)
        front_buf.assign(ready_buf.begin(), ready_buf.begin() + static_cast<std::ptrdiff_t>(needed));
      else
        std::memcpy(front_buf.data(), ready_buf.data(), needed);
      synced_ = true;
      synced_bytes_ = needed;
    } else {
      synced_ = false;
      synced_bytes_ = 0;
    }
    columns_ = 0;
    bands_ = 0;
    band_dirty_.clear();
    ++stats_.frames_total;
    ++stats_.frames_full;
    stats_.frames_since_dirty = 0;
    stats_.total_mbs = total_mbs;
    stats_.last_dirty_mbs = total_mbs;
    stats_.last_dirty_pct = 100.0;
    stats_.last_rects.assign(1, DamageRect{0, 0, width, height});
    stats_.last_diff_ns = elapsedNs(started);
    publish();
    return false;
  }

  if (columns_ != columns || bands_ != bands) {
    columns_ = columns;
    bands_ = bands;
    band_dirty_.assign(static_cast<size_t>(columns) * static_cast<size_t>(bands), 0);
  } else {
    std::fill(band_dirty_.begin(), band_dirty_.end(), uint8_t(0));
  }

  const RowDirtyMask64Fn kernel = kernel_override_ ? kernel_override_ : kernel_.function();
  for (int y = 0; y < height; ++y) {
    uint8_t* front_row = front_buf.data() + static_cast<size_t>(y) * row_bytes;
    const uint8_t* ready_row = ready_buf.data() + static_cast<size_t>(y) * row_bytes;
    uint8_t* band = band_dirty_.data() + static_cast<size_t>(y / 16) * static_cast<size_t>(columns);
    const uint64_t limit = static_cast<uint64_t>(row_bytes) & ~uint64_t(15);
    for (uint64_t chunk = 0; chunk < limit; chunk += kRowChunkBytes) {
      const uint64_t span = std::min<uint64_t>(kRowChunkBytes, limit - chunk);
      const uint64_t valid_blocks = ((span & ~uint64_t(15)) + 63) / 64;
      const uint64_t valid_mask = valid_blocks >= 64 ? ~uint64_t(0) : ((uint64_t(1) << valid_blocks) - 1);
      uint64_t bits = kernel(ready_row + chunk, front_row + chunk, span);
      if ((bits & ~valid_mask) != 0)
        bits = row_dirty_mask64_fallback(ready_row + chunk, front_row + chunk, span) & valid_mask;
      if (bits == 0) continue;
      for (uint64_t bit = 0; bit < 64; ++bit) {
        if ((bits & (uint64_t(1) << bit)) == 0) continue;
        const uint64_t begin = chunk + bit * 64;
        if (begin >= limit) break;
        const uint64_t end = std::min<uint64_t>(begin + 64, limit);
        std::memcpy(front_row + begin, ready_row + begin, static_cast<size_t>(end - begin));
        const uint64_t column = begin >> 6;
        if (column < static_cast<uint64_t>(columns)) band[column] = 1;
      }
    }
    const size_t tail = row_bytes - static_cast<size_t>(limit);
    if (tail != 0 && std::memcmp(front_row + limit, ready_row + limit, tail) != 0) {
      std::memcpy(front_row + limit, ready_row + limit, tail);
      const size_t column = static_cast<size_t>(limit >> 6);
      if (column < static_cast<size_t>(columns)) band[column] = 1;
    }
  }

  const int dirty_mbs =
      static_cast<int>(std::count(band_dirty_.begin(), band_dirty_.end(), uint8_t(1)));
  ++stats_.frames_total;
  stats_.total_mbs = total_mbs;
  stats_.last_dirty_mbs = dirty_mbs;
  stats_.last_dirty_pct = total_mbs > 0 ? 100.0 * static_cast<double>(dirty_mbs) / static_cast<double>(total_mbs) : 0.0;
  stats_.last_diff_ns = elapsedNs(started);

  if (dirty_mbs == 0) {
    ++stats_.frames_since_dirty;
    stats_.last_rects.clear();
    publish();
    return true;
  }

  if (dirty_mbs * 2 > total_mbs) {
    ++stats_.frames_full;
    stats_.frames_since_dirty = 0;
    stats_.last_rects.assign(1, DamageRect{0, 0, width, height});
    publish();
    return false;
  }

  std::vector<DamageRect> rects;
  rects.reserve(kMaxDamageRects + 1);
  std::vector<size_t> prev_band, band_rects;
  prev_band.reserve(static_cast<size_t>(columns));
  band_rects.reserve(static_cast<size_t>(columns));
  bool overflow = false;
  for (int band = 0; band < bands && !overflow; ++band) {
    const uint8_t* row = band_dirty_.data() + static_cast<size_t>(band) * static_cast<size_t>(columns);
    band_rects.clear();
    int column = 0;
    while (column < columns) {
      if (row[column] == 0) {
        ++column;
        continue;
      }
      int end = column;
      while (end < columns && row[end] != 0) ++end;
      const int x = column * 16;
      const int y = band * 16;
      const int rect_width = std::min(end * 16, width) - x;
      const int rect_height = std::min(band * 16 + 16, height) - y;
      column = end;
      if (rect_width <= 0 || rect_height <= 0) continue;
      size_t index = 0;
      bool matched = false;
      for (const size_t candidate_index : prev_band) {
        DamageRect& candidate = rects[candidate_index];
        if (candidate.x == x && candidate.width == rect_width && candidate.y + candidate.height == y) {
          candidate.height += rect_height;
          index = candidate_index;
          matched = true;
          break;
        }
      }
      if (!matched) {
        rects.push_back(DamageRect{x, y, rect_width, rect_height});
        index = rects.size() - 1;
        if (rects.size() > kMaxDamageRects) {
          overflow = true;
          break;
        }
      }
      band_rects.push_back(index);
    }
    prev_band.swap(band_rects);
  }

  if (overflow || rects.empty()) {
    ++stats_.frames_full;
    stats_.frames_since_dirty = 0;
    stats_.last_rects.assign(1, DamageRect{0, 0, width, height});
    publish();
    return false;
  }

  ++stats_.frames_partial;
  stats_.frames_since_dirty = 0;
  stats_.last_rects = rects;
  out_rects = std::move(rects);
  publish();
  return true;
}

DamageStats androidDamageTelemetry() {
  std::lock_guard<std::mutex> lock(telemetryMutex());
  return telemetrySlot();
}

}  // namespace relay::android
