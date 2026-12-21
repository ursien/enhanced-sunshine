/**
 * @file src/split/probe_cache.h
 * @brief Adapter-keyed encoder probe cache for split-source fast startup (Hydra patch 0006).
 *
 * `split::source` processes are spawned on demand for each session or display transition. Running
 * the full 10-entry `video::probe_encoders()` matrix on every launch costs 14-19 s on modern GPUs
 * and MttVDD indirect displays. This cache persists the validated encoder selection and codec
 * capability bitmasks keyed by DXGI adapter LUID, vendor/device ID, UMD driver version, Sunshine
 * build identity, and encoder configuration so subsequent source launches restore capabilities in
 * < 1 ms, while any hardware/driver/config/build change or runtime capture failure invalidates and
 * re-probes automatically.
 */
#pragma once

// standard includes
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace split::probe_cache {
  constexpr std::uint32_t SCHEMA_VERSION = 1;

  /// Hardware + driver identity of a target DXGI adapter.
  struct adapter_identity_t {
    std::uint64_t luid = 0;  ///< Packed DXGI AdapterLuid `(HighPart << 32) | LowPart`.
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
    std::uint64_t driver_version = 0;  ///< UMD driver version from `CheckInterfaceSupport`.

    bool operator==(const adapter_identity_t &) const = default;
  };

  /// Complete identity key governing whether a cached probe entry is valid.
  struct cache_key_t {
    std::string build_version;
    std::uint64_t adapter_luid = 0;
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
    std::uint64_t driver_version = 0;
    std::string requested_encoder;
    int requested_hevc_mode = 0;
    int requested_av1_mode = 0;
    bool force_video_header_replace = false;
    int nvenc_preset = 0;

    bool operator==(const cache_key_t &) const = default;
  };

  /// Cached result of a successful `video::probe_encoders()` run on one adapter.
  struct cache_entry_t {
    std::uint32_t schema_version = SCHEMA_VERSION;
    cache_key_t key;
    std::string chosen_encoder_name;
    std::uint32_t h264_flags = 0;
    std::uint32_t hevc_flags = 0;
    std::uint32_t av1_flags = 0;
    int active_hevc_mode = 0;
    int active_av1_mode = 0;
    bool ref_frames_invalidation = false;

    bool operator==(const cache_entry_t &) const = default;
  };

  /// Build the cache key for the current Sunshine build and video configuration on `adapter`.
  cache_key_t make_key(const adapter_identity_t &adapter);

  /// Compute the adapter-keyed cache file path beside `log_file` (shared across `vd-workers\slotN`
  /// when running under Hydra's worker root). Returns an empty path if `log_file` is empty or
  /// `adapter_luid == 0`.
  std::filesystem::path cache_path_for(const std::filesystem::path &log_file, std::uint64_t adapter_luid);

  /// Query the DXGI adapter LUID, PCI IDs, and UMD driver version backing `(adapter_name,
  /// mapped_output_name)` without creating a D3D11 device or running Desktop Duplication.
  std::optional<adapter_identity_t> query_adapter_identity(
    const std::string &adapter_name,
    const std::string &mapped_output_name
  );

  /// Serialize a cache entry to JSON.
  std::string serialize(const cache_entry_t &entry);

  /// Deserialize and structurally validate a cache entry from JSON (`std::nullopt` on any error).
  std::optional<cache_entry_t> deserialize(std::string_view text);

  /// Load and validate a cache entry from `path`, returning `std::nullopt` on missing/corrupt file
  /// or any key mismatch.
  std::optional<cache_entry_t> load(const std::filesystem::path &path, const cache_key_t &expected_key);

  /// Atomically write `entry` to `path` via a per-process/thread temporary file + replace.
  bool save(const std::filesystem::path &path, const cache_entry_t &entry);

  /// Remove the cache file at `path` (idempotent; returns `true` when deleted or already absent).
  bool invalidate(const std::filesystem::path &path);
}  // namespace split::probe_cache
