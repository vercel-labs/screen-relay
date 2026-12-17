#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "capture-source.hpp"
#include "image-scale.hpp"

namespace relay {

/// Default JPEG quality used when a caller does not specify one.
inline constexpr int default_jpeg_quality = 75;
inline constexpr int min_jpeg_quality = 1;
inline constexpr int max_jpeg_quality = 100;

/// Outcome of encoding a frame into a bounded baseline JPEG.
enum class JpegEncodeState : uint8_t {
  encoded,
  encoded_scaled,
  failed,
};

/// Return a stable label for a JPEG encode state.
inline const char* jpegEncodeStateName(JpegEncodeState state) {
  switch (state) {
    case JpegEncodeState::encoded: return "encoded";
    case JpegEncodeState::encoded_scaled: return "encoded_scaled";
    case JpegEncodeState::failed: return "failed";
  }
  return "failed";
}

/// Encoded JPEG bytes, final pixel dimensions, and failure details if any.
struct JpegEncodeResult {
  JpegEncodeState state = JpegEncodeState::failed;
  int width = 0;
  int height = 0;
  std::vector<uint8_t> jpeg;
  std::string error;

  bool ok() const {
    return state == JpegEncodeState::encoded || state == JpegEncodeState::encoded_scaled;
  }
};

namespace jpeg_detail {

inline constexpr std::array<uint8_t, 64> zigzag = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

inline constexpr std::array<uint8_t, 64> std_luma_quant = {
    16, 11, 10, 16,  24,  40,  51,  61,
    12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,
    14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,
    24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99,
};

inline constexpr std::array<uint8_t, 64> std_chroma_quant = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
};

inline constexpr std::array<float, 8> aan_scale = {
    1.0f,
    1.387039845f,
    1.306562965f,
    1.175875602f,
    1.0f,
    0.785694958f,
    0.541196100f,
    0.275899379f,
};

inline constexpr std::array<uint8_t, 16> bits_dc_luma = {
    0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0,
};
inline constexpr std::array<uint8_t, 12> val_dc_luma = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
};

inline constexpr std::array<uint8_t, 16> bits_dc_chroma = {
    0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
};
inline constexpr std::array<uint8_t, 12> val_dc_chroma = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
};

inline constexpr std::array<uint8_t, 16> bits_ac_luma = {
    0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d,
};
inline constexpr std::array<uint8_t, 162> val_ac_luma = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12,
    0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
    0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16,
    0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
    0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98,
    0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
    0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4,
    0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
    0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

inline constexpr std::array<uint8_t, 16> bits_ac_chroma = {
    0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77,
};
inline constexpr std::array<uint8_t, 162> val_ac_chroma = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21,
    0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91,
    0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34,
    0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38,
    0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78,
    0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
    0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
    0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2,
    0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
    0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

struct HuffTable {
  std::array<uint16_t, 256> code{};
  std::array<uint8_t, 256> size{};
};

inline HuffTable buildHuffTable(const std::array<uint8_t, 16>& bits, const uint8_t* vals) {
  HuffTable table;
  uint16_t code = 0;
  size_t index = 0;
  for (uint8_t len = 1; len <= 16; len++) {
    for (uint8_t count = 0; count < bits[len - 1]; count++) {
      uint8_t sym = vals[index++];
      table.code[sym] = code++;
      table.size[sym] = len;
    }
    code <<= 1;
  }
  return table;
}

struct Tables {
  HuffTable dc_luma;
  HuffTable dc_chroma;
  HuffTable ac_luma;
  HuffTable ac_chroma;

  Tables()
      : dc_luma(buildHuffTable(bits_dc_luma, val_dc_luma.data())),
        dc_chroma(buildHuffTable(bits_dc_chroma, val_dc_chroma.data())),
        ac_luma(buildHuffTable(bits_ac_luma, val_ac_luma.data())),
        ac_chroma(buildHuffTable(bits_ac_chroma, val_ac_chroma.data())) {}
};

inline const Tables& huffTables() {
  static const Tables tables;
  return tables;
}

struct BitWriter {
  std::vector<uint8_t>& out;
  uint32_t buffer = 0;
  int bits = 0;

  void writeBits(uint16_t value, int length) {
    buffer = (buffer << length) | (static_cast<uint32_t>(value) & ((1u << length) - 1u));
    bits += length;
    while (bits >= 8) {
      bits -= 8;
      uint8_t byte = static_cast<uint8_t>((buffer >> bits) & 0xffu);
      out.push_back(byte);
      if (byte == 0xffu) out.push_back(0x00u);
    }
  }

  void flush() {
    if (bits > 0) {
      int pad = 8 - bits;
      writeBits(static_cast<uint16_t>((1u << pad) - 1u), pad);
    }
  }
};

inline void append16(std::vector<uint8_t>& out, uint16_t value) {
  out.push_back(static_cast<uint8_t>((value >> 8) & 0xffu));
  out.push_back(static_cast<uint8_t>(value & 0xffu));
}

inline void writeDqt(std::vector<uint8_t>& out, uint8_t id, const std::array<uint8_t, 64>& natural) {
  out.push_back(0xffu);
  out.push_back(0xdbu);
  append16(out, 67);
  out.push_back(id);
  for (size_t i = 0; i < 64; i++) out.push_back(natural[zigzag[i]]);
}

inline void writeDht(std::vector<uint8_t>& out, uint8_t tc_th, const std::array<uint8_t, 16>& bits,
                     const uint8_t* vals, size_t val_count) {
  out.push_back(0xffu);
  out.push_back(0xc4u);
  append16(out, static_cast<uint16_t>(19 + val_count));
  out.push_back(tc_th);
  out.insert(out.end(), bits.begin(), bits.end());
  out.insert(out.end(), vals, vals + val_count);
}

inline std::array<uint8_t, 64> scaleQuantTable(const std::array<uint8_t, 64>& base, int quality) {
  int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
  std::array<uint8_t, 64> out{};
  for (size_t i = 0; i < 64; i++) {
    int value = (static_cast<int>(base[i]) * scale + 50) / 100;
    out[i] = static_cast<uint8_t>(std::clamp(value, 1, 255));
  }
  return out;
}

inline std::array<float, 64> buildInvQuant(const std::array<uint8_t, 64>& quant) {
  std::array<float, 64> inv{};
  for (size_t row = 0; row < 8; row++) {
    for (size_t col = 0; col < 8; col++) {
      size_t idx = row * 8 + col;
      inv[idx] = 1.0f / (8.0f * aan_scale[row] * aan_scale[col] * static_cast<float>(quant[idx]));
    }
  }
  return inv;
}

inline void fdct8x8(std::array<float, 64>& block) {
  for (size_t row = 0; row < 8; row++) {
    float* d = block.data() + row * 8;
    float tmp0 = d[0] + d[7];
    float tmp7 = d[0] - d[7];
    float tmp1 = d[1] + d[6];
    float tmp6 = d[1] - d[6];
    float tmp2 = d[2] + d[5];
    float tmp5 = d[2] - d[5];
    float tmp3 = d[3] + d[4];
    float tmp4 = d[3] - d[4];

    float tmp10 = tmp0 + tmp3;
    float tmp13 = tmp0 - tmp3;
    float tmp11 = tmp1 + tmp2;
    float tmp12 = tmp1 - tmp2;

    d[0] = tmp10 + tmp11;
    d[4] = tmp10 - tmp11;

    float z1 = (tmp12 + tmp13) * 0.707106781f;
    d[2] = tmp13 + z1;
    d[6] = tmp13 - z1;

    tmp10 = tmp4 + tmp5;
    tmp11 = tmp5 + tmp6;
    tmp12 = tmp6 + tmp7;

    float z5 = (tmp10 - tmp12) * 0.382683433f;
    float z2 = 0.541196100f * tmp10 + z5;
    float z4 = 1.306562965f * tmp12 + z5;
    float z3 = tmp11 * 0.707106781f;

    float z11 = tmp7 + z3;
    float z13 = tmp7 - z3;

    d[5] = z13 + z2;
    d[3] = z13 - z2;
    d[1] = z11 + z4;
    d[7] = z11 - z4;
  }

  for (size_t col = 0; col < 8; col++) {
    float* d = block.data() + col;
    float tmp0 = d[0] + d[56];
    float tmp7 = d[0] - d[56];
    float tmp1 = d[8] + d[48];
    float tmp6 = d[8] - d[48];
    float tmp2 = d[16] + d[40];
    float tmp5 = d[16] - d[40];
    float tmp3 = d[24] + d[32];
    float tmp4 = d[24] - d[32];

    float tmp10 = tmp0 + tmp3;
    float tmp13 = tmp0 - tmp3;
    float tmp11 = tmp1 + tmp2;
    float tmp12 = tmp1 - tmp2;

    d[0] = tmp10 + tmp11;
    d[32] = tmp10 - tmp11;

    float z1 = (tmp12 + tmp13) * 0.707106781f;
    d[16] = tmp13 + z1;
    d[48] = tmp13 - z1;

    tmp10 = tmp4 + tmp5;
    tmp11 = tmp5 + tmp6;
    tmp12 = tmp6 + tmp7;

    float z5 = (tmp10 - tmp12) * 0.382683433f;
    float z2 = 0.541196100f * tmp10 + z5;
    float z4 = 1.306562965f * tmp12 + z5;
    float z3 = tmp11 * 0.707106781f;

    float z11 = tmp7 + z3;
    float z13 = tmp7 - z3;

    d[40] = z13 + z2;
    d[24] = z13 - z2;
    d[8] = z11 + z4;
    d[56] = z11 - z4;
  }
}

inline int bitCategory(int value) {
  int abs_val = value < 0 ? -value : value;
  int category = 0;
  while (abs_val > 0) {
    category++;
    abs_val >>= 1;
  }
  return category;
}

inline uint16_t encodeBitsValue(int value, int category) {
  if (value >= 0) return static_cast<uint16_t>(value);
  return static_cast<uint16_t>(value + (1 << category) - 1);
}

inline void encodeBlock(std::array<float, 64>& block, const std::array<float, 64>& inv_quant,
                        const HuffTable& dc_table, const HuffTable& ac_table, int& prev_dc,
                        BitWriter& writer) {
  fdct8x8(block);

  std::array<int, 64> coeff{};
  for (size_t i = 0; i < 64; i++) {
    coeff[i] = static_cast<int>(std::lround(block[i] * inv_quant[i]));
  }

  int dc = std::clamp(coeff[0], -1024, 1023);
  int diff = dc - prev_dc;
  prev_dc = dc;

  int dc_cat = bitCategory(diff);
  writer.writeBits(dc_table.code[dc_cat], dc_table.size[dc_cat]);
  if (dc_cat > 0) writer.writeBits(encodeBitsValue(diff, dc_cat), dc_cat);

  int zero_run = 0;
  for (size_t i = 1; i < 64; i++) {
    int ac = std::clamp(coeff[zigzag[i]], -1023, 1023);
    if (ac == 0) {
      zero_run++;
      continue;
    }
    while (zero_run >= 16) {
      writer.writeBits(ac_table.code[0xf0u], ac_table.size[0xf0u]);
      zero_run -= 16;
    }
    int ac_cat = bitCategory(ac);
    uint8_t sym = static_cast<uint8_t>((zero_run << 4) | ac_cat);
    writer.writeBits(ac_table.code[sym], ac_table.size[sym]);
    writer.writeBits(encodeBitsValue(ac, ac_cat), ac_cat);
    zero_run = 0;
  }

  if (zero_run > 0) writer.writeBits(ac_table.code[0x00u], ac_table.size[0x00u]);
}

inline void sampleRgb(const FrameView& view, int x, int y, float& r, float& g, float& b) {
  int cx = std::min(x, view.width - 1);
  int cy = std::min(y, view.height - 1);
  const uint8_t* p = view.data + static_cast<size_t>(cy) * static_cast<size_t>(view.stride) +
                     static_cast<size_t>(cx) * 4u;
  if (view.format == PixelFormat::BGRA) {
    b = static_cast<float>(p[0]);
    g = static_cast<float>(p[1]);
    r = static_cast<float>(p[2]);
  } else {
    r = static_cast<float>(p[1]);
    g = static_cast<float>(p[2]);
    b = static_cast<float>(p[3]);
  }
}

inline std::vector<uint8_t> encodeFrameJpeg(const FrameView& view, int quality) {
  const auto luma_q = scaleQuantTable(std_luma_quant, quality);
  const auto chroma_q = scaleQuantTable(std_chroma_quant, quality);
  const auto inv_luma = buildInvQuant(luma_q);
  const auto inv_chroma = buildInvQuant(chroma_q);
  const Tables& tables = huffTables();

  std::vector<uint8_t> out;
  out.reserve(static_cast<size_t>(view.width) * static_cast<size_t>(view.height) / 4u + 1024u);

  out.push_back(0xffu);
  out.push_back(0xd8u);

  static constexpr uint8_t app0[] = {
      0xffu, 0xe0u, 0x00u, 0x10u, 'J', 'F', 'I', 'F', 0x00u,
      0x01u, 0x01u, 0x00u, 0x00u, 0x01u, 0x00u, 0x01u, 0x00u, 0x00u,
  };
  out.insert(out.end(), std::begin(app0), std::end(app0));

  writeDqt(out, 0, luma_q);
  writeDqt(out, 1, chroma_q);

  out.push_back(0xffu);
  out.push_back(0xc0u);
  append16(out, 17);
  out.push_back(8);
  append16(out, static_cast<uint16_t>(view.height));
  append16(out, static_cast<uint16_t>(view.width));
  out.push_back(3);
  out.push_back(1);
  out.push_back(0x22u);
  out.push_back(0);
  out.push_back(2);
  out.push_back(0x11u);
  out.push_back(1);
  out.push_back(3);
  out.push_back(0x11u);
  out.push_back(1);

  writeDht(out, 0x00u, bits_dc_luma, val_dc_luma.data(), val_dc_luma.size());
  writeDht(out, 0x10u, bits_ac_luma, val_ac_luma.data(), val_ac_luma.size());
  writeDht(out, 0x01u, bits_dc_chroma, val_dc_chroma.data(), val_dc_chroma.size());
  writeDht(out, 0x11u, bits_ac_chroma, val_ac_chroma.data(), val_ac_chroma.size());

  out.push_back(0xffu);
  out.push_back(0xdau);
  append16(out, 12);
  out.push_back(3);
  out.push_back(1);
  out.push_back(0x00u);
  out.push_back(2);
  out.push_back(0x11u);
  out.push_back(3);
  out.push_back(0x11u);
  out.push_back(0);
  out.push_back(63);
  out.push_back(0);

  BitWriter writer{out};
  int prev_y = 0;
  int prev_cb = 0;
  int prev_cr = 0;

  std::array<float, 256> mcu_r{};
  std::array<float, 256> mcu_g{};
  std::array<float, 256> mcu_b{};
  std::array<float, 64> block{};

  for (int by = 0; by < view.height; by += 16) {
    for (int bx = 0; bx < view.width; bx += 16) {
      for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
          size_t idx = static_cast<size_t>(y * 16 + x);
          sampleRgb(view, bx + x, by + y, mcu_r[idx], mcu_g[idx], mcu_b[idx]);
        }
      }

      for (int sub_y = 0; sub_y < 2; sub_y++) {
        for (int sub_x = 0; sub_x < 2; sub_x++) {
          for (int y = 0; y < 8; y++) {
            for (int x = 0; x < 8; x++) {
              size_t idx = static_cast<size_t>((sub_y * 8 + y) * 16 + (sub_x * 8 + x));
              block[static_cast<size_t>(y * 8 + x)] =
                  0.299f * mcu_r[idx] + 0.587f * mcu_g[idx] + 0.114f * mcu_b[idx] - 128.0f;
            }
          }
          encodeBlock(block, inv_luma, tables.dc_luma, tables.ac_luma, prev_y, writer);
        }
      }

      for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
          size_t i00 = static_cast<size_t>((y * 2) * 16 + (x * 2));
          size_t i01 = i00 + 1u;
          size_t i10 = i00 + 16u;
          size_t i11 = i10 + 1u;
          float r = 0.25f * (mcu_r[i00] + mcu_r[i01] + mcu_r[i10] + mcu_r[i11]);
          float g = 0.25f * (mcu_g[i00] + mcu_g[i01] + mcu_g[i10] + mcu_g[i11]);
          float b = 0.25f * (mcu_b[i00] + mcu_b[i01] + mcu_b[i10] + mcu_b[i11]);
          block[static_cast<size_t>(y * 8 + x)] = -0.168736f * r - 0.331264f * g + 0.5f * b;
        }
      }
      encodeBlock(block, inv_chroma, tables.dc_chroma, tables.ac_chroma, prev_cb, writer);

      for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
          size_t i00 = static_cast<size_t>((y * 2) * 16 + (x * 2));
          size_t i01 = i00 + 1u;
          size_t i10 = i00 + 16u;
          size_t i11 = i10 + 1u;
          float r = 0.25f * (mcu_r[i00] + mcu_r[i01] + mcu_r[i10] + mcu_r[i11]);
          float g = 0.25f * (mcu_g[i00] + mcu_g[i01] + mcu_g[i10] + mcu_g[i11]);
          float b = 0.25f * (mcu_b[i00] + mcu_b[i01] + mcu_b[i10] + mcu_b[i11]);
          block[static_cast<size_t>(y * 8 + x)] = 0.5f * r - 0.418688f * g - 0.081312f * b;
        }
      }
      encodeBlock(block, inv_chroma, tables.dc_chroma, tables.ac_chroma, prev_cr, writer);
    }
  }

  writer.flush();
  out.push_back(0xffu);
  out.push_back(0xd9u);
  return out;
}

}

/// Encode a BGRA or ARGB frame as a baseline JFIF 4:2:0 JPEG within max_bytes.
inline JpegEncodeResult encodeBoundedJpeg(const FrameView& view,
                                          int quality = default_jpeg_quality,
                                          size_t max_bytes = 8u * 1024u * 1024u) {
  JpegEncodeResult result;
  if (!view.data || view.x != 0 || view.y != 0 || view.width <= 0 || view.height <= 0 ||
      view.width > 65535 || view.height > 65535 || view.stride < view.width * 4 ||
      (view.format != PixelFormat::BGRA && view.format != PixelFormat::ARGB) || max_bytes < 1024u) {
    result.error = "unsupported screenshot frame";
    return result;
  }
  if (quality < min_jpeg_quality || quality > max_jpeg_quality) {
    result.error = "invalid JPEG quality";
    return result;
  }

  std::vector<uint8_t> jpeg = jpeg_detail::encodeFrameJpeg(view, quality);
  if (jpeg.size() <= max_bytes) {
    result.state = JpegEncodeState::encoded;
    result.width = view.width;
    result.height = view.height;
    result.jpeg = std::move(jpeg);
    return result;
  }

  const int min_w = std::min(view.width, min_frame_width);
  const int min_h = std::min(view.height, min_frame_height);
  int dst_w = view.width;
  int dst_h = view.height;
  size_t last_size = jpeg.size();

  for (int attempt = 0; attempt < 4 && (dst_w > min_w || dst_h > min_h); attempt++) {
    double ratio =
        std::sqrt((static_cast<double>(max_bytes) * 0.85) / static_cast<double>(last_size));
    ratio = std::clamp(ratio, 0.35, 0.85);
    int next_w = std::max(min_w, (static_cast<int>(std::floor(dst_w * ratio)) / 2) * 2);
    int next_h = std::max(min_h, (static_cast<int>(std::floor(dst_h * ratio)) / 2) * 2);
    if (next_w == dst_w && next_h == dst_h) {
      next_w = std::max(min_w, dst_w - 2);
      next_h = std::max(min_h, dst_h - 2);
    }
    if (next_w == dst_w && next_h == dst_h) break;
    dst_w = next_w;
    dst_h = next_h;

    std::vector<uint8_t> scaled(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u);
    scaleRgbaFrame(view.data, view.stride, view.width, view.height, scaled.data(), dst_w * 4, dst_w,
                   dst_h);
    FrameView scaled_view{scaled.data(), dst_w * 4, dst_w, dst_h, view.format};
    jpeg = jpeg_detail::encodeFrameJpeg(scaled_view, quality);
    last_size = jpeg.size();
    if (jpeg.size() <= max_bytes) {
      result.state = JpegEncodeState::encoded_scaled;
      result.width = dst_w;
      result.height = dst_h;
      result.jpeg = std::move(jpeg);
      return result;
    }
  }

  result.error = max_bytes == 8u * 1024u * 1024u
                     ? "JPEG output exceeds 8 MiB"
                     : ("JPEG output exceeds " + std::to_string(max_bytes) + " bytes");
  return result;
}

}
