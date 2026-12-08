#include "backends/linux/android/android.hpp"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace relay::android {
namespace {

std::string configuredFifoPath() {
  if (const char* env = std::getenv("RELAY_ANDROID_INPUT_FIFO"); env && *env) return env;
  return "/tmp/ipc/input.fifo";
}

class AndroidInputBackend final : public InputBackend {
 public:
  AndroidInputBackend() {
    auto [w, h] = configuredSize();
    width_ = static_cast<uint16_t>(w);
    height_ = static_cast<uint16_t>(h);
    x_ = w / 2;
    y_ = h / 2;
    fifo_path_ = configuredFifoPath();
  }

  ~AndroidInputBackend() override {
    if (fifo_fd_ >= 0) ::close(fifo_fd_);
  }

  std::optional<NativeKey> nativeKey(uint16_t usage) const override {
    return hidToAndroidKey(usage);
  }

  void pressKey(NativeKey key) override {
    std::lock_guard<std::mutex> lock(mtx_);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "K %u 1\n", key);
    sendLineLocked(buf);
  }

  void releaseKey(NativeKey key) override {
    std::lock_guard<std::mutex> lock(mtx_);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "K %u 0\n", key);
    sendLineLocked(buf);
  }

  bool typeText(uint32_t codepoint) override {
    if (codepoint == '\n') {
      std::lock_guard<std::mutex> lock(mtx_);
      sendLineLocked("K 66 1\nK 66 0\n");
      return true;
    }
    if (codepoint == '\t') {
      std::lock_guard<std::mutex> lock(mtx_);
      sendLineLocked("K 61 1\nK 61 0\n");
      return true;
    }
    if (codepoint < 0x20 || codepoint > 0x7E) return false;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "T %u\n", codepoint);
    std::lock_guard<std::mutex> lock(mtx_);
    sendLineLocked(buf);
    return true;
  }

  void pressButton(unsigned button) override {
    std::lock_guard<std::mutex> lock(mtx_);
    if (button == 1) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "D %d %d\n", x_, y_);
      if (sendLineLocked(buf)) {
        down_ = true;
        press_failed_mask_ &= static_cast<uint8_t>(~(1u << 1));
      } else {
        press_failed_mask_ |= static_cast<uint8_t>(1u << 1);
      }
    } else if (button == 3) {
      if (sendLineLocked("K 4 1\nK 4 0\n")) {
        press_failed_mask_ &= static_cast<uint8_t>(~(1u << 3));
      } else {
        press_failed_mask_ |= static_cast<uint8_t>(1u << 3);
      }
    } else {
      failed_ = true;
      record_failed_ = true;
    }
  }

  void releaseButton(unsigned button) override {
    std::lock_guard<std::mutex> lock(mtx_);
    if (button == 1) {
      if (down_) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "U %d %d\n", x_, y_);
        if (sendLineLocked(buf)) down_ = false;
      } else if (press_failed_mask_ & static_cast<uint8_t>(1u << 1)) {
        press_failed_mask_ &= static_cast<uint8_t>(~(1u << 1));
        failed_ = true;
        record_failed_ = true;
      }
    } else if (button == 3) {
      if (press_failed_mask_ & static_cast<uint8_t>(1u << 3)) {
        press_failed_mask_ &= static_cast<uint8_t>(~(1u << 3));
        failed_ = true;
        record_failed_ = true;
      }
    } else {
      failed_ = true;
      record_failed_ = true;
    }
  }

  bool supportsButton(unsigned button) const override { return button == 1 || button == 3; }

  void move(int x, int y) override {
    std::lock_guard<std::mutex> lock(mtx_);
    x_ = x;
    y_ = y;
    if (down_) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "M %d %d\n", x_, y_);
      sendLineLocked(buf);
    } else if (press_failed_mask_ & static_cast<uint8_t>(1u << 1)) {
      failed_ = true;
      record_failed_ = true;
    }
  }

  void scroll(unsigned axis, int notches) override {
    std::lock_guard<std::mutex> lock(mtx_);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "W %d %d %u %d\n", x_, y_, axis, notches);
    sendLineLocked(buf);
  }

  void resetLocks() override {}
  void fence(std::shared_ptr<InputFence> mark) override {
    bool applied = true;
    size_t dropped = 0;
    {
      std::lock_guard<std::mutex> lock(mtx_);
      if (record_failed_) {
        ++dropped_;
        record_failed_ = false;
      }
      applied = !failed_;
      dropped = dropped_;
      failed_ = false;
      dropped_ = 0;
    }
    if (mark) mark->complete(applied, dropped);
  }
  size_t pending() const override { return 0; }
  void cancel() override {
    std::lock_guard<std::mutex> lock(mtx_);
    failed_ = false;
    record_failed_ = false;
    dropped_ = 0;
    press_failed_mask_ = 0;
  }
  void flush() override {
    std::lock_guard<std::mutex> lock(mtx_);
    if (record_failed_) {
      ++dropped_;
      record_failed_ = false;
    }
  }
  std::pair<uint16_t, uint16_t> dimensions() const override { return {width_, height_}; }
  const char* name() const override { return "android"; }

 private:
  bool ensureOpenLocked() {
    if (fifo_fd_ >= 0) return true;
    std::string base_name;
    const int dir_fd = openSecureParentDir(fifo_path_, base_name);
    if (dir_fd < 0) return false;

    const uid_t euid = ::geteuid();
    if (::mkfifoat(dir_fd, base_name.c_str(), 0600) != 0 && errno != EEXIST) {
      ::close(dir_fd);
      return false;
    }

    const int fd = ::openat(dir_fd, base_name.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    ::close(dir_fd);
    if (fd < 0) return false;

    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != euid) {
      ::close(fd);
      return false;
    }
    if (::fchmod(fd, 0600) != 0) {
      ::close(fd);
      return false;
    }

    fifo_fd_ = fd;
    return true;
  }

  bool sendLineLocked(const char* line) {
    if (!ensureOpenLocked()) {
      failed_ = true;
      record_failed_ = true;
      return false;
    }
    const size_t len = std::strlen(line);
    auto tryWrite = [&]() -> int {
      ssize_t n = 0;
      do {
        n = ::write(fifo_fd_, line, len);
      } while (n < 0 && errno == EINTR);
      if (n == static_cast<ssize_t>(len)) return 0;
      return n < 0 ? errno : EIO;
    };
    const int err = tryWrite();
    if (err == 0) return true;
    if (err == EAGAIN || err == EWOULDBLOCK) {
      failed_ = true;
      record_failed_ = true;
      return false;
    }
    ::close(fifo_fd_);
    fifo_fd_ = -1;
    if (!ensureOpenLocked() || tryWrite() != 0) {
      failed_ = true;
      record_failed_ = true;
      return false;
    }
    return true;
  }

  uint16_t width_ = 720, height_ = 1520;
  int x_ = 360, y_ = 760;
  bool down_ = false;
  uint8_t press_failed_mask_ = 0;
  bool failed_ = false;
  bool record_failed_ = false;
  size_t dropped_ = 0;
  int fifo_fd_ = -1;
  std::string fifo_path_;
  std::mutex mtx_;
};

}  // namespace

std::optional<NativeKey> hidToAndroidKey(uint16_t usage) {
  if (usage >= 0x04 && usage <= 0x1D) return static_cast<NativeKey>(29 + (usage - 0x04));
  if (usage >= 0x1E && usage <= 0x26) return static_cast<NativeKey>(8 + (usage - 0x1E));
  if (usage >= 0x3A && usage <= 0x45) return static_cast<NativeKey>(131 + (usage - 0x3A));
  if (usage >= 0x59 && usage <= 0x61) return static_cast<NativeKey>(145 + (usage - 0x59));
  switch (usage) {
    case 0x27: return 7;
    case 0x28: return 66;
    case 0x29: return 111;
    case 0x2A: return 67;
    case 0x2B: return 61;
    case 0x2C: return 62;
    case 0x2D: return 69;
    case 0x2E: return 70;
    case 0x2F: return 71;
    case 0x30: return 72;
    case 0x31:
    case 0x32: return 73;
    case 0x33: return 74;
    case 0x34: return 75;
    case 0x35: return 68;
    case 0x36: return 55;
    case 0x37: return 56;
    case 0x38: return 76;
    case 0x39: return 115;
    case 0x46: return 120;
    case 0x47: return 116;
    case 0x48: return 121;
    case 0x49: return 124;
    case 0x4A: return 122;
    case 0x4B: return 92;
    case 0x4C: return 112;
    case 0x4D: return 123;
    case 0x4E: return 93;
    case 0x4F: return 22;
    case 0x50: return 21;
    case 0x51: return 20;
    case 0x52: return 19;
    case 0x53: return 143;
    case 0x54: return 154;
    case 0x55: return 155;
    case 0x56: return 156;
    case 0x57: return 157;
    case 0x58: return 160;
    case 0x62: return 144;
    case 0x63: return 158;
    case 0x65: return 82;
    case 0xE0: return 113;
    case 0xE1: return 59;
    case 0xE2: return 57;
    case 0xE3: return 117;
    case 0xE4: return 114;
    case 0xE5: return 60;
    case 0xE6: return 58;
    case 0xE7: return 118;
    default: return std::nullopt;
  }
}

std::unique_ptr<InputBackend> makeInputBackend() {
  return std::make_unique<AndroidInputBackend>();
}

}  // namespace relay::android
