#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace relay {

constexpr size_t annex_b_start_code_size = 4;

/** Appends a 4-byte Annex B start code to out. */
inline void appendStartCode(std::vector<uint8_t>& out) {
  out.push_back(0);
  out.push_back(0);
  out.push_back(0);
  out.push_back(1);
}

/** Length prefix of the NAL unit at data, read as a big-endian integer of nal_header_length bytes. */
inline uint32_t nalLength(const uint8_t* data, int nal_header_length) {
  uint32_t length = 0;
  for (int i = 0; i < nal_header_length; ++i) length = (length << 8) | data[size_t(i)];
  return length;
}

/**
 * Appends the Annex B form of the AVCC length-prefixed NAL units in data, taking one allocation and rejecting
 * a zero or truncated length prefix, a NAL that runs past size, and any trailing bytes shorter than a prefix.
 */
inline bool appendAnnexB(const uint8_t* data, size_t size, int nal_header_length, std::vector<uint8_t>& out) {
  if (nal_header_length < 1 || nal_header_length > 4 || (size && !data)) return false;
  size_t total = 0;
  for (size_t offset = 0; offset < size;) {
    if (offset + size_t(nal_header_length) > size) return false;
    const uint32_t length = nalLength(data + offset, nal_header_length);
    offset += size_t(nal_header_length);
    if (!length || length > size - offset) return false;
    total += annex_b_start_code_size + length;
    offset += length;
  }
  out.reserve(out.size() + total);
  for (size_t offset = 0; offset < size;) {
    const uint32_t length = nalLength(data + offset, nal_header_length);
    offset += size_t(nal_header_length);
    appendStartCode(out);
    out.insert(out.end(), data + offset, data + offset + length);
    offset += length;
  }
  return true;
}

}
