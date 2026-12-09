#pragma once
#include "core/capture-source.hpp"
#include "core/input.hpp"
#include "core/native-options.hpp"
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace relay::android {

/// Parses RELAY_ANDROID_SIZE within the supported even frame bounds, defaulting to 720x1520.
inline std::pair<int, int> configuredSize() {
  int w = 720, h = 1520;
  if (const char* env = std::getenv("RELAY_ANDROID_SIZE"); env && *env) {
    const char* end = env + std::strlen(env);
    const char* sep = static_cast<const char*>(std::memchr(env, 'x', static_cast<size_t>(end - env)));
    if (sep && sep > env && sep + 1 < end) {
      int pw = 0, ph = 0;
      const auto rw = std::from_chars(env, sep, pw);
      const auto rh = std::from_chars(sep + 1, end, ph);
      if (rw.ec == std::errc{} && rw.ptr == sep && rh.ec == std::errc{} && rh.ptr == end &&
          pw >= min_frame_width && pw <= max_frame_width &&
          ph >= min_frame_height && ph <= max_frame_height) {
        w = pw & ~1;
        h = ph & ~1;
      }
    }
  }
  return {w, h};
}

/// Opens the parent directory of path without following symlinks and checks euid ownership and non-world-writable mode.
inline int openSecureParentDir(const std::string& path, std::string& base_name) {
  const size_t slash = path.find_last_of('/');
  if (slash == std::string::npos || slash + 1 >= path.size()) return -1;
  const std::string dir_path = slash == 0 ? "/" : path.substr(0, slash);
  base_name = path.substr(slash + 1);
  if (base_name.empty() || base_name == "." || base_name == "..") return -1;

  const uid_t euid = ::geteuid();
  const int dir_fd = ::open(dir_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir_fd < 0) return -1;

  struct stat dir_st {};
  if (::fstat(dir_fd, &dir_st) != 0 || !S_ISDIR(dir_st.st_mode) ||
      dir_st.st_uid != euid || (dir_st.st_mode & S_IWOTH) != 0) {
    ::close(dir_fd);
    return -1;
  }
  return dir_fd;
}

/// Swizzles RGBA pixels to BGRA using AVX2 on x86_64 when supported, NEON on arm64, or a scalar fallback.
void swizzleRgbaToBgra(const uint8_t* src, uint8_t* dst, size_t pixels);

/// Maps a USB HID keyboard usage code to its Android AKEYCODE_* value.
std::optional<NativeKey> hidToAndroidKey(uint16_t usage);

bool initializeNativeBackend(const NativeOptions& options);
std::unique_ptr<CaptureSource> makeCaptureSource();
std::unique_ptr<InputBackend> makeInputBackend();

}  // namespace relay::android
