#pragma once

#include "core/capture-source.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace relay::android {

/// Device path of the zerolang-verified row dirty mask kernel.
inline constexpr const char* kRowDirtyMask64Path = "/vercel/android60/lib/zerolang/row_dirty_mask64.bin";
/// SHA-256 of the pinned kernel blob. Empty keeps the C++ fallback, so an unpinned build never runs loaded code.
inline constexpr const char* kPinnedRowDirtyMask64Sha256 =
    "4d78a01c4b82bdd67dbccd432bcb6a6fb4fd7e10b6f840a03a0953493fab8d42";

/** Largest blob the loader accepts: one 4096-byte page of leaf code. */
inline constexpr uint64_t kRowDirtyMask64MaxBytes = 4096;

/// Pure kernel ABI: bit k is set when a byte in [64k, min(64k + 63, (nbytes & ~15) - 1)] differs.
using RowDirtyMask64Fn = uint64_t (*)(const uint8_t* a, const uint8_t* b, uint64_t nbytes);

/** Reference implementation of the kernel ABI: NEON on aarch64, portable scalar elsewhere. */
uint64_t row_dirty_mask64_fallback(const uint8_t* a, const uint8_t* b, uint64_t nbytes);

/// Lowercase hex SHA-256 of a byte range, for pinning and verifying kernel blobs.
std::string sha256Hex(const uint8_t* data, size_t size);

/** How the row dirty mask kernel is located and accepted. */
struct KernelLoadOptions {
  std::string path = kRowDirtyMask64Path;
  /// Pinned digest; empty rejects every blob unless a sidecar digest is explicitly allowed.
  std::string expected_sha256 = kPinnedRowDirtyMask64Sha256;
  /// Requires a root-owned, non group or world writable blob on Linux.
  bool require_root_owned = true;
  /// Accepts a `<path>.sha256` sidecar digest when no pinned digest is set. Off by default, so loading fails closed.
  bool allow_sha256_sidecar = false;
  /// Maps and calls the blob on aarch64; false still verifies the digest but keeps the C++ fallback.
  bool enable_execution = true;
  /// Writes one diagnostic line to stderr when the kernel falls back.
  bool log_errors = true;
};

/** Reads and hashes a kernel blob under the hardened loader rules without mapping or calling it. */
bool loadRowDirtyMask64Blob(const KernelLoadOptions& options, std::vector<uint8_t>& bytes, std::string& sha_hex,
                            std::string& error);

/// True only for exactly 64 hexadecimal characters.
bool validSha256Hex(const std::string& text);

/** Owns the optional jit-mapped kernel and falls back to the reference implementation on any rejection. */
class ZeroLangDirtyKernel {
 public:
  explicit ZeroLangDirtyKernel(KernelLoadOptions options = {});
  ~ZeroLangDirtyKernel();
  ZeroLangDirtyKernel(const ZeroLangDirtyKernel&) = delete;
  ZeroLangDirtyKernel& operator=(const ZeroLangDirtyKernel&) = delete;

  /// The verified kernel when one loaded, otherwise the reference implementation.
  RowDirtyMask64Fn function() const { return function_; }
  bool verified() const { return function_ != &row_dirty_mask64_fallback; }
  const char* mode() const { return verified() ? "zerolang-neon" : "cpp-fallback"; }
  size_t kernelBytes() const { return kernel_bytes_; }
  const std::string& kernelSha256() const { return kernel_sha256_; }
  const std::string& error() const { return error_; }

 private:
  void* mapping_ = nullptr;
  size_t mapping_bytes_ = 0;
  RowDirtyMask64Fn function_ = &row_dirty_mask64_fallback;
  size_t kernel_bytes_ = 0;
  std::string kernel_sha256_;
  std::string error_;
};

/** Damage counters published to /metrics; frames_since_dirty is the deterministic UI-settled signal. */
struct DamageStats {
  uint64_t frames_total = 0;
  uint64_t frames_partial = 0;
  uint64_t frames_full = 0;
  uint64_t frames_since_dirty = 0;
  int last_dirty_mbs = 0;
  int total_mbs = 0;
  double last_dirty_pct = 0.0;
  int64_t last_diff_ns = 0;
  std::string kernel_mode = "cpp-fallback";
  size_t kernel_bytes = 0;
  std::string kernel_sha256;
  std::vector<DamageRect> last_rects;
};

/**
 * Diffs a ready frame against the front buffer, copies only the dirty 64-byte segments, and reports macroblock
 * damage. The front buffer equals the ready buffer byte for byte after every call, whatever the geometry.
 */
class AndroidDamageTracker {
 public:
  explicit AndroidDamageTracker(KernelLoadOptions options = {});
  AndroidDamageTracker(const AndroidDamageTracker&) = delete;
  AndroidDamageTracker& operator=(const AndroidDamageTracker&) = delete;

  /** Returns false when the caller must report the whole frame; out_rects is always cleared first. */
  bool diffAndCopy(std::vector<uint8_t>& front_buf, const std::vector<uint8_t>& ready_buf, int width, int height,
                   std::vector<DamageRect>& out_rects);
  /// Forces the next diffAndCopy() to sync and report a full frame.
  void reset();
  /// Publishes these stats to androidDamageTelemetry(); only the live capture stream opts in.
  void enableTelemetry();
  bool telemetryEnabled() const { return publish_telemetry_; }
  /// Test seam: replaces the loaded kernel, so the invalid-mask handling stays reachable.
  void setKernelFunctionForTest(RowDirtyMask64Fn function) { kernel_override_ = function; }
  DamageStats stats() const { return stats_; }

 private:
  void publish();

  ZeroLangDirtyKernel kernel_;
  DamageStats stats_;
  std::vector<uint8_t> band_dirty_;
  int columns_ = 0, bands_ = 0;
  size_t synced_bytes_ = 0;
  bool synced_ = false;
  bool publish_telemetry_ = false;
  RowDirtyMask64Fn kernel_override_ = nullptr;
};

/// Latest stats of the most recent tracker, for /metrics on the service thread.
DamageStats androidDamageTelemetry();

}  // namespace relay::android
