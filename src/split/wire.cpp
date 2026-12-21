/**
 * @file src/split/wire.cpp
 * @brief Framing and messages for the endpoint/source split.
 */
// standard includes
#include <cstring>
#include <functional>
#include <utility>

// platform includes
// winsock2.h must come before windows.h
#include <winsock2.h>
#include <windows.h>

// local includes
#include "wire.h"

namespace split::wire {

  bool overlapped_io(void *handle, void *event, const std::function<BOOL(OVERLAPPED *)> &start, unsigned long &transferred) {
    OVERLAPPED ov {};
    ov.hEvent = (HANDLE) event;
    if (!start(&ov) && GetLastError() != ERROR_IO_PENDING) {
      return false;
    }
    DWORD n = 0;
    if (!GetOverlappedResult((HANDLE) handle, &ov, &n, TRUE)) {
      return false;
    }
    transferred = n;
    return true;
  }

  link_t::link_t(void *handle, bool server_end):
      handle_ {handle},
      server_end_ {server_end},
      read_event_ {CreateEventW(nullptr, TRUE, FALSE, nullptr)},
      write_event_ {CreateEventW(nullptr, TRUE, FALSE, nullptr)} {
    writer_ = std::thread {&link_t::write_loop, this};
  }

  link_t::~link_t() {
    close();
    writer_.join();
    CloseHandle((HANDLE) handle_);
    CloseHandle((HANDLE) read_event_);
    CloseHandle((HANDLE) write_event_);
  }

  void link_t::close() {
    {
      std::lock_guard lg {lock_};
      if (closed_) {
        return;
      }
      closed_ = true;
      queue_.clear();
    }
    cv_.notify_all();
    // Ends I/O in progress on this handle from any thread. A server end is also disconnected, so a
    // read or write that starts after this fails at once instead of waiting for a peer.
    CancelIoEx((HANDLE) handle_, nullptr);
    if (server_end_) {
      DisconnectNamedPipe((HANDLE) handle_);
    }
  }

  void link_t::finish() {
    {
      std::lock_guard lg {lock_};
      finishing_ = true;
    }
    cv_.notify_all();
  }

  bool link_t::read_exact(void *dst, std::size_t size) {
    auto p = (std::uint8_t *) dst;
    while (size) {
      unsigned long got = 0;
      auto read = [&](OVERLAPPED *ov) {
        return ReadFile((HANDLE) handle_, p, (DWORD) size, nullptr, ov);
      };
      if (!overlapped_io(handle_, read_event_, read, got) || got == 0) {
        return false;
      }
      p += got;
      size -= got;
    }
    return true;
  }

  bool link_t::write_all(const void *src, std::size_t size) {
    auto p = (const std::uint8_t *) src;
    while (size) {
      unsigned long put = 0;
      auto write = [&](OVERLAPPED *ov) {
        return WriteFile((HANDLE) handle_, p, (DWORD) size, nullptr, ov);
      };
      if (!overlapped_io(handle_, write_event_, write, put)) {
        return false;
      }
      p += put;
      size -= put;
    }
    return true;
  }

  void link_t::write_loop() {
    while (true) {
      std::vector<std::uint8_t> bytes;
      {
        std::unique_lock ul {lock_};
        cv_.wait(ul, [this] {
          return closed_ || finishing_ || !queue_.empty();
        });
        if (closed_) {
          return;
        }
        if (queue_.empty()) {
          // finishing_: everything is written. FlushFileBuffers returns once the peer has read it.
          closed_ = true;
          ul.unlock();
          if (server_end_) {
            FlushFileBuffers((HANDLE) handle_);
            CancelIoEx((HANDLE) handle_, nullptr);
            DisconnectNamedPipe((HANDLE) handle_);
          }
          return;
        }
        bytes = std::move(queue_.front());
        queue_.pop_front();
      }
      if (!write_all(bytes.data(), bytes.size())) {
        {
          std::lock_guard lg {lock_};
          closed_ = true;
          queue_.clear();
        }
        // Cancel any pending overlapped ConnectNamedPipe/ReadFile on a server end (e.g. released
        // before a source connected) so the reader thread exits instead of leaking.
        if (server_end_) {
          CancelIoEx((HANDLE) handle_, nullptr);
          DisconnectNamedPipe((HANDLE) handle_);
        }
        return;
      }
    }
  }

  bool link_t::send(msg_e type, const void *data, std::size_t size) {
    std::vector<std::uint8_t> bytes(8 + size);
    const std::uint32_t head[2] {(std::uint32_t) type, (std::uint32_t) size};
    std::memcpy(bytes.data(), head, sizeof(head));
    if (size) {
      std::memcpy(bytes.data() + 8, data, size);
    }
    {
      std::lock_guard lg {lock_};
      if (closed_ || finishing_) {
        return false;
      }
      queue_.push_back(std::move(bytes));
    }
    cv_.notify_one();
    return true;
  }

  std::optional<frame_t> link_t::recv() {
    std::uint32_t head[2];
    if (!read_exact(head, sizeof(head)) || head[1] > MAX_PAYLOAD) {
      return std::nullopt;
    }
    frame_t frame {(msg_e) head[0], std::vector<std::uint8_t>(head[1])};
    if (head[1] && !read_exact(frame.payload.data(), head[1])) {
      return std::nullopt;
    }
    return frame;
  }

  bool link_t::accept(unsigned long *error) {
    OVERLAPPED ov {};
    ov.hEvent = (HANDLE) read_event_;
    ResetEvent(ov.hEvent);
    bool connected = false;
    DWORD err = ERROR_SUCCESS;
    {
      std::lock_guard lg {lock_};
      if (closed_) {
        if (error) {
          *error = ERROR_OPERATION_ABORTED;
        }
        return false;
      }
      connected = ConnectNamedPipe((HANDLE) handle_, &ov) != 0;
      if (!connected) {
        err = GetLastError();
      }
    }
    if (connected || err == ERROR_PIPE_CONNECTED) {
      return true;
    }
    if (err == ERROR_IO_PENDING) {
      DWORD unused = 0;
      if (GetOverlappedResult((HANDLE) handle_, &ov, &unused, TRUE)) {
        return true;
      }
      err = GetLastError();
    }
    if (error) {
      *error = err;
    }
    return false;
  }

  namespace {
    struct start_fixed_t {
      std::uint32_t run;
      video::config_t video;
      std::int32_t audio_packet_duration;
      std::int32_t audio_channels;
      std::int32_t audio_mask;
      audio::stream_params_t audio_custom;
      std::uint32_t audio_flags;
    };

    void put_string(std::vector<std::uint8_t> &out, std::string_view s) {
      const auto n = (std::uint32_t) s.size();
      const auto at = out.size();
      out.resize(at + sizeof(n) + s.size());
      std::memcpy(out.data() + at, &n, sizeof(n));
      std::memcpy(out.data() + at + sizeof(n), s.data(), s.size());
    }

    bool get_string(const std::uint8_t *&p, const std::uint8_t *end, std::string &s) {
      std::uint32_t n;
      if ((std::size_t) (end - p) < sizeof(n)) {
        return false;
      }
      std::memcpy(&n, p, sizeof(n));
      p += sizeof(n);
      if ((std::size_t) (end - p) < n) {
        return false;
      }
      s.assign((const char *) p, n);
      p += n;
      return true;
    }
  }  // namespace

  std::vector<std::uint8_t> encode(const start_t &start) {
    start_fixed_t fixed {
      start.run,
      start.video,
      start.audio_packet_duration,
      start.audio_channels,
      start.audio_mask,
      start.audio_custom,
      start.audio_flags,
    };
    std::vector<std::uint8_t> out(sizeof(fixed) + start.input_session_id.size());
    std::memcpy(out.data(), &fixed, sizeof(fixed));
    std::memcpy(out.data() + sizeof(fixed), start.input_session_id.data(), start.input_session_id.size());
    return out;
  }

  std::optional<start_t> decode_start(const std::vector<std::uint8_t> &payload) {
    auto fixed = pod_prefix<start_fixed_t>(payload);
    if (!fixed) {
      return std::nullopt;
    }
    return start_t {
      fixed->run,
      fixed->video,
      fixed->audio_packet_duration,
      fixed->audio_channels,
      fixed->audio_mask,
      fixed->audio_custom,
      fixed->audio_flags,
      std::string(payload.begin() + sizeof(start_fixed_t), payload.end()),
    };
  }

  std::vector<std::uint8_t> encode(const target_t &target) {
    std::vector<std::uint8_t> out;
    put_string(out, target.output_name);
    put_string(out, target.adapter_name);
    return out;
  }

  std::optional<target_t> decode_target(const std::uint8_t *data, std::size_t size) {
    const std::uint8_t *p = data;
    const std::uint8_t *end = data + size;
    target_t target;
    if (!get_string(p, end, target.output_name) || !get_string(p, end, target.adapter_name) || p != end) {
      return std::nullopt;
    }
    return target;
  }

  audio::config_t audio_config(const start_t &start) {
    audio::config_t config {};
    config.packetDuration = start.audio_packet_duration;
    config.channels = start.audio_channels;
    config.mask = start.audio_mask;
    config.customStreamParams = start.audio_custom;
    config.flags = std::bitset<audio::config_t::MAX_FLAGS>(start.audio_flags);
    return config;
  }

  std::vector<std::uint8_t> u64_and_text(std::uint64_t value, std::string_view text) {
    std::vector<std::uint8_t> out(sizeof(value) + text.size());
    std::memcpy(out.data(), &value, sizeof(value));
    std::memcpy(out.data() + sizeof(value), text.data(), text.size());
    return out;
  }
}  // namespace split::wire
