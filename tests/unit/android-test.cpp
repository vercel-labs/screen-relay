#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "backends/linux/android/android.hpp"
#include "core/input.hpp"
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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

void require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

/// Requires the captured first pixel to be exactly r, g, b, a; a blank capture passes 0, 0, 0, 0.
void requirePixel(const relay::FrameView& frame, uint8_t r, uint8_t g, uint8_t b, uint8_t a, const char* what) {
  const uint8_t* d = frame.data;
  require(d != nullptr && d[0] == b && d[1] == g && d[2] == r && d[3] == a, what);
}

bool truncateTo(int fd, size_t size) { return ::ftruncate(fd, static_cast<off_t>(size)) == 0; }

struct ScopedEnv {
  std::string name;
  bool had = false;
  std::string previous;

  ScopedEnv(const char* key, const std::string& value) : name(key) {
    if (const char* old = std::getenv(key)) {
      had = true;
      previous = old;
    }
    ::setenv(key, value.c_str(), 1);
  }

  explicit ScopedEnv(const char* key) : name(key) {
    if (const char* old = std::getenv(key)) {
      had = true;
      previous = old;
    }
    ::unsetenv(key);
  }

  ~ScopedEnv() {
    if (had) ::setenv(name.c_str(), previous.c_str(), 1);
    else ::unsetenv(name.c_str());
  }
};

struct TempDir {
  std::string path;

  TempDir() {
    char tmpl[] = "/tmp/relay-android-test-XXXXXX";
    char* created = ::mkdtemp(tmpl);
    require(created != nullptr, "mkdtemp failed");
    path = created;
    require(::chmod(path.c_str(), 0700) == 0, "chmod temp dir failed");
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

int makeMemfd(size_t size, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  const int fd = ::memfd_create("android-test-frame", MFD_CLOEXEC);
  require(fd >= 0, "memfd_create failed");
  require(::ftruncate(fd, static_cast<off_t>(size)) == 0, "ftruncate failed");
  void* ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  require(ptr != MAP_FAILED, "mmap memfd failed");
  auto* px = static_cast<uint8_t*>(ptr);
  for (size_t i = 0; i < size; i += 4) {
    px[i + 0] = r;
    px[i + 1] = g;
    px[i + 2] = b;
    px[i + 3] = a;
  }
  ::munmap(ptr, size);
  return fd;
}

void fillMemfd(int fd, size_t size, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  void* ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  require(ptr != MAP_FAILED, "mmap memfd for refill failed");
  auto* px = static_cast<uint8_t*>(ptr);
  for (size_t i = 0; i < size; i += 4) {
    px[i + 0] = r;
    px[i + 1] = g;
    px[i + 2] = b;
    px[i + 3] = a;
  }
  ::munmap(ptr, size);
}

bool pwriteFill(int fd, size_t size, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  const uint8_t px[4] = {r, g, b, a};
  std::vector<uint8_t> chunk(65536);
  for (size_t i = 0; i < chunk.size(); i += 4) std::memcpy(&chunk[i], px, 4);
  for (size_t off = 0; off < size;) {
    const ssize_t n = ::pwrite(fd, chunk.data(), size - off < chunk.size() ? size - off : chunk.size(),
                               static_cast<off_t>(off));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

int makeSealableMemfd(size_t size, uint8_t r, uint8_t g, uint8_t b, uint8_t a, int seals) {
  const int fd = ::memfd_create("android-test-frame", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  require(fd >= 0, "memfd_create sealable failed");
  require(::ftruncate(fd, static_cast<off_t>(size)) == 0, "ftruncate sealable failed");
  fillMemfd(fd, size, r, g, b, a);
  if (seals != 0) require(::fcntl(fd, F_ADD_SEALS, seals) == 0, "F_ADD_SEALS failed");
  return fd;
}

void sendFds(int client, const std::vector<int>& fds) {
  char byte = 'F';
  iovec iov{&byte, 1};
  std::vector<char> cbuf(CMSG_SPACE(sizeof(int) * fds.size()), 0);
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf.data();
  msg.msg_controllen = cbuf.size();
  cmsghdr* cm = CMSG_FIRSTHDR(&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
  std::memcpy(CMSG_DATA(cm), fds.data(), sizeof(int) * fds.size());
  require(::sendmsg(client, &msg, MSG_NOSIGNAL) == 1, "sendmsg failed");
}

bool waitAck(int client, int timeout_ms = 2000) {
  pollfd pfd{client, POLLIN, 0};
  if (::poll(&pfd, 1, timeout_ms) <= 0) return false;
  char ack = 0;
  return ::recv(client, &ack, 1, 0) == 1;
}

int listenUnix(const std::string& path) {
  const int s = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  require(s >= 0, "server socket failed");
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  require(path.size() < sizeof(sa.sun_path), "socket path too long");
  std::memcpy(sa.sun_path, path.c_str(), path.size() + 1);
  require(::bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0, "bind failed");
  require(::listen(s, 4) == 0, "listen failed");
  return s;
}

struct CaptureHarness {
  TempDir root;
  ScopedEnv size_env{"RELAY_ANDROID_SIZE", "320x240"};
  std::string sock_path = root.path + "/hwcomposer.sock";
  ScopedEnv sock_env{"RELAY_ANDROID_SOCK", sock_path};
  int srv = listenUnix(sock_path);
  size_t raw_sz = 320u * 240u * 4u;
  std::unique_ptr<relay::CaptureSource> source;
  int client = -1;

  CaptureHarness() {
    relay::NativeOptions options;
    require(relay::android::initializeNativeBackend(options), "init failed");
    source = relay::android::makeCaptureSource();
    pollfd apfd{srv, POLLIN, 0};
    require(::poll(&apfd, 1, 2000) > 0, "capture source did not connect");
    client = ::accept(srv, nullptr, nullptr);
    require(client >= 0, "accept failed");
  }

  ~CaptureHarness() {
    source.reset();
    ::close(client);
    ::close(srv);
  }

  void present(int fd) { sendFds(client, {fd}); require(waitAck(client), "no ack for a presented frame"); }

  /// Presents fd, waits delay_ms for the worker copy or the settle path, and returns the captured frame.
  relay::FrameView presentAndCapture(int fd, int delay_ms) {
    present(fd);
    std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    return source->capture();
  }
};

void testConfiguredSize() {
  {
    ScopedEnv unset("RELAY_ANDROID_SIZE");
    const auto [w, h] = relay::android::configuredSize();
    require(w == 720 && h == 1520, "default size should be 720x1520");
  }
  {
    ScopedEnv valid("RELAY_ANDROID_SIZE", "1081x2401");
    const auto [w, h] = relay::android::configuredSize();
    require(w == 1080 && h == 2400, "odd dimensions should round down to even");
  }
  {
    ScopedEnv low("RELAY_ANDROID_SIZE", "100x100");
    const auto [w, h] = relay::android::configuredSize();
    require(w == 720 && h == 1520, "below-min size should fall back to default");
  }
  {
    ScopedEnv high("RELAY_ANDROID_SIZE", "20000x20000");
    const auto [w, h] = relay::android::configuredSize();
    require(w == 720 && h == 1520, "above-max size should fall back to default");
  }
  {
    ScopedEnv trailing("RELAY_ANDROID_SIZE", "1080x2400px");
    const auto [w, h] = relay::android::configuredSize();
    require(w == 720 && h == 1520, "trailing garbage should fall back to default");
  }
}

void testHidKeyMapping() {
  using relay::android::hidToAndroidKey;
  require(hidToAndroidKey(0x04) == 29, "A should map to AKEYCODE_A (29)");
  require(hidToAndroidKey(0x1D) == 54, "Z should map to AKEYCODE_Z (54)");
  require(hidToAndroidKey(0x1E) == 8, "1 should map to AKEYCODE_1 (8)");
  require(hidToAndroidKey(0x27) == 7, "0 should map to AKEYCODE_0 (7)");
  require(hidToAndroidKey(0x28) == 66, "Enter should map to AKEYCODE_ENTER (66)");
  require(hidToAndroidKey(0x29) == 111, "Escape should map to AKEYCODE_ESCAPE (111)");
  require(hidToAndroidKey(0x39) == 115, "CapsLock should map to AKEYCODE_CAPS_LOCK (115)");
  require(hidToAndroidKey(0x46) == 120, "PrintScreen should map to AKEYCODE_SYSRQ (120)");
  require(hidToAndroidKey(0x49) == 124, "Insert should map to AKEYCODE_INSERT (124)");
  require(hidToAndroidKey(0x4A) == 122, "Home should map to AKEYCODE_MOVE_HOME (122)");
  require(hidToAndroidKey(0x4B) == 92, "PageUp should map to AKEYCODE_PAGE_UP (92)");
  require(hidToAndroidKey(0x4C) == 112, "Delete should map to AKEYCODE_FORWARD_DEL (112)");
  require(hidToAndroidKey(0x4D) == 123, "End should map to AKEYCODE_MOVE_END (123)");
  require(hidToAndroidKey(0x4E) == 93, "PageDown should map to AKEYCODE_PAGE_DOWN (93)");
  require(hidToAndroidKey(0xE0) == 113, "ControlLeft should map to AKEYCODE_CTRL_LEFT (113)");
  require(hidToAndroidKey(0xE1) == 59, "ShiftLeft should map to AKEYCODE_SHIFT_LEFT (59)");
  require(hidToAndroidKey(0xE2) == 57, "AltLeft should map to AKEYCODE_ALT_LEFT (57)");
  require(hidToAndroidKey(0xE3) == 117, "MetaLeft should map to AKEYCODE_META_LEFT (117)");
  require(hidToAndroidKey(0xE4) == 114, "ControlRight should map to AKEYCODE_CTRL_RIGHT (114)");
  require(hidToAndroidKey(0xE5) == 60, "ShiftRight should map to AKEYCODE_SHIFT_RIGHT (60)");
  require(hidToAndroidKey(0xE6) == 58, "AltRight should map to AKEYCODE_ALT_RIGHT (58)");
  require(hidToAndroidKey(0xE7) == 118, "MetaRight should map to AKEYCODE_META_RIGHT (118)");
  require(hidToAndroidKey(0x3A) == 131, "F1 should map to AKEYCODE_F1 (131)");
  require(hidToAndroidKey(0x45) == 142, "F12 should map to AKEYCODE_F12 (142)");
  require(!hidToAndroidKey(0x00).has_value(), "unmapped usage 0x00 should return nullopt");
}

void testSwizzleRgbaToBgra() {
  const size_t pixels = 19;
  std::vector<uint8_t> src(pixels * 4), dst(pixels * 4, 0);
  for (size_t i = 0; i < pixels; ++i) {
    src[i * 4 + 0] = static_cast<uint8_t>(10 + i);
    src[i * 4 + 1] = static_cast<uint8_t>(50 + i);
    src[i * 4 + 2] = static_cast<uint8_t>(100 + i);
    src[i * 4 + 3] = static_cast<uint8_t>(200 + i);
  }
  relay::android::swizzleRgbaToBgra(src.data(), dst.data(), pixels);
  for (size_t i = 0; i < pixels; ++i) {
    require(dst[i * 4 + 0] == src[i * 4 + 2] &&
            dst[i * 4 + 1] == src[i * 4 + 1] &&
            dst[i * 4 + 2] == src[i * 4 + 0] &&
            dst[i * 4 + 3] == src[i * 4 + 3],
            "RGBA-to-BGRA swizzle mismatch");
  }
}

struct RecordingFence final : relay::InputFence {
  bool called = false;
  bool applied = true;
  size_t dropped = 0;

  void complete(bool ok, size_t drop_count) override {
    called = true;
    applied = ok;
    dropped = drop_count;
  }
};

void testInputFifoSecurityAndProtocol() {
  TempDir root;
  ScopedEnv size_env("RELAY_ANDROID_SIZE", "320x240");

  const auto checkFence = [](relay::InputBackend& input, bool expected_applied, size_t expected_dropped, const char* msg) {
    auto fence = std::make_shared<RecordingFence>();
    input.fence(fence);
    require(fence->called && fence->applied == expected_applied && fence->dropped == expected_dropped, msg);
  };

  {
    const std::string world_dir = root.path + "/world";
    require(::mkdir(world_dir.c_str(), 0777) == 0, "mkdir world dir failed");
    require(::chmod(world_dir.c_str(), 0777) == 0, "chmod world dir failed");
    ScopedEnv fifo_env("RELAY_ANDROID_INPUT_FIFO", world_dir + "/input.fifo");
    auto input = relay::android::makeInputBackend();
    require(input->typeText('A'), "supported ASCII should return true even when FIFO open fails");
    input->flush();
    checkFence(*input, false, 1, "fence must report dropped=1 after rejected typeText FIFO open");
    checkFence(*input, true, 0, "fence must reset failure state after completing");

    input->pressKey(29);
    checkFence(*input, false, 1, "fence must report failure and dropped=1 when pressKey cannot open FIFO");

    input->releaseKey(29);
    checkFence(*input, false, 1, "fence must report failure and dropped=1 when releaseKey cannot open FIFO");

    input->pressKey(29);
    input->cancel();
    require(!input->typeText(0x00E9), "non-ASCII Unicode should still return false after cancel");
    checkFence(*input, true, 0, "cancel must clear stale failure before next owner batch");

    input->pressButton(1);
    input->flush();
    input->move(20, 30);
    input->flush();
    input->releaseButton(1);
    input->flush();
    checkFence(*input, false, 3, "failed drag batch must report all 3 records dropped");

    input->pressButton(3);
    input->flush();
    input->releaseButton(3);
    input->flush();
    checkFence(*input, false, 2, "failed right click batch must report both records dropped");

    input->scroll(0, 2);
    checkFence(*input, false, 1, "fence must report failure when scroll cannot open FIFO");

    relay::InputController controller(relay::android::makeInputBackend());
    relay::InputEvent down{};
    down.type = 4;
    down.code = 1;
    down.x = 32768;
    down.y = 32768;
    relay::InputEvent up{};
    up.type = 5;
    up.code = 1;
    up.x = 32768;
    up.y = 32768;
    require(controller.apply(down) == relay::InputStatus::ok, "controller click down status");
    require(controller.apply(up) == relay::InputStatus::ok, "controller click up status");
    controller.releaseAll();
    auto click_fence = std::make_shared<RecordingFence>();
    controller.fence(click_fence);
    require(click_fence->called && !click_fence->applied && click_fence->dropped == 2,
            "click with unusable FIFO must drop both posted records so applied computes to 0");

    relay::InputEvent text_a{};
    text_a.type = 8;
    text_a.value = 'A';
    relay::InputEvent text_b{};
    text_b.type = 8;
    text_b.value = 'B';
    require(controller.apply(text_a) == relay::InputStatus::ok, "controller ASCII A status");
    require(controller.apply(text_b) == relay::InputStatus::ok, "controller ASCII B status");
    controller.releaseAll();
    auto text_fence = std::make_shared<RecordingFence>();
    controller.fence(text_fence);
    require(text_fence->called && !text_fence->applied && text_fence->dropped == 2,
            "typeText batch with unusable FIFO must drop every posted record");
  }

  {
    const std::string real_dir = root.path + "/real";
    const std::string link_dir = root.path + "/linkdir";
    require(::mkdir(real_dir.c_str(), 0700) == 0, "mkdir real dir failed");
    require(::symlink(real_dir.c_str(), link_dir.c_str()) == 0, "symlink dir failed");
    ScopedEnv fifo_env("RELAY_ANDROID_INPUT_FIFO", link_dir + "/input.fifo");
    auto input = relay::android::makeInputBackend();
    require(input->typeText('A'), "supported ASCII returns true before FIFO open check");
    input->flush();
    checkFence(*input, false, 1, "symlink parent directory must be rejected");
  }

  {
    const std::string priv_dir = root.path + "/priv_reg";
    require(::mkdir(priv_dir.c_str(), 0700) == 0, "mkdir priv_reg failed");
    const std::string reg_path = priv_dir + "/input.fifo";
    std::ofstream(reg_path) << "not a fifo";
    ScopedEnv fifo_env("RELAY_ANDROID_INPUT_FIFO", reg_path);
    auto input = relay::android::makeInputBackend();
    require(input->typeText('A'), "supported ASCII returns true before FIFO type check");
    input->flush();
    checkFence(*input, false, 1, "regular file at FIFO path must be rejected");
  }

  {
    const std::string priv_dir = root.path + "/priv_sym";
    require(::mkdir(priv_dir.c_str(), 0700) == 0, "mkdir priv_sym failed");
    const std::string target_fifo = priv_dir + "/real.fifo";
    const std::string link_fifo = priv_dir + "/input.fifo";
    require(::mkfifo(target_fifo.c_str(), 0600) == 0, "mkfifo target failed");
    require(::symlink(target_fifo.c_str(), link_fifo.c_str()) == 0, "symlink fifo failed");
    ScopedEnv fifo_env("RELAY_ANDROID_INPUT_FIFO", link_fifo);
    auto input = relay::android::makeInputBackend();
    require(input->typeText('A'), "supported ASCII returns true before FIFO symlink check");
    input->flush();
    checkFence(*input, false, 1, "symlink at FIFO path must be rejected");
  }

  {
    const std::string priv_dir = root.path + "/ok";
    require(::mkdir(priv_dir.c_str(), 0700) == 0, "mkdir ok dir failed");
    const std::string fifo_path = priv_dir + "/input.fifo";
    ScopedEnv fifo_env("RELAY_ANDROID_INPUT_FIFO", fifo_path);
    auto input = relay::android::makeInputBackend();
    const auto dims = input->dimensions();
    require(dims.first == 320 && dims.second == 240, "input dimensions should match RELAY_ANDROID_SIZE");
    require(input->typeText('A'), "printable ASCII should succeed");
    require(input->typeText('\n'), "newline should succeed");
    require(input->typeText('\t'), "tab should succeed");
    require(!input->typeText(0x00E9), "non-ASCII Unicode should return false");
    input->flush();
    checkFence(*input, true, 0, "valid FIFO writes and unsupported Unicode rejection must keep fence applied=true");

    struct stat st {};
    require(::lstat(fifo_path.c_str(), &st) == 0 && S_ISFIFO(st.st_mode), "FIFO should be created");
    require((st.st_mode & 0777) == 0600, "FIFO mode should be 0600");

    input->move(10, 20);
    input->pressButton(1);
    input->move(30, 40);
    input->releaseButton(1);
    input->pressKey(*input->nativeKey(0xE0));
    input->releaseKey(*input->nativeKey(0xE0));
    input->flush();
    checkFence(*input, true, 0, "valid pointer and key FIFO writes must complete fence with applied=true");

    const int rfd = ::open(fifo_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    require(rfd >= 0, "opening FIFO for read failed");
    char buf[512];
    const ssize_t n = ::read(rfd, buf, sizeof(buf) - 1);
    ::close(rfd);
    require(n > 0, "expected lines from FIFO");
    buf[n] = '\0';
    const std::string output(buf);
    require(output.find("T 65\n") != std::string::npos, "missing T 65");
    require(output.find("K 66 1\nK 66 0\n") != std::string::npos, "missing Enter for newline");
    require(output.find("K 61 1\nK 61 0\n") != std::string::npos, "missing Tab for tab");
    require(output.find("D 10 20\n") != std::string::npos, "missing D 10 20");
    require(output.find("M 30 40\n") != std::string::npos, "missing M 30 40");
    require(output.find("U 30 40\n") != std::string::npos, "missing U 30 40");
    require(output.find("K 113 1\n") != std::string::npos, "missing Ctrl down");
    require(output.find("K 113 0\n") != std::string::npos, "missing Ctrl up");

    const std::string full_dir = root.path + "/full";
    require(::mkdir(full_dir.c_str(), 0700) == 0, "mkdir full dir failed");
    const std::string full_fifo = full_dir + "/input.fifo";
    ScopedEnv full_env("RELAY_ANDROID_INPUT_FIFO", full_fifo);
    auto full_input = relay::android::makeInputBackend();
    full_input->move(5, 6);
    full_input->pressButton(1);
    full_input->flush();
    checkFence(*full_input, true, 0, "initial pressButton(1) on empty FIFO should succeed");
    bool saw_failure = false;
    for (int i = 0; i < 40000 && !saw_failure; ++i) {
      full_input->move(10 + (i & 7), 20);
      full_input->flush();
      auto fence = std::make_shared<RecordingFence>();
      full_input->fence(fence);
      if (!fence->applied) {
        require(fence->dropped == 1, "failed drag move on full FIFO must report dropped=1");
        saw_failure = true;
      }
    }
    require(saw_failure, "full FIFO EAGAIN on drag must report fence applied=false");

    full_input->releaseButton(1);
    full_input->flush();
    checkFence(*full_input, false, 1, "releaseButton(1) on full FIFO must report fence applied=false and dropped=1");

    const int full_rfd = ::open(full_fifo.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    require(full_rfd >= 0, "opening full FIFO for drain failed");
    char drain[4096];
    std::string head;
    size_t drained = 0;
    for (;;) {
      const ssize_t rn = ::read(full_rfd, drain, sizeof(drain));
      if (rn <= 0) break;
      if (head.size() < 64) head.append(drain, static_cast<size_t>(rn));
      drained += static_cast<size_t>(rn);
    }
    require(drained > 4096, "queued FIFO bytes must survive EAGAIN without silent reopen drop");
    require(head.find("D 5 6\n") == 0, "first queued event must remain intact after EAGAIN");

    full_input->releaseButton(1);
    full_input->flush();
    checkFence(*full_input, true, 0, "retry releaseButton(1) after draining FIFO must succeed");
    const ssize_t rn = ::read(full_rfd, drain, sizeof(drain) - 1);
    ::close(full_rfd);
    require(rn > 0, "expected U event after retry releaseButton(1)");
    drain[rn] = '\0';
    require(std::string(drain).find("U ") != std::string::npos, "missing retried U line after drain");
  }
}

void testUnsupportedButtons() {
  TempDir root;
  ScopedEnv size_env("RELAY_ANDROID_SIZE", "320x240");

  const auto checkFence = [](relay::InputBackend& input, bool expected_applied, size_t expected_dropped, const char* msg) {
    auto fence = std::make_shared<RecordingFence>();
    input.fence(fence);
    require(fence->called && fence->applied == expected_applied && fence->dropped == expected_dropped, msg);
  };

  const std::string backend_dir = root.path + "/backend";
  require(::mkdir(backend_dir.c_str(), 0700) == 0, "mkdir backend dir failed");
  const std::string backend_fifo = backend_dir + "/input.fifo";
  {
    ScopedEnv fifo_env("RELAY_ANDROID_INPUT_FIFO", backend_fifo);
    auto input = relay::android::makeInputBackend();
    require(input->supportsButton(1) && input->supportsButton(3), "android must support the left and right buttons");
    require(!input->supportsButton(2), "android must report the middle button as unsupported");

    input->pressButton(2);
    input->flush();
    checkFence(*input, false, 1, "middle press must report applied=false with one dropped record");
    input->releaseButton(2);
    input->flush();
    checkFence(*input, false, 1, "middle release must report applied=false with one dropped record");
    require(::access(backend_fifo.c_str(), F_OK) != 0, "middle button must not create or write the input FIFO");
  }

  const std::string controller_dir = root.path + "/controller";
  require(::mkdir(controller_dir.c_str(), 0700) == 0, "mkdir controller dir failed");
  const std::string controller_fifo = controller_dir + "/input.fifo";
  {
    ScopedEnv fifo_env("RELAY_ANDROID_INPUT_FIFO", controller_fifo);
    relay::InputController controller(relay::android::makeInputBackend());
    relay::InputEvent middle_down{};
    middle_down.type = 4;
    middle_down.code = 2;
    middle_down.x = 32768;
    middle_down.y = 32768;
    relay::InputEvent middle_up = middle_down;
    middle_up.type = 5;
    require(controller.apply(middle_down) == relay::InputStatus::unsupported, "controller must refuse a middle press");
    require(controller.apply(middle_up) == relay::InputStatus::unsupported, "controller must refuse a middle release");
    require(::access(controller_fifo.c_str(), F_OK) != 0, "refused middle click must not write the input FIFO");

    relay::InputEvent left_down = middle_down;
    left_down.code = 1;
    require(controller.apply(left_down) == relay::InputStatus::ok, "controller left press status");
    relay::InputEvent left_up = middle_up;
    left_up.code = 1;
    require(controller.apply(left_up) == relay::InputStatus::ok, "controller left release status");
    controller.releaseAll();
    auto fence = std::make_shared<RecordingFence>();
    controller.fence(fence);
    require(fence->called && fence->applied && fence->dropped == 0, "left click must still apply cleanly");
  }
}

void testCaptureNoProducerAndFps() {
  TempDir root;
  ScopedEnv size_env("RELAY_ANDROID_SIZE", "320x240");
  ScopedEnv sock_env("RELAY_ANDROID_SOCK", root.path + "/missing.sock");

  const auto assertTimerInterval = [](unsigned requested_fps, long expected_ns, const char* label) {
    relay::NativeOptions options;
    options.fps = requested_fps;
    require(relay::android::initializeNativeBackend(options), "initializeNativeBackend failed");
    auto source = relay::android::makeCaptureSource();
    itimerspec ts{};
    require(::timerfd_gettime(source->fd(), &ts) == 0, "timerfd_gettime failed");
    const long actual_ns = ts.it_interval.tv_sec * 1000000000L + ts.it_interval.tv_nsec;
    require(actual_ns == expected_ns, label);
  };
  require(relay::min_fps == 10 && relay::max_fps == 240, "shared FPS bounds must match the 10 to 240 contract");
  assertTimerInterval(10, 100000000L, "10 fps should set 100ms timerfd interval");
  assertTimerInterval(120, 1000000000L / 120L, "120 fps should set 120Hz timerfd interval");
  assertTimerInterval(121, 1000000000L / 121L, "121 fps should set a 121Hz timerfd interval");
  assertTimerInterval(240, 1000000000L / 240L, "240 fps should set 240Hz timerfd interval");
  assertTimerInterval(9, 1000000000L / 60L, "fps below the minimum should fall back to 60Hz timerfd interval");
  assertTimerInterval(241, 1000000000L / 60L, "fps above the maximum should fall back to 60Hz timerfd interval");

  {
    relay::NativeOptions options;
    options.fps = 10;
    require(relay::android::initializeNativeBackend(options), "initializeNativeBackend(10) failed");
  }
  auto source = relay::android::makeCaptureSource();
  require(source->dimensions() == std::make_pair(320, 240), "dimensions mismatch");
  require(source->pixelFormat() == relay::PixelFormat::BGRA, "pixelFormat mismatch");

  const auto frame = source->capture();
  require(frame.data != nullptr, "capture without producer must return a valid black frame, not null");
  require(frame.width == 320 && frame.height == 240 && frame.stride == 320 * 4, "black frame geometry mismatch");
  require(!source->drainDamage(), "static source with no producer must report no damage");

  const auto t0 = std::chrono::steady_clock::now();
  source.reset();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  require(elapsed < 500, "capture teardown should finish promptly without waiting for retry sleep");
}

void testCaptureSocketSecurity() {
  TempDir root;
  const std::string world_dir = root.path + "/world_sock";
  require(::mkdir(world_dir.c_str(), 0777) == 0, "mkdir world_sock failed");
  require(::chmod(world_dir.c_str(), 0777) == 0, "chmod world_sock failed");
  const std::string sock_path = world_dir + "/hw.sock";
  const int srv = listenUnix(sock_path);

  ScopedEnv size_env("RELAY_ANDROID_SIZE", "320x240");
  ScopedEnv sock_env("RELAY_ANDROID_SOCK", sock_path);
  {
    relay::NativeOptions options;
    require(relay::android::initializeNativeBackend(options), "init failed");
  }

  auto source = relay::android::makeCaptureSource();
  pollfd pfd{srv, POLLIN, 0};
  const int accepted = ::poll(&pfd, 1, 250);
  source.reset();
  ::close(srv);
  require(accepted == 0, "capture must refuse to connect to socket in world-writable directory");
}

void testCaptureRoundtripExtraFdsAndReusedMemfd() {
  TempDir root;
  const std::string sock_path = root.path + "/hwcomposer.sock";
  const int srv = listenUnix(sock_path);
  const size_t raw_sz = 320u * 240u * 4u;

  ScopedEnv size_env("RELAY_ANDROID_SIZE", "320x240");
  ScopedEnv sock_env("RELAY_ANDROID_SOCK", sock_path);
  {
    relay::NativeOptions options;
    require(relay::android::initializeNativeBackend(options), "init failed");
  }

  auto source = relay::android::makeCaptureSource();

  pollfd apfd{srv, POLLIN, 0};
  require(::poll(&apfd, 1, 2000) > 0, "capture source did not connect");
  const int client = ::accept(srv, nullptr, nullptr);
  require(client >= 0, "accept failed");

  int pipe_fds[2] = {-1, -1};
  require(::pipe(pipe_fds) == 0, "pipe failed");

  const int mfd = makeMemfd(raw_sz, 0x11, 0x22, 0x33, 0xFF);
  sendFds(client, {mfd, pipe_fds[1]});
  ::close(pipe_fds[1]);
  require(waitAck(client), "did not receive ack for frame 1");

  pollfd epfd{pipe_fds[0], POLLIN | POLLHUP, 0};
  require(::poll(&epfd, 1, 1000) > 0, "extra SCM_RIGHTS fd was not closed");
  char tmp = 0;
  require(::read(pipe_fds[0], &tmp, 1) == 0, "extra SCM_RIGHTS pipe should hit EOF once closed");
  ::close(pipe_fds[0]);

  const auto f1 = source->capture();
  require(f1.data != nullptr, "frame 1 null");
  require(f1.data[0] == 0x33 && f1.data[1] == 0x22 && f1.data[2] == 0x11 && f1.data[3] == 0xFF,
          "frame 1 RGBA->BGRA swizzle failed");

  std::this_thread::sleep_for(std::chrono::milliseconds(25));
  require(!source->drainDamage(), "static screen should not report damage after latching frame 1");

  int nonreg[2] = {-1, -1};
  require(::pipe(nonreg) == 0, "nonreg pipe failed");
  sendFds(client, {nonreg[0]});
  ::close(nonreg[0]);
  ::close(nonreg[1]);
  require(waitAck(client), "did not receive ack after non-regular fd");

  const int small_mfd = makeMemfd(raw_sz - 4, 0xFF, 0x00, 0x00, 0xFF);
  sendFds(client, {small_mfd});
  ::close(small_mfd);
  require(waitAck(client), "did not receive ack after undersized memfd");
  require(!source->drainDamage(), "undersized memfd must be rejected without reporting damage");

  for (uint8_t step = 1; step <= 6; ++step) {
    fillMemfd(mfd, raw_sz, static_cast<uint8_t>(step * 20), 0x40, 0x80, 0xFF);
    sendFds(client, {mfd});
    require(waitAck(client), "did not receive ack for reused memfd present");
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }

  require(source->drainDamage(), "reused memfd presents at 60Hz must report damage");
  const auto f2 = source->capture();
  require(f2.data != nullptr, "reused memfd frame null");
  require(f2.data[0] == 0x80 && f2.data[1] == 0x40 && f2.data[2] == 120 && f2.data[3] == 0xFF,
          "reused memfd stream stayed frozen instead of latching updated pixels");

  {
    void* ptr = ::mmap(nullptr, raw_sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    require(ptr != MAP_FAILED, "mmap reused memfd for tear test failed");
    auto* px = static_cast<uint8_t*>(ptr);
    const size_t half = raw_sz / 2;
    for (size_t i = 0; i < half; i += 4) {
      px[i + 0] = 0x10; px[i + 1] = 0x20; px[i + 2] = 0x30; px[i + 3] = 0xFF;
    }
    for (size_t i = half; i < raw_sz; i += 4) {
      px[i + 0] = 0x90; px[i + 1] = 0x80; px[i + 2] = 0x70; px[i + 3] = 0xFF;
    }
    sendFds(client, {mfd});
    std::thread finisher([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(6));
      for (size_t i = half; i < raw_sz; i += 4) {
        px[i + 0] = 0x10; px[i + 1] = 0x20; px[i + 2] = 0x30; px[i + 3] = 0xFF;
      }
    });
    require(waitAck(client), "did not receive ack for mid-render reused memfd");
    finisher.join();
    ::munmap(ptr, raw_sz);

    require(source->drainDamage(), "settled mid-render reused memfd must report damage");
    const auto ft = source->capture();
    const size_t last = raw_sz - 4;
    require(ft.data[0] == 0x30 && ft.data[1] == 0x20 && ft.data[2] == 0x10 && ft.data[3] == 0xFF &&
            ft.data[last + 0] == 0x30 && ft.data[last + 1] == 0x20 && ft.data[last + 2] == 0x10 && ft.data[last + 3] == 0xFF,
            "mid-render reused memfd must settle before copying to avoid torn frames");
  }

  const int mfd2 = makeMemfd(raw_sz, 0xAA, 0xBB, 0xCC, 0xFF);
  sendFds(client, {mfd2});
  require(waitAck(client), "did not receive ack for second memfd");
  std::this_thread::sleep_for(std::chrono::milliseconds(45));
  require(source->drainDamage(), "settled second memfd must report damage");
  const auto f3 = source->capture();
  require(f3.data[0] == 0xCC && f3.data[1] == 0xBB && f3.data[2] == 0xAA && f3.data[3] == 0xFF,
          "settled second memfd frame mismatch");

  {
    const int mfd_slow = makeMemfd(raw_sz, 0xEE, 0xDD, 0xCC, 0xFF);
    void* ptr = ::mmap(nullptr, raw_sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd_slow, 0);
    require(ptr != MAP_FAILED, "mmap slow-paint memfd failed");
    auto* px = static_cast<uint8_t*>(ptr);
    constexpr int kBands = 14;
    constexpr int kHeight = 240;
    constexpr size_t kStride = 320u * 4u;
    const auto paintBand = [&](int band) {
      const int y0 = (band * kHeight) / kBands;
      const int y1 = ((band + 1) * kHeight) / kBands;
      for (int y = y0; y < y1; ++y) {
        uint8_t* row = px + static_cast<size_t>(y) * kStride;
        for (size_t x = 0; x < kStride; x += 4) {
          row[x + 0] = 0x22; row[x + 1] = 0x44; row[x + 2] = 0x66; row[x + 3] = 0xFF;
        }
      }
    };
    paintBand(0);
    sendFds(client, {mfd_slow});
    require(waitAck(client), "did not receive ack for slow-paint memfd");
    std::thread painter([&] {
      for (int b = 1; b < kBands; ++b) {
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        paintBand(b);
      }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(48));
    require(source->drainDamage(), "slow-paint pending settle at 48ms must report damage");
    const auto f4 = source->capture();
    painter.join();
    ::munmap(ptr, raw_sz);
    ::close(mfd_slow);
    const size_t last = raw_sz - 4;
    require(f4.data[0] == 0x66 && f4.data[1] == 0x44 && f4.data[2] == 0x22 && f4.data[3] == 0xFF &&
            f4.data[last + 0] == 0x66 && f4.data[last + 1] == 0x44 && f4.data[last + 2] == 0x22 && f4.data[last + 3] == 0xFF,
            "settle capture at 48ms during an 84ms paint must wait for stability instead of latching torn");
  }

  const auto t0 = std::chrono::steady_clock::now();
  source.reset();
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  require(elapsed < 500, "connected capture source teardown should wake promptly");

  ::close(mfd);
  ::close(mfd2);
  ::close(client);
  ::close(srv);
}

void testTruncatedFrameBeforeSettle() {
  for (const double kept : {0.0, 0.5}) {
    CaptureHarness h;
    const int mfd = makeMemfd(h.raw_sz, 0x11, 0x22, 0x33, 0xFF);
    h.present(mfd);
    require(truncateTo(mfd, static_cast<size_t>(h.raw_sz * kept)), "truncating the frame failed");
    requirePixel(h.source->capture(), 0, 0, 0, 0, "a truncated frame must not publish producer bytes");
    requirePixel(h.presentAndCapture(mfd, 0), 0, 0, 0, 0, "a re-presented truncated frame must not publish bytes");
    require(truncateTo(mfd, h.raw_sz), "regrowing the frame failed");
    fillMemfd(mfd, h.raw_sz, 0x40, 0x50, 0x60, 0xFF);
    requirePixel(h.presentAndCapture(mfd, 50), 0x40, 0x50, 0x60, 0xFF, "capture must resume once the frame is evicted");
    ::close(mfd);
  }
}

void testUnsealedBuffers() {
  CaptureHarness h;
  const int a = makeMemfd(h.raw_sz, 0x11, 0x22, 0x33, 0xFF);
  const int b = makeMemfd(h.raw_sz, 0xAA, 0xBB, 0xCC, 0xFF);
  h.present(a);
  requirePixel(h.presentAndCapture(b, 0), 0x11, 0x22, 0x33, 0xFF, "distinct buffers must publish the previous frame");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  requirePixel(h.source->capture(), 0xAA, 0xBB, 0xCC, 0xFF, "the newest unsealed buffer must settle on its own");
  h.present(a);
  require(truncateTo(a, 0), "truncating the previous buffer failed");
  requirePixel(h.presentAndCapture(b, 50), 0xAA, 0xBB, 0xCC, 0xFF, "serve the newest frame after a truncated prev buffer");
  fillMemfd(b, h.raw_sz, 0x01, 0x02, 0x03, 0xFF);
  requirePixel(h.presentAndCapture(b, 50), 0x01, 0x02, 0x03, 0xFF, "the same-buffer path after a truncated buffer");
  ::close(a);
  ::close(b);
}

void testConcurrentTruncationSurvives() {
  CaptureHarness h;
  const int mfd = makeMemfd(h.raw_sz, 0x10, 0x20, 0x30, 0xFF);
  h.presentAndCapture(mfd, 0);
  std::atomic<bool> stop{false};
  std::thread truncator([&] {
    while (!stop.load()) {
      (void)truncateTo(mfd, 0);
      (void)truncateTo(mfd, h.raw_sz);
    }
  });
  for (int i = 0; i < 30; ++i) {
    (void)pwriteFill(mfd, h.raw_sz, static_cast<uint8_t>(i * 3), 0x40, 0x80, 0xFF);
    require(h.presentAndCapture(mfd, 0).data != nullptr, "capture must stay alive while the producer truncates");
  }
  stop.store(true);
  truncator.join();
  require(truncateTo(mfd, h.raw_sz), "restoring the memfd size failed");
  fillMemfd(mfd, h.raw_sz, 0x21, 0x43, 0x65, 0xFF);
  requirePixel(h.presentAndCapture(mfd, 50), 0x21, 0x43, 0x65, 0xFF, "capture must resume once truncation stops");
  ::close(mfd);
}

void testSealedMemfds() {
  {
    CaptureHarness h;
    const int mfd = makeSealableMemfd(h.raw_sz, 0x12, 0x34, 0x56, 0xFF, F_SEAL_SHRINK);
    require(!truncateTo(mfd, 0), "F_SEAL_SHRINK must refuse truncation");
    h.present(mfd);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(h.source->drainDamage(), "a shrink-sealed present must report damage");
    const auto frame = h.source->capture();
    requirePixel(frame, 0x12, 0x34, 0x56, 0xFF, "shrink-sealed frame first pixel mismatch");
    require(std::memcmp(frame.data + h.raw_sz - 4, "\x56\x34\x12\xFF", 4) == 0, "shrink-sealed last pixel mismatch");
    fillMemfd(mfd, h.raw_sz, 0x98, 0x76, 0x54, 0xFF);
    requirePixel(h.presentAndCapture(mfd, 50), 0x98, 0x76, 0x54, 0xFF, "the mapped shrink-sealed frame must track writes");
    ::close(mfd);
  }
  {
    CaptureHarness h;
    const int mfd = makeSealableMemfd(h.raw_sz, 0x11, 0x22, 0x33, 0xFF, F_SEAL_GROW);
    h.present(mfd);
    require(truncateTo(mfd, 0), "a grow-only sealed memfd must still be truncatable");
    requirePixel(h.source->capture(), 0, 0, 0, 0, "a grow-only sealed truncated frame must not publish bytes");
    const int fresh = makeMemfd(h.raw_sz, 0x0A, 0x0B, 0x0C, 0xFF);
    requirePixel(h.presentAndCapture(fresh, 50), 0x0A, 0x0B, 0x0C, 0xFF, "capture must resume after a grow-only truncation");
    ::close(mfd);
    ::close(fresh);
  }
}

}  // namespace

int main() {
  testConfiguredSize();
  testHidKeyMapping();
  testSwizzleRgbaToBgra();
  testInputFifoSecurityAndProtocol();
  testUnsupportedButtons();
  testCaptureNoProducerAndFps();
  testCaptureSocketSecurity();
  testCaptureRoundtripExtraFdsAndReusedMemfd();
  testTruncatedFrameBeforeSettle();
  testUnsealedBuffers();
  testConcurrentTruncationSurvives();
  testSealedMemfds();
  std::puts("android-test ok");
  return 0;
}
