/**
 * @file src/split/wire.h
 * @brief Framing and messages for the endpoint/source split (Hydra patch 0006).
 *
 * Two byte streams exist, both local named pipes created by the Hydra service:
 *  - The attach channel (service <-> endpoint): ATTACH, DETACH, END, RETARGET from the service;
 *    SESSION_STARTED, SESSION_ENDED, SOURCE_LOST, STATE, SOURCE_STREAMING from the endpoint.
 *  - A source link (endpoint <-> one source): the encoded stream and its back channels.
 *
 * Every message is [u32 type][u32 length][payload], little-endian. A link carries one source for its
 * whole life; replacing the source is a new link, so no message needs a source id.
 * The contract is docs/design/sunshine-endpoint-source-split.md in Hydra.
 */
#pragma once

// standard includes
#include <array>
#include <bit>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

// local includes
#include "src/audio.h"
#include "src/video.h"

// The Windows OVERLAPPED struct, without pulling windows.h into every includer.
struct _OVERLAPPED;

namespace split::wire {

  enum class msg_e : std::uint32_t {
    // attach channel, service -> endpoint
    ATTACH = 1,  ///< u64 source link handle (server end, already in the endpoint), u64 epoch
    DETACH = 2,  ///< u64 epoch
    END = 3,  ///< utf-8 reason; the endpoint ends the client's session and exits
    RETARGET = 4,  ///< u64 epoch, u32 n, output_name, u32 m, adapter_name (empty = none)
    // attach channel, endpoint -> service
    SESSION_STARTED = 10,  ///< a client session started streaming
    SESSION_ENDED = 11,  ///< that session ended
    SOURCE_LOST = 12,  ///< u64 epoch, utf-8 reason: the attached source ended or broke
    STATE = 13,  ///< u64 epoch (0 = none), u8 session live, u8 listening
    SOURCE_STREAMING = 14,  ///< u64 epoch: the source's first IDR reached the client

    // source link, source -> endpoint
    HELLO = 20,  ///< caps_t
    VIDEO = 21,  ///< video_hdr_t + encoded frame (replacements already applied)
    AUDIO = 22,  ///< u32 run + opus packet
    HDR = 23,  ///< video::hdr_info_raw_t
    FEEDBACK = 24,  ///< platf::gamepad_feedback_msg_t
    STOPPED = 25,  ///< utf-8 reason: capture ended in the source
    // source link, endpoint -> source
    START = 30,  ///< start_t
    IDR = 31,  ///< empty
    RFI = 32,  ///< i64 first, i64 last, in the source's own frame numbers
    INPUT = 33,  ///< one decrypted input packet, as the client sent it
    STOP = 34,  ///< empty; the source resets input and stops capture
    RETARGET_SOURCE = 35,  ///< u32 n, output_name, u32 m, adapter_name
  };

  /// A payload above this is a broken peer, not a frame.
  constexpr std::uint32_t MAX_PAYLOAD = 64u << 20;

  /// What the source's encoder probe found. The endpoint answers serverinfo and RTSP with it.
  struct caps_t {
    std::int32_t active_hevc_mode;
    std::int32_t active_av1_mode;
    std::uint8_t ref_frames_invalidation;
    std::array<std::uint8_t, 3> yuv444;  ///< H.264, HEVC, AV1
  };

  struct video_hdr_t {
    std::uint32_t run;  ///< the START this frame belongs to
    std::int64_t frame_index;  ///< the source's frame number
    std::int64_t timestamp_ticks;  ///< steady_clock ticks, 0 = none; QPC-based, so shared across processes
    std::uint8_t is_idr;
    std::uint8_t after_ref_frame_invalidation;
  };

  /// What a source needs to serve the session that is live on the endpoint.
  struct start_t {
    std::uint32_t run;  ///< numbers this START; the source tags its frames and audio with it
    video::config_t video;
    std::int32_t audio_packet_duration;
    std::int32_t audio_channels;
    std::int32_t audio_mask;
    audio::stream_params_t audio_custom;
    std::uint32_t audio_flags;  ///< bitset of audio::config_t::flags_e
    std::string input_session_id;  ///< keeps the source's virtual devices tied to this client
  };

  struct target_t {
    std::string output_name;
    std::string adapter_name;  ///< empty = none
  };

  struct frame_t {
    msg_e type;
    std::vector<std::uint8_t> payload;
  };

  /**
   * @brief Run one overlapped operation and wait for it.
   *
   * @param handle The handle the operation runs on (opened or created with FILE_FLAG_OVERLAPPED).
   * @param event A manual-reset event owned by the calling thread.
   * @param start Starts the operation with the OVERLAPPED it is given (ReadFile, WriteFile, ConnectNamedPipe).
   * @param transferred Bytes transferred, on success.
   */
  bool overlapped_io(void *handle, void *event, const std::function<int(::_OVERLAPPED *)> &start, unsigned long &transferred);

  /**
   * @brief One end of a local duplex pipe.
   *
   * recv() runs on one reader thread. send() only queues: a writer thread owned by the link does the
   * blocking writes, in order, so no caller ever blocks on a peer that is slow to read (the endpoint
   * sends while holding its state lock, and a source link carries frames larger than a pipe buffer).
   *
   * The handle must be overlapped (FILE_FLAG_OVERLAPPED): Windows serializes all I/O on a synchronous
   * handle, so a read waiting for the peer would hold up every write on the same handle.
   */
  class link_t {
  public:
    /**
     * @param handle An open pipe handle; the link owns it.
     * @param server_end True for a pipe server end: close() disconnects the pipe, which ends a read
     *        or write in progress on either side and fails any later one at once.
     */
    link_t(void *handle, bool server_end);
    ~link_t();
    link_t(const link_t &) = delete;
    link_t &operator=(const link_t &) = delete;

    /// @return false once the link is closed or broken.
    bool send(msg_e type, const void *data = nullptr, std::size_t size = 0);

    bool send(msg_e type, const std::vector<std::uint8_t> &payload) {
      return send(type, payload.data(), payload.size());
    }

    /// @return nullopt once the link is closed or broken.
    std::optional<frame_t> recv();

    /**
     * @brief Wait for a client to connect on a server-end pipe, synchronized with link closure.
     *
     * Runs on the reader thread before recv() (reuses read_event_). Checks closed_ and issues
     * non-blocking overlapped ConnectNamedPipe under lock_ so a racing finish() or close() either
     * fails accept() immediately or cancels the queued ConnectNamedPipe IRP cleanly.
     *
     * @param error Optional Win32 error code on failure (ERROR_OPERATION_ABORTED if already closed).
     * @return true once connected, false if the link closed or ConnectNamedPipe failed.
     */
    bool accept(unsigned long *error = nullptr);

    /**
     * @brief Write what is queued, wait until the peer has read it, then disconnect (server end only).
     *
     * Used to release a source: its STOP must arrive before the link ends, and a pipe disconnect
     * discards unread data. Sends after this fail.
     */
    void finish();

    /// Stop writing now and wake the peer. The handle stays open until the link is destroyed.
    void close();

    void *handle() const {
      return handle_;
    }

  private:
    bool read_exact(void *dst, std::size_t size);
    bool write_all(const void *src, std::size_t size);
    void write_loop();

    void *handle_;
    bool server_end_;
    void *read_event_;  ///< the reader thread's OVERLAPPED event
    void *write_event_;  ///< the writer thread's OVERLAPPED event
    std::mutex lock_;
    std::condition_variable cv_;
    std::deque<std::vector<std::uint8_t>> queue_;
    bool finishing_ = false;
    bool closed_ = false;
    std::thread writer_;
  };

  std::vector<std::uint8_t> encode(const start_t &start);
  std::optional<start_t> decode_start(const std::vector<std::uint8_t> &payload);

  std::vector<std::uint8_t> encode(const target_t &target);
  /// @param payload A RETARGET_SOURCE payload, or a RETARGET payload after its u64 epoch.
  std::optional<target_t> decode_target(const std::uint8_t *data, std::size_t size);

  /// Rebuild the audio::config_t that audio::capture expects.
  audio::config_t audio_config(const start_t &start);

  /// [u64 value][utf-8 text], as SOURCE_LOST and END carry.
  std::vector<std::uint8_t> u64_and_text(std::uint64_t value, std::string_view text);

  /// A trivially copyable T from exactly sizeof(T) bytes (T need not be default-constructible).
  template<class T>
  std::optional<T> pod(const std::vector<std::uint8_t> &payload) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (payload.size() != sizeof(T)) {
      return std::nullopt;
    }
    std::array<std::uint8_t, sizeof(T)> bytes;
    std::memcpy(bytes.data(), payload.data(), sizeof(T));
    return std::bit_cast<T>(bytes);
  }

  /// The first sizeof(T) bytes of a payload.
  template<class T>
  std::optional<T> pod_prefix(const std::vector<std::uint8_t> &payload) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (payload.size() < sizeof(T)) {
      return std::nullopt;
    }
    std::array<std::uint8_t, sizeof(T)> bytes;
    std::memcpy(bytes.data(), payload.data(), sizeof(T));
    return std::bit_cast<T>(bytes);
  }
}  // namespace split::wire
