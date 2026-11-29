#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace relay {
/** Formats random bytes as an unpredictable clip id such as `clip-9f2c...`. */
inline std::string clipId(const uint8_t* bytes, size_t size) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string id = "clip-";
  id.reserve(id.size() + size * 2);
  for (size_t index = 0; index < size; ++index) {
    id += digits[bytes[index] >> 4];
    id += digits[bytes[index] & 0x0f];
  }
  return id;
}
}  // namespace relay
