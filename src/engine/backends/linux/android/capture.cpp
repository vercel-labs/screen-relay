#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "backends/linux/android/android.hpp"
#include "core/wait.hpp"
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#elif defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace relay::android {
namespace {

std::atomic<unsigned> configured_fps{0};

void swizzleRgbaToBgraScalar(const uint8_t* src, uint8_t* dst, size_t pixels) {
  for (size_t i = 0; i < pixels; ++i) {
    const uint8_t* s = src + i * 4;
    uint8_t* d = dst + i * 4;
    const uint8_t r = s[0], g = s[1], b = s[2], a = s[3];
    d[0] = b;
    d[1] = g;
    d[2] = r;
    d[3] = a;
  }
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("avx2")))
void swizzleRgbaToBgraAvx2(const uint8_t* src, uint8_t* dst, size_t pixels) {
  size_t i = 0;
  const __m256i shuf = _mm256_setr_epi8(
      2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
      2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
  for (; i + 8 <= pixels; i += 8) {
    const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i * 4));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i * 4), _mm256_shuffle_epi8(v, shuf));
  }
  swizzleRgbaToBgraScalar(src + i * 4, dst + i * 4, pixels - i);
}

bool cpuSupportsAvx2() {
  static const bool supported = [] {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return supported;
}
#endif

uint64_t nowMs() {
  using namespace std::chrono;
  return static_cast<uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

uint64_t sampleFrameHash(const uint8_t* px, int w, int h) {
  uint64_t hash = 14695981039346656037ULL;
  const size_t stride = static_cast<size_t>(w) * 4;
  constexpr int kLines = 32;
  const size_t words = stride / 8;
  for (int k = 0; k < kLines; ++k) {
    const int y = (k * h) / kLines;
    const uint8_t* row = px + static_cast<size_t>(y) * stride;
    for (size_t x = 0; x < words; x += 4) {
      uint64_t word = 0;
      std::memcpy(&word, row + x * 8, sizeof(word));
      hash ^= word;
      hash *= 1099511628211ULL;
    }
  }
  return hash;
}

bool waitForSwiftShaderStable(const uint8_t* px, int w, int h, uint64_t presented_ms,
                              const std::atomic<bool>& stop, int stop_fd) {
  const uint64_t start = nowMs();
  uint64_t prev_h = sampleFrameHash(px, w, h);
  int stable_polls = 0;
  while (!stop.load()) {
    pollfd pfd{stop_fd, POLLIN, 0};
    if (::poll(&pfd, 1, 4) > 0 || stop.load()) return false;
    const uint64_t cur_h = sampleFrameHash(px, w, h);
    const uint64_t now = nowMs();
    if (cur_h == prev_h) {
      ++stable_polls;
      if (stable_polls >= 2 && (now - presented_ms) >= 16) return true;
    } else {
      stable_polls = 0;
      prev_h = cur_h;
    }
    if (now - start >= 120) return false;
  }
  return false;
}

std::string configuredSock() {
  if (const char* env = std::getenv("RELAY_ANDROID_SOCK"); env && *env) return env;
  return "/tmp/ipc/hwcomposer.sock";
}

unsigned effectiveFps() {
  const unsigned fps = configured_fps.load();
  return (fps >= min_fps && fps <= max_fps) ? fps : 60u;
}

struct MappedBuf {
  const uint8_t* ptr = nullptr;
  size_t sz = 0;
  int fd = -1;

  MappedBuf(const uint8_t* p, size_t s, int f) : ptr(p), sz(s), fd(f) {}
  ~MappedBuf() {
    if (ptr) ::munmap(const_cast<uint8_t*>(ptr), sz);
    if (fd >= 0) ::close(fd);
  }
  MappedBuf(const MappedBuf&) = delete;
  MappedBuf& operator=(const MappedBuf&) = delete;
};

struct InodeKey {
  dev_t dev = 0;
  ino_t ino = 0;
  bool operator==(const InodeKey& other) const { return dev == other.dev && ino == other.ino; }
};

struct InodeKeyHash {
  size_t operator()(const InodeKey& key) const {
    return std::hash<uint64_t>{}(static_cast<uint64_t>(key.dev)) ^
           (std::hash<uint64_t>{}(static_cast<uint64_t>(key.ino)) << 1);
  }
};

class AndroidCaptureSource final : public CaptureSource {
 public:
  AndroidCaptureSource() {
    auto [w, h] = configuredSize();
    width_ = w;
    height_ = h;
    requireSurfaceSize(width_, height_);
    sock_path_ = configuredSock();
    const size_t bytes = static_cast<size_t>(width_) * static_cast<size_t>(height_) * 4;
    ready_buf_.resize(bytes, 0);
    front_buf_.resize(bytes, 0);
    settle_scratch_.resize(bytes, 0);

    if (!stop_wake_.valid()) throw std::runtime_error("eventfd creation failed");
    tfd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd_ < 0) throw std::runtime_error("timerfd_create failed");
    const long ns = 1000000000L / static_cast<long>(effectiveFps());
    itimerspec ts{};
    ts.it_value.tv_sec = ns / 1000000000L;
    ts.it_value.tv_nsec = ns % 1000000000L;
    ts.it_interval = ts.it_value;
    if (::timerfd_settime(tfd_, 0, &ts, nullptr) != 0) {
      ::close(tfd_);
      tfd_ = -1;
      throw std::runtime_error("timerfd_settime failed");
    }

    try {
      worker_ = std::thread([this] { runSocket(); });
    } catch (...) {
      ::close(tfd_);
      tfd_ = -1;
      throw;
    }
  }

  ~AndroidCaptureSource() override {
    stop_.store(true);
    stop_wake_.signal();
    frame_cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mtx_);
    cur_buf_.reset();
    cache_.clear();
    if (tfd_ >= 0) ::close(tfd_);
  }

  WaitHandle fd() const override { return tfd_; }
  std::pair<int, int> dimensions() const override { return {width_, height_}; }
  PixelFormat pixelFormat() const override { return PixelFormat::BGRA; }

  bool drainDamage() override {
    uint64_t ticks = 0;
    while (::read(tfd_, &ticks, sizeof(ticks)) > 0) {}
    std::lock_guard<std::mutex> lock(mtx_);
    if (frame_dirty_) {
      frame_dirty_ = false;
      return true;
    }
    if (pending_settle_ && cur_buf_ && (!has_frame_ || nowMs() - last_present_ms_ >= 35)) {
      return true;
    }
    return false;
  }

  FrameView capture() override {
    const size_t total = static_cast<size_t>(width_) * static_cast<size_t>(height_);
    std::unique_lock<std::mutex> lock(mtx_);
    if (!has_frame_ && !cur_buf_ && !initial_wait_done_) {
      frame_cv_.wait_for(lock, std::chrono::milliseconds(1500),
                         [this] { return stop_.load() || has_frame_ || cur_buf_ != nullptr; });
      initial_wait_done_ = true;
    }
    if (pending_settle_ && cur_buf_ && (!has_frame_ || nowMs() - last_present_ms_ >= 35)) {
      auto settle_buf = cur_buf_;
      const uint64_t settle_seq = cur_seq_;
      const uint64_t settle_present_ms = last_present_ms_;
      lock.unlock();
      const bool settled = waitForSwiftShaderStable(
          settle_buf->ptr, width_, height_, settle_present_ms, stop_, stop_wake_.handle());
      swizzleRgbaToBgra(settle_buf->ptr, settle_scratch_.data(), total);
      lock.lock();
      if (!stop_.load() && settle_seq > published_seq_) {
        ready_buf_.swap(settle_scratch_);
        has_frame_ = true;
        if (settled) {
          published_seq_ = settle_seq;
          if (cur_seq_ == settle_seq) {
            pending_settle_ = false;
          }
        }
      }
    }
    frame_dirty_ = false;
    std::memcpy(front_buf_.data(), ready_buf_.data(), front_buf_.size());
    return FrameView{front_buf_.data(), width_ * 4, width_, height_, PixelFormat::BGRA};
  }

 private:
  void waitRetry(int ms) {
    if (stop_.load()) return;
    pollfd pfd{stop_wake_.handle(), POLLIN, 0};
    (void)::poll(&pfd, 1, ms);
  }

  int connectSocket() {
    sockaddr_un sa{};
    if (sock_path_.empty() || sock_path_.size() >= sizeof(sa.sun_path)) return -1;

    std::string base_name;
    const int dir_fd = openSecureParentDir(sock_path_, base_name);
    if (dir_fd < 0) return -1;

    struct stat sock_st {};
    const uid_t euid = ::geteuid();
    const bool valid_sock = ::fstatat(dir_fd, base_name.c_str(), &sock_st, AT_SYMLINK_NOFOLLOW) == 0 &&
                            S_ISSOCK(sock_st.st_mode) && sock_st.st_uid == euid;
    if (!valid_sock) {
      ::close(dir_fd);
      return -1;
    }

    const int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0) {
      ::close(dir_fd);
      return -1;
    }

    sa.sun_family = AF_UNIX;
    std::memcpy(sa.sun_path, sock_path_.c_str(), sock_path_.size() + 1);
    const int connect_rc = ::connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    const int connect_err = errno;
    ::close(dir_fd);
    if (connect_rc < 0) {
      if (connect_err != EINPROGRESS) {
        ::close(s);
        return -1;
      }
      pollfd pfds[2] = {{s, POLLOUT, 0}, {stop_wake_.handle(), POLLIN, 0}};
      int pr = 0;
      do {
        pr = ::poll(pfds, 2, 1000);
      } while (pr < 0 && errno == EINTR && !stop_.load());
      if (pr <= 0 || stop_.load() || (pfds[1].revents & POLLIN) || !(pfds[0].revents & POLLOUT)) {
        ::close(s);
        return -1;
      }
      int so_err = 0;
      socklen_t err_len = sizeof(so_err);
      if (::getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &err_len) != 0 || so_err != 0) {
        ::close(s);
        return -1;
      }
    }

    ucred cred{};
    socklen_t cred_len = sizeof(cred);
    if (::getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred_len != sizeof(cred) || cred.uid != euid) {
      ::close(s);
      return -1;
    }
    return s;
  }

  bool sendAck(int s) {
    const char ack = 1;
    for (;;) {
      const ssize_t sent = ::send(s, &ack, 1, MSG_NOSIGNAL);
      if (sent == 1) return true;
      if (sent < 0 && errno == EINTR) continue;
      if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        pollfd pfds[2] = {{s, POLLOUT, 0}, {stop_wake_.handle(), POLLIN, 0}};
        const int pr = ::poll(pfds, 2, 100);
        if (pr <= 0 || stop_.load() || (pfds[1].revents & POLLIN) || !(pfds[0].revents & POLLOUT)) return false;
        continue;
      }
      return false;
    }
  }

  void runSocket() {
    const size_t total = static_cast<size_t>(width_) * static_cast<size_t>(height_);
    const size_t raw_sz = total * 4;
    std::vector<uint8_t> scratch(raw_sz);

    while (!stop_.load()) {
      const int s = connectSocket();
      if (s < 0) {
        waitRetry(100);
        continue;
      }

      while (!stop_.load()) {
        pollfd pfds[2] = {{s, POLLIN, 0}, {stop_wake_.handle(), POLLIN, 0}};
        const int pr = ::poll(pfds, 2, -1);
        if (pr < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (stop_.load() || (pfds[1].revents & POLLIN)) break;
        if (pfds[0].revents & (POLLERR | POLLNVAL)) break;
        if (!(pfds[0].revents & (POLLIN | POLLHUP))) continue;

        char data[256];
        alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 8)];
        iovec iov{data, sizeof(data)};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        const ssize_t n = ::recvmsg(s, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
          if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
          break;
        }
        if (n == 0) break;

        int fd = -1;
        for (cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
          if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
          if (cm->cmsg_len < CMSG_LEN(sizeof(int))) continue;
          const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
          const unsigned char* ptr = CMSG_DATA(cm);
          for (size_t i = 0; i < count; ++i) {
            int received = -1;
            std::memcpy(&received, ptr + i * sizeof(int), sizeof(int));
            if (received < 0) continue;
            if (fd < 0) fd = received;
            else ::close(received);
          }
        }
        if ((msg.msg_flags & MSG_CTRUNC) && fd >= 0) {
          ::close(fd);
          fd = -1;
        }

        if (fd >= 0) {
          struct stat st {};
          if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
              static_cast<uint64_t>(st.st_size) >= raw_sz &&
              static_cast<uint64_t>(st.st_size) <= std::numeric_limits<size_t>::max()) {
            const InodeKey key{st.st_dev, st.st_ino};
            std::shared_ptr<MappedBuf> buf;
            std::shared_ptr<MappedBuf> prev_to_copy;
            std::shared_ptr<MappedBuf> same_to_copy;
            uint64_t prev_present_ms = 0;
            uint64_t same_present_ms = 0;
            uint64_t copy_seq = 0;
            {
              std::lock_guard<std::mutex> lock(mtx_);
              auto it = cache_.find(key);
              if (it != cache_.end()) {
                buf = it->second;
                ::close(fd);
              } else {
                if (cache_.size() >= 6) {
                  cache_.clear();
                  cur_buf_.reset();
                }
                void* mapped = ::mmap(nullptr, raw_sz, PROT_READ, MAP_SHARED, fd, 0);
                if (mapped != MAP_FAILED) {
                  buf = std::make_shared<MappedBuf>(static_cast<const uint8_t*>(mapped), raw_sz, fd);
                  cache_[key] = buf;
                } else {
                  ::close(fd);
                }
              }
              if (buf) {
                const uint64_t seq = ++present_seq_;
                if (cur_buf_ && cur_buf_->ptr != buf->ptr) {
                  prev_to_copy = cur_buf_;
                  prev_present_ms = last_present_ms_;
                  copy_seq = cur_seq_;
                  cur_buf_ = buf;
                  cur_seq_ = seq;
                  last_present_ms_ = nowMs();
                  pending_settle_ = true;
                } else if (cur_buf_ && cur_buf_->ptr == buf->ptr) {
                  same_to_copy = buf;
                  same_present_ms = nowMs();
                  copy_seq = seq;
                  cur_seq_ = seq;
                  last_present_ms_ = same_present_ms;
                  pending_settle_ = false;
                } else {
                  cur_buf_ = buf;
                  cur_seq_ = seq;
                  last_present_ms_ = nowMs();
                  pending_settle_ = true;
                  frame_cv_.notify_all();
                }
              }
            }
            if (prev_to_copy) {
              (void)waitForSwiftShaderStable(
                  prev_to_copy->ptr, width_, height_, prev_present_ms, stop_, stop_wake_.handle());
              swizzleRgbaToBgra(prev_to_copy->ptr, scratch.data(), total);
              std::lock_guard<std::mutex> lock(mtx_);
              if (copy_seq > published_seq_) {
                ready_buf_.swap(scratch);
                published_seq_ = copy_seq;
                has_frame_ = true;
                frame_dirty_ = true;
                frame_cv_.notify_all();
              }
            } else if (same_to_copy) {
              (void)waitForSwiftShaderStable(
                  same_to_copy->ptr, width_, height_, same_present_ms, stop_, stop_wake_.handle());
              swizzleRgbaToBgra(same_to_copy->ptr, scratch.data(), total);
              std::lock_guard<std::mutex> lock(mtx_);
              if (copy_seq > published_seq_) {
                ready_buf_.swap(scratch);
                published_seq_ = copy_seq;
                has_frame_ = true;
                frame_dirty_ = true;
                frame_cv_.notify_all();
              }
            }
          } else {
            ::close(fd);
          }
        }
        if (!sendAck(s)) break;
      }
      ::close(s);
      waitRetry(100);
    }
  }

  int width_ = 720, height_ = 1520;
  int tfd_ = -1;
  Wake stop_wake_;
  std::atomic<bool> stop_{false};
  std::string sock_path_;
  std::mutex mtx_;
  std::condition_variable frame_cv_;
  std::unordered_map<InodeKey, std::shared_ptr<MappedBuf>, InodeKeyHash> cache_;
  std::shared_ptr<MappedBuf> cur_buf_;
  uint64_t present_seq_ = 0;
  uint64_t cur_seq_ = 0;
  uint64_t published_seq_ = 0;
  uint64_t last_present_ms_ = 0;
  bool pending_settle_ = false;
  bool has_frame_ = false;
  bool initial_wait_done_ = false;
  bool frame_dirty_ = false;
  std::vector<uint8_t> ready_buf_;
  std::vector<uint8_t> front_buf_;
  std::vector<uint8_t> settle_scratch_;
  std::thread worker_;
};

}  // namespace

void swizzleRgbaToBgra(const uint8_t* src, uint8_t* dst, size_t pixels) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  if (cpuSupportsAvx2()) {
    swizzleRgbaToBgraAvx2(src, dst, pixels);
    return;
  }
  swizzleRgbaToBgraScalar(src, dst, pixels);
#elif defined(__ARM_NEON)
  static constexpr uint8_t kIdx[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
  const uint8x16_t idx = vld1q_u8(kIdx);
  size_t i = 0;
  for (; i + 4 <= pixels; i += 4) {
    const uint8x16_t v = vld1q_u8(src + i * 4);
    vst1q_u8(dst + i * 4, vqtbl1q_u8(v, idx));
  }
  swizzleRgbaToBgraScalar(src + i * 4, dst + i * 4, pixels - i);
#else
  swizzleRgbaToBgraScalar(src, dst, pixels);
#endif
}

bool initializeNativeBackend(const NativeOptions& options) {
  configured_fps.store((options.fps >= min_fps && options.fps <= max_fps) ? options.fps : 60u);
  return true;
}

std::unique_ptr<CaptureSource> makeCaptureSource() {
  return std::make_unique<AndroidCaptureSource>();
}

}  // namespace relay::android
