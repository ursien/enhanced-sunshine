/**
 * @file src/split/probe_cache.cpp
 * @brief Adapter-keyed encoder probe cache implementation (Hydra patch 0006).
 */
// standard includes
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
  // winsock2.h must come before windows.h
  #include <winsock2.h>
  #include <windows.h>
  #include <dxgi.h>
#endif

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "probe_cache.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/utility.h"
#ifdef _WIN32
  #include "src/platform/windows/utf_utils.h"
#endif

using namespace std::literals;

namespace split::probe_cache {
  namespace {
#ifdef _WIN32
    template<class T>
    void com_release(T *p) {
      if (p) {
        p->Release();
      }
    }
#endif

    std::string to_ascii_lower(std::string s) {
      std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return s;
    }

    bool is_hydra_slot_dir(const std::filesystem::path &dir) {
      const auto leaf = to_ascii_lower(dir.filename().string());
      if (leaf.size() <= 4 || leaf.compare(0, 4, "slot") != 0) {
        return false;
      }
      if (!std::all_of(leaf.begin() + 4, leaf.end(), [](unsigned char c) {
            return std::isdigit(c) != 0;
          })) {
        return false;
      }
      const auto parent_name = to_ascii_lower(dir.parent_path().filename().string());
      return parent_name == "vd-workers";
    }

    std::string hex_u64(std::uint64_t value) {
      char buf[17];
      std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
      return std::string {buf};
    }

    std::optional<std::string> read_file_shared(const std::filesystem::path &path) {
#ifdef _WIN32
      // Open with FILE_SHARE_DELETE so concurrent atomic MoveFileExW writers are never blocked.
      HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
      );
      if (h == INVALID_HANDLE_VALUE) {
        return std::nullopt;
      }
      LARGE_INTEGER size {};
      if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0 || size.QuadPart > (1LL << 20)) {
        CloseHandle(h);
        return std::nullopt;
      }
      std::string out(static_cast<std::size_t>(size.QuadPart), '\0');
      std::size_t total = 0;
      while (total < out.size()) {
        DWORD got = 0;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(out.size() - total, 65536));
        if (!ReadFile(h, out.data() + total, chunk, &got, nullptr) || got == 0) {
          CloseHandle(h);
          return std::nullopt;
        }
        total += got;
      }
      CloseHandle(h);
      return out;
#else
      std::ifstream in {path, std::ios::binary};
      if (!in) {
        return std::nullopt;
      }
      std::ostringstream ss;
      ss << in.rdbuf();
      if (!in.good() && !in.eof()) {
        return std::nullopt;
      }
      return ss.str();
#endif
    }
  }  // namespace

  cache_key_t make_key(const adapter_identity_t &adapter) {
    cache_key_t key;
    key.build_version = std::string {PROJECT_VERSION} + "+" + PROJECT_VERSION_COMMIT;
    key.adapter_luid = adapter.luid;
    key.vendor_id = adapter.vendor_id;
    key.device_id = adapter.device_id;
    key.driver_version = adapter.driver_version;
    key.requested_encoder = config::video.encoder;
    key.requested_hevc_mode = config::video.hevc_mode;
    key.requested_av1_mode = config::video.av1_mode;
    key.force_video_header_replace = config::sunshine.flags[config::flag::FORCE_VIDEO_HEADER_REPLACE];
    key.nvenc_preset = config::video.nv.quality_preset;
    return key;
  }

  std::filesystem::path cache_path_for(const std::filesystem::path &log_file, std::uint64_t adapter_luid) {
    if (log_file.empty() || adapter_luid == 0) {
      return {};
    }
    auto dir = log_file.parent_path();
    if (dir.empty()) {
      return {};
    }
    if (is_hydra_slot_dir(dir)) {
      dir = dir.parent_path();
    }
    return dir / ("encoder-probe-cache-" + hex_u64(adapter_luid) + ".json");
  }

  std::optional<adapter_identity_t> query_adapter_identity(
    const std::string &adapter_name,
    const std::string &mapped_output_name
  ) {
#ifdef _WIN32
    util::safe_ptr<IDXGIFactory1, com_release<IDXGIFactory1>> factory;
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, reinterpret_cast<void **>(&factory)))) {
      return std::nullopt;
    }

    const std::wstring wide_adapter = adapter_name.empty() ? std::wstring {} : utf_utils::from_utf8(adapter_name);
    const std::wstring wide_output = mapped_output_name.empty() ? std::wstring {} : utf_utils::from_utf8(mapped_output_name);

    for (UINT x = 0;; ++x) {
      IDXGIAdapter1 *adapter_raw = nullptr;
      if (FAILED(factory->EnumAdapters1(x, &adapter_raw))) {
        break;
      }
      util::safe_ptr<IDXGIAdapter1, com_release<IDXGIAdapter1>> adapter {adapter_raw};
      if (!adapter) {
        continue;
      }
      DXGI_ADAPTER_DESC1 adapter_desc {};
      if (FAILED(adapter->GetDesc1(&adapter_desc))) {
        continue;
      }
      if ((adapter_desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
        continue;
      }
      if (!wide_adapter.empty() && wide_adapter != adapter_desc.Description) {
        continue;
      }

      for (UINT y = 0;; ++y) {
        IDXGIOutput *output_raw = nullptr;
        if (FAILED(adapter->EnumOutputs(y, &output_raw))) {
          break;
        }
        util::safe_ptr<IDXGIOutput, com_release<IDXGIOutput>> output {output_raw};
        if (!output) {
          continue;
        }
        DXGI_OUTPUT_DESC out_desc {};
        if (FAILED(output->GetDesc(&out_desc))) {
          continue;
        }
        if (!wide_output.empty() && wide_output != out_desc.DeviceName) {
          continue;
        }
        if (!out_desc.AttachedToDesktop) {
          continue;
        }

        const std::uint64_t luid =
          (static_cast<std::uint64_t>(static_cast<std::uint32_t>(adapter_desc.AdapterLuid.HighPart)) << 32) |
          static_cast<std::uint64_t>(static_cast<std::uint32_t>(adapter_desc.AdapterLuid.LowPart));
        if (luid == 0) {
          return std::nullopt;
        }

        LARGE_INTEGER umd_ver {};
        std::uint64_t driver_version = 0;
        if (SUCCEEDED(adapter->CheckInterfaceSupport(IID_IDXGIDevice, &umd_ver))) {
          driver_version = static_cast<std::uint64_t>(umd_ver.QuadPart);
        }

        return adapter_identity_t {
          luid,
          static_cast<std::uint32_t>(adapter_desc.VendorId),
          static_cast<std::uint32_t>(adapter_desc.DeviceId),
          driver_version,
        };
      }
    }
    return std::nullopt;
#else
    (void) adapter_name;
    (void) mapped_output_name;
    return std::nullopt;
#endif
  }

  std::string serialize(const cache_entry_t &entry) {
    nlohmann::json j = {
      {"schema_version", entry.schema_version},
      {"build_version", entry.key.build_version},
      {"adapter_luid", entry.key.adapter_luid},
      {"vendor_id", entry.key.vendor_id},
      {"device_id", entry.key.device_id},
      {"driver_version", entry.key.driver_version},
      {"requested_encoder", entry.key.requested_encoder},
      {"requested_hevc_mode", entry.key.requested_hevc_mode},
      {"requested_av1_mode", entry.key.requested_av1_mode},
      {"force_video_header_replace", entry.key.force_video_header_replace},
      {"nvenc_preset", entry.key.nvenc_preset},
      {"chosen_encoder_name", entry.chosen_encoder_name},
      {"h264_flags", entry.h264_flags},
      {"hevc_flags", entry.hevc_flags},
      {"av1_flags", entry.av1_flags},
      {"active_hevc_mode", entry.active_hevc_mode},
      {"active_av1_mode", entry.active_av1_mode},
      {"ref_frames_invalidation", entry.ref_frames_invalidation},
    };
    return j.dump(2);
  }

  std::optional<cache_entry_t> deserialize(std::string_view text) {
    try {
      const auto j = nlohmann::json::parse(text.begin(), text.end());
      if (!j.is_object()) {
        return std::nullopt;
      }
      cache_entry_t entry;
      entry.schema_version = j.at("schema_version").get<std::uint32_t>();
      if (entry.schema_version != SCHEMA_VERSION) {
        return std::nullopt;
      }
      entry.key.build_version = j.at("build_version").get<std::string>();
      entry.key.adapter_luid = j.at("adapter_luid").get<std::uint64_t>();
      entry.key.vendor_id = j.at("vendor_id").get<std::uint32_t>();
      entry.key.device_id = j.at("device_id").get<std::uint32_t>();
      entry.key.driver_version = j.at("driver_version").get<std::uint64_t>();
      entry.key.requested_encoder = j.at("requested_encoder").get<std::string>();
      entry.key.requested_hevc_mode = j.at("requested_hevc_mode").get<int>();
      entry.key.requested_av1_mode = j.at("requested_av1_mode").get<int>();
      entry.key.force_video_header_replace = j.at("force_video_header_replace").get<bool>();
      entry.key.nvenc_preset = j.at("nvenc_preset").get<int>();
      entry.chosen_encoder_name = j.at("chosen_encoder_name").get<std::string>();
      entry.h264_flags = j.at("h264_flags").get<std::uint32_t>();
      entry.hevc_flags = j.at("hevc_flags").get<std::uint32_t>();
      entry.av1_flags = j.at("av1_flags").get<std::uint32_t>();
      entry.active_hevc_mode = j.at("active_hevc_mode").get<int>();
      entry.active_av1_mode = j.at("active_av1_mode").get<int>();
      entry.ref_frames_invalidation = j.at("ref_frames_invalidation").get<bool>();
      if (entry.key.adapter_luid == 0 || entry.chosen_encoder_name.empty()) {
        return std::nullopt;
      }
      return entry;
    } catch (...) {
      return std::nullopt;
    }
  }

  std::optional<cache_entry_t> load(const std::filesystem::path &path, const cache_key_t &expected_key) {
    if (path.empty() || expected_key.adapter_luid == 0) {
      return std::nullopt;
    }
    const auto text = read_file_shared(path);
    if (!text) {
      return std::nullopt;
    }
    auto entry = deserialize(*text);
    if (!entry || entry->key != expected_key) {
      return std::nullopt;
    }
    return entry;
  }

  bool save(const std::filesystem::path &path, const cache_entry_t &entry) {
    if (path.empty() || entry.key.adapter_luid == 0 || entry.chosen_encoder_name.empty()) {
      return false;
    }
    const auto payload = serialize(entry);
    std::ostringstream suffix;
#ifdef _WIN32
    suffix << '.' << GetCurrentProcessId() << '.' << GetCurrentThreadId() << ".tmp";
#else
    suffix << '.' << std::hash<std::thread::id> {}(std::this_thread::get_id()) << ".tmp";
#endif
    auto tmp = path;
    tmp += suffix.str();

#ifdef _WIN32
    HANDLE h = CreateFileW(
      tmp.c_str(),
      GENERIC_WRITE,
      0,
      nullptr,
      CREATE_ALWAYS,
      FILE_ATTRIBUTE_NORMAL,
      nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
      return false;
    }
    std::size_t written_total = 0;
    bool write_ok = true;
    while (written_total < payload.size()) {
      DWORD put = 0;
      const auto chunk = static_cast<DWORD>(std::min<std::size_t>(payload.size() - written_total, 65536));
      if (!WriteFile(h, payload.data() + written_total, chunk, &put, nullptr) || put == 0) {
        write_ok = false;
        break;
      }
      written_total += put;
    }
    if (write_ok) {
      FlushFileBuffers(h);
    }
    CloseHandle(h);
    if (!write_ok) {
      DeleteFileW(tmp.c_str());
      return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      DeleteFileW(tmp.c_str());
      return false;
    }
    return true;
#else
    std::ofstream out {tmp, std::ios::binary | std::ios::trunc};
    if (!out) {
      return false;
    }
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    out.flush();
    if (!out.good()) {
      out.close();
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      return false;
    }
    out.close();
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
    return true;
#endif
  }

  bool invalidate(const std::filesystem::path &path) {
    if (path.empty()) {
      return true;
    }
#ifdef _WIN32
    if (DeleteFileW(path.c_str())) {
      return true;
    }
    const DWORD err = GetLastError();
    return err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
#else
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return !ec;
#endif
  }
}  // namespace split::probe_cache
