/**
 * @file src/split/endpoint.cpp
 * @brief Endpoint role: attach channel, source links, frame renumbering and back-channel routing.
 */
// standard includes
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

// platform includes
// winsock2.h must come before windows.h
#include <winsock2.h>
#include <windows.h>

// lib includes
#include <moonlight-common-c/src/Input.h>

// local includes
#include "endpoint.h"
#include "handoff.h"
#include "src/config.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/windows/utf_utils.h"
#include "src/utility.h"
#include "src/video.h"
#include "wire.h"

using namespace std::literals;

namespace split {
  namespace {
    using wire::msg_e;
    using steady = std::chrono::steady_clock;

    /**
     * @brief One attached source.
     *
     * The frame counter belongs to the endpoint, not to the attachment: the client rejects any frame
     * number behind the last one it accepted, and a source starts counting from its own 1 at every
     * START. So each run maps its source's numbers onto the endpoint's with an offset fixed at the
     * run's first IDR. Before that IDR nothing from or to the source reaches the client's path:
     * frames before it would be undecodable, and input before it would act on a picture the user has
     * not seen.
     */
    struct attachment_t {
      std::uint64_t epoch;
      std::shared_ptr<wire::link_t> link;
      bool hello = false;  ///< the source reported caps
      bool started = false;  ///< START sent for the live session
      std::uint32_t run = 0;  ///< the START its frames must carry
      bool delivering = false;  ///< first IDR of the run seen; frames and input flow
      std::int64_t offset = 0;  ///< endpoint frame = source frame + offset
      std::int64_t base = 0;  ///< first endpoint frame of this run
      std::optional<video::hdr_info_raw_t> pending_hdr;  ///< HDR metadata received while warming as pending
    };

    struct live_t {
      void *channel_data;
      safe::mail_t mail;
      wire::start_t start;
      std::function<void()> stop;
    };

    /**
     * @brief What a new source needs to recreate the client's pads.
     *
     * A source creates a virtual pad when it sees the pad's arrival and a state packet. A pad that
     * arrived under an earlier source sends neither again, so the endpoint keeps the last of each per
     * pad and replays them to every new source when its picture starts. The replayed state is neutral
     * (no buttons, triggers or sticks): nothing held carries into the new session, and the client's
     * next packet sets the real state.
     */
    struct controllers_t {
      std::optional<std::vector<std::uint8_t>> haptics;
      std::map<std::uint8_t, std::vector<std::uint8_t>> arrival;
      std::map<std::uint8_t, std::vector<std::uint8_t>> state;

      void note(const std::vector<std::uint8_t> &packet) {
        if (packet.size() < sizeof(NV_INPUT_HEADER)) {
          return;
        }
        auto magic = util::endian::little(((const NV_INPUT_HEADER *) packet.data())->magic);
        if (magic == ENABLE_HAPTICS_MAGIC) {
          haptics = packet;
        } else if (magic == SS_CONTROLLER_ARRIVAL_MAGIC && packet.size() >= sizeof(SS_CONTROLLER_ARRIVAL_PACKET)) {
          arrival[((const SS_CONTROLLER_ARRIVAL_PACKET *) packet.data())->controllerNumber] = packet;
        } else if (magic == MULTI_CONTROLLER_MAGIC_GEN5 && packet.size() >= sizeof(NV_MULTI_CONTROLLER_PACKET)) {
          auto p = (const NV_MULTI_CONTROLLER_PACKET *) packet.data();
          auto n = (std::uint8_t) util::endian::little(p->controllerNumber);
          auto mask = (std::uint16_t) util::endian::little(p->activeGamepadMask);
          if (mask & (1u << n)) {
            state[n] = packet;
          } else {
            // The pad left; a new source must not recreate it.
            state.erase(n);
            arrival.erase(n);
          }
        }
      }

      void replay(wire::link_t &link) const {
        if (haptics) {
          link.send(msg_e::INPUT, *haptics);
        }
        for (auto &[_, packet] : arrival) {
          link.send(msg_e::INPUT, packet);
        }
        for (auto &[_, packet] : state) {
          auto neutral = packet;
          auto p = (NV_MULTI_CONTROLLER_PACKET *) neutral.data();
          p->buttonFlags = 0;
          p->buttonFlags2 = 0;
          p->leftTrigger = 0;
          p->rightTrigger = 0;
          p->leftStickX = 0;
          p->leftStickY = 0;
          p->rightStickX = 0;
          p->rightStickY = 0;
          link.send(msg_e::INPUT, neutral);
        }
      }
    };

    std::mutex lock;
    std::condition_variable cv;  ///< caps_known and ended
    bool caps_known = false;
    bool ended = false;
    bool listening = false;
    std::shared_ptr<wire::link_t> channel;  ///< the attach channel; null while disconnected
    handoff_slots_t<attachment_t> slots;
    std::optional<live_t> live;
    controllers_t controllers;
    std::int64_t next_frame = 1;  ///< the next endpoint frame number; carries across attachments
    std::uint32_t next_run = 1;
    steady::time_point last_frame_at;  ///< the last delivered frame (or the session start): the swap gap

    /// To the service; dropped while the attach channel is down (STATE on reconnect says the rest).
    void notify(msg_e type, const std::vector<std::uint8_t> &payload = {}) {
      if (channel) {
        channel->send(type, payload);
      }
    }

    void send_state() {
      std::vector<std::uint8_t> payload(10);
      std::uint64_t epoch = slots.reported_epoch();
      std::memcpy(payload.data(), &epoch, sizeof(epoch));
      payload[8] = live ? 1 : 0;
      payload[9] = listening ? 1 : 0;
      notify(msg_e::STATE, payload);
    }

    std::vector<std::uint8_t> epoch_payload(std::uint64_t epoch) {
      std::vector<std::uint8_t> payload(sizeof(epoch));
      std::memcpy(payload.data(), &epoch, sizeof(epoch));
      return payload;
    }

    void apply_caps(const wire::caps_t &caps) {
      video::active_hevc_mode = caps.active_hevc_mode;
      video::active_av1_mode = caps.active_av1_mode;
      video::last_encoder_probe_supported_ref_frames_invalidation = caps.ref_frames_invalidation;
      for (int x = 0; x < 3; ++x) {
        video::last_encoder_probe_supported_yuv444_for_codec[x] = caps.yuv444[x];
      }
    }

    /// Start the live session on the attachment, once both exist and the source has said HELLO.
    void start_if_ready(attachment_t &a) {
      if (!live || !a.hello || a.started) {
        return;
      }
      a.started = true;
      a.delivering = false;
      a.run = next_run++;
      auto start = live->start;
      start.run = a.run;
      a.link->send(msg_e::START, wire::encode(start));
      auto &v = start.video;
      BOOST_LOG(info) << "split: source "sv << a.epoch << " start "sv << v.width << 'x' << v.height << '@' << v.framerate
                      << " format="sv << v.videoFormat << " dynamic_range="sv << v.dynamicRange << " chroma="sv << v.chromaSamplingType;
    }

    /**
     * @brief Stop the source's work and end its link. The caller holds the lock and has unset `current`.
     *
     * STOP is delivered before the link ends, so the source releases what it holds in its session.
     * The attachment's reader keeps draining the link until the source closes its end.
     */
    void release(std::shared_ptr<attachment_t> a, std::string_view why) {
      if (!a) {
        return;
      }
      a->link->send(msg_e::STOP);
      a->link->finish();
      BOOST_LOG(info) << "split: source "sv << a->epoch << " released ("sv << why << ')';
    }

    void on_video(attachment_t &a, const std::vector<std::uint8_t> &payload) {
      auto hdr = wire::pod_prefix<wire::video_hdr_t>(payload);
      if (!hdr || !live || !a.started || hdr->run != a.run) {
        return;
      }
      auto now = steady::now();
      if (!a.delivering) {
        if (!hdr->is_idr) {
          return;
        }
        a.delivering = true;
        a.offset = next_frame - hdr->frame_index;
        a.base = next_frame;
        auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_frame_at);
        BOOST_LOG(info) << "split: source "sv << a.epoch << " streaming frame="sv << next_frame << " source_frame="sv << hdr->frame_index
                        << " gap_ms="sv << gap.count();
        notify(msg_e::SOURCE_STREAMING, epoch_payload(a.epoch));
        if (a.pending_hdr) {
          live->mail->event<video::hdr_info_t>(mail::hdr)->raise(std::make_unique<video::hdr_info_raw_t>(*a.pending_hdr));
          a.pending_hdr.reset();
        }
        // Pads first, before any live input can reach this source.
        controllers.replay(*a.link);
      }
      auto frame = hdr->frame_index + a.offset;
      if (frame < next_frame) {
        return;
      }
      next_frame = frame + 1;
      last_frame_at = now;

      std::vector<std::uint8_t> bytes(payload.begin() + sizeof(wire::video_hdr_t), payload.end());
      auto packet = std::make_unique<video::packet_raw_generic>(std::move(bytes), frame, hdr->is_idr != 0);
      packet->channel_data = live->channel_data;
      packet->after_ref_frame_invalidation = hdr->after_ref_frame_invalidation != 0;
      if (hdr->timestamp_ticks) {
        packet->frame_timestamp = steady::time_point {steady::duration {hdr->timestamp_ticks}};
      }
      mail::man->queue<video::packet_t>(mail::video_packets)->raise(std::move(packet));
    }

    void on_audio(attachment_t &a, const std::vector<std::uint8_t> &payload) {
      auto run = wire::pod_prefix<std::uint32_t>(payload);
      // Sound switches with the picture.
      if (!run || !live || !a.delivering || *run != a.run) {
        return;
      }
      audio::buffer_t buffer {payload.size() - sizeof(std::uint32_t)};
      std::copy(payload.begin() + sizeof(std::uint32_t), payload.end(), std::begin(buffer));
      mail::man->queue<audio::packet_t>(mail::audio_packets)->raise(live->channel_data, std::move(buffer));
    }

    void read_source(std::shared_ptr<attachment_t> a) {
      std::string reason = "link closed";
      unsigned long connect_error = 0;
      // The service hands over a connected link; an unconnected one waits here for its source.
      if (!a->link->accept(&connect_error)) {
        reason = "link not connected ("s + std::to_string(connect_error) + ')';
      } else {
        while (auto frame = a->link->recv()) {
          std::lock_guard lg {lock};
          const bool is_current = slots.is_current(a);
          const bool is_pending = slots.is_pending(a);
          if (!is_current && !is_pending) {
            // Released: drain until the source closes its end, so it never blocks writing.
            continue;
          }
          switch (frame->type) {
            case msg_e::HELLO:
              if (auto caps = wire::pod<wire::caps_t>(frame->payload)) {
                a->hello = true;
                apply_caps(*caps);
                caps_known = true;
                cv.notify_all();
                BOOST_LOG(info) << "split: source "sv << a->epoch << " hello hevc="sv << caps->active_hevc_mode << " av1="sv << caps->active_av1_mode
                                << " rfi="sv << (int) caps->ref_frames_invalidation << " yuv444="sv << (int) caps->yuv444[0] << ','
                                << (int) caps->yuv444[1] << ',' << (int) caps->yuv444[2];
                start_if_ready(*a);
              }
              break;
            case msg_e::VIDEO:
              if (is_pending) {
                auto hdr = wire::pod_prefix<wire::video_hdr_t>(frame->payload);
                if (!hdr || !live || !a->started || hdr->run != a->run || !hdr->is_idr) {
                  break;
                }
                // First IDR from the warming replacement source: atomically promote it to current
                // and release the superseded source so same-seat transitions have ~1-frame gap.
                release(slots.promote_pending(a), "handoff");
              }
              on_video(*a, frame->payload);
              break;
            case msg_e::AUDIO:
              if (is_current) {
                on_audio(*a, frame->payload);
              }
              break;
            case msg_e::HDR:
              if (auto hdr = wire::pod<video::hdr_info_raw_t>(frame->payload); hdr && live && a->started) {
                if (is_current) {
                  live->mail->event<video::hdr_info_t>(mail::hdr)->raise(std::make_unique<video::hdr_info_raw_t>(*hdr));
                } else {
                  a->pending_hdr = *hdr;
                }
              }
              break;
            case msg_e::FEEDBACK:
              if (is_current) {
                if (auto msg = wire::pod<platf::gamepad_feedback_msg_t>(frame->payload); msg && live && a->started) {
                  live->mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback)->raise(*msg);
                }
              }
              break;
            case msg_e::STOPPED: {
              reason.assign(frame->payload.begin(), frame->payload.end());
              // Release it; the drain above runs until the source closes its end.
              const auto drop = slots.drop(a);
              release(a, "stopped");
              BOOST_LOG(info) << "split: "sv << (drop.was_pending ? "pending source "sv : "source "sv) << a->epoch << " lost: "sv << reason;
              if (drop.was_pending || !drop.promoted_pending) {
                notify(msg_e::SOURCE_LOST, wire::u64_and_text(a->epoch, reason));
              }
              break;
            }
            default:
              BOOST_LOG(warning) << "split: unexpected message from source "sv << (std::uint32_t) frame->type;
          }
        }
      }
      std::lock_guard lg {lock};
      const auto drop = slots.drop(a);
      if (!drop.matched) {
        return;
      }
      // The client's session stays up with its control channel alive; the service attaches the next
      // source. What the client shows meanwhile is the last frame it decoded.
      release(a, "lost");
      BOOST_LOG(info) << "split: "sv << (drop.was_pending ? "pending source "sv : "source "sv) << a->epoch << " lost: "sv << reason;
      if (drop.was_pending || !drop.promoted_pending) {
        notify(msg_e::SOURCE_LOST, wire::u64_and_text(a->epoch, reason));
      }
    }

    void attach(std::uint64_t handle_value, std::uint64_t epoch) {
      auto h = (HANDLE) (std::uintptr_t) handle_value;
      DWORD flags = 0;
      // Never close a handle we did not verify: a wrong value may name another object of ours.
      if (epoch == 0 || GetFileType(h) != FILE_TYPE_PIPE || !GetNamedPipeInfo(h, &flags, nullptr, nullptr, nullptr) || !(flags & PIPE_SERVER_END)) {
        BOOST_LOG(error) << "split: attach "sv << epoch << " refused: not a pipe server end"sv;
        std::lock_guard lg {lock};
        notify(msg_e::SOURCE_LOST, wire::u64_and_text(epoch, "invalid source link handle"sv));
        return;
      }
      auto a = std::make_shared<attachment_t>();
      a->epoch = epoch;
      a->link = std::make_shared<wire::link_t>(h, true);
      std::lock_guard lg {lock};
      const bool hold_current = live.has_value() && slots.current && slots.current->delivering;
      const auto prev_epoch = slots.current ? slots.current->epoch : 0;
      auto [old_pending, old_current] = slots.attach(a, hold_current);
      release(std::move(old_pending), "attach");
      release(std::move(old_current), "attach");
      if (hold_current) {
        BOOST_LOG(info) << "split: source "sv << epoch << " attached (handoff pending over "sv << prev_epoch << ')';
      } else {
        BOOST_LOG(info) << "split: source "sv << epoch << " attached"sv;
      }
      std::thread {read_source, a}.detach();
    }

    void detach(std::uint64_t epoch) {
      std::lock_guard lg {lock};
      if (auto detached = slots.detach_by_epoch(epoch)) {
        release(std::move(detached), "detach");
      }
    }

    void retarget(std::uint64_t epoch, const wire::target_t &target) {
      std::lock_guard lg {lock};
      auto target_slot = slots.find_by_epoch(epoch);
      if (!target_slot) {
        BOOST_LOG(info) << "split: retarget for source "sv << epoch << " ignored: not current"sv;
        return;
      }
      BOOST_LOG(info) << "split: retarget source "sv << epoch << " output="sv << target.output_name << " adapter="sv << target.adapter_name;
      target_slot->link->send(msg_e::RETARGET_SOURCE, wire::encode(target));
    }

    void end_endpoint(std::string_view reason) {
      BOOST_LOG(info) << "split: endpoint ending: "sv << reason;
      {
        std::lock_guard lg {lock};
        ended = true;
        cv.notify_all();
        auto [old_pending, old_current] = slots.clear_all();
        release(std::move(old_pending), "end");
        release(std::move(old_current), "end");
        // Under the lock: the session's video thread clears `live` (session_ended) under it before the
        // session can be freed, so the session is alive here. stop() only raises its shutdown event.
        if (live) {
          live->stop();
        }
      }
      mail::man->event<bool>(mail::shutdown)->raise(true);
    }

    /// @return true when the attach channel's server runs as LocalSystem (the Hydra service).
    bool server_is_local_system(HANDLE pipe) {
      ULONG pid = 0;
      if (!GetNamedPipeServerProcessId(pipe, &pid)) {
        return false;
      }
      auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
      if (!process) {
        return false;
      }
      bool system = false;
      HANDLE token = nullptr;
      if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
        std::uint8_t buffer[256];
        DWORD size = 0;
        if (GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size)) {
          system = IsWellKnownSid(((TOKEN_USER *) buffer)->User.Sid, WinLocalSystemSid);
        }
        CloseHandle(token);
      }
      CloseHandle(process);
      return system;
    }

    /// One attach-channel connection: handle the service's messages until it breaks.
    /// @return the END reason, or nullopt when the channel broke.
    std::optional<std::string> serve(wire::link_t &ch) {
      while (auto frame = ch.recv()) {
        const auto &p = frame->payload;
        switch (frame->type) {
          case msg_e::ATTACH:
            if (p.size() == 16) {
              std::uint64_t v[2];
              std::memcpy(v, p.data(), sizeof(v));
              attach(v[0], v[1]);
            }
            break;
          case msg_e::DETACH:
            if (auto epoch = wire::pod<std::uint64_t>(p)) {
              detach(*epoch);
            }
            break;
          case msg_e::RETARGET:
            if (auto epoch = wire::pod_prefix<std::uint64_t>(p)) {
              if (auto target = wire::decode_target(p.data() + 8, p.size() - 8)) {
                retarget(*epoch, *target);
              }
            }
            break;
          case msg_e::END:
            return std::string(p.begin(), p.end());
          default:
            BOOST_LOG(warning) << "split: unexpected message from the service "sv << (std::uint32_t) frame->type;
        }
      }
      return std::nullopt;
    }

    /// The attach channel for the life of the process: losing it (service restart) ends nothing.
    void attach_loop() {
      auto name = utf_utils::from_utf8(config::split.attach_pipe);
      bool refused_logged = false;
      while (true) {
        {
          std::lock_guard lg {lock};
          if (ended) {
            return;
          }
        }
        auto h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
          std::this_thread::sleep_for(250ms);
          continue;
        }
        if (!server_is_local_system(h)) {
          if (!refused_logged) {
            BOOST_LOG(error) << "split: attach channel server is not LocalSystem; ignoring"sv;
            refused_logged = true;
          }
          CloseHandle(h);
          std::this_thread::sleep_for(250ms);
          continue;
        }
        refused_logged = false;
        auto ch = std::make_shared<wire::link_t>(h, false);
        {
          std::lock_guard lg {lock};
          channel = ch;
          send_state();
        }
        BOOST_LOG(info) << "split: endpoint attach channel connected"sv;
        auto end_reason = serve(*ch);
        auto err = GetLastError();
        {
          std::lock_guard lg {lock};
          channel.reset();
        }
        if (end_reason) {
          end_endpoint(*end_reason);
          return;
        }
        BOOST_LOG(warning) << "split: endpoint attach channel lost: "sv << err << "; reconnecting"sv;
        ch.reset();
        std::this_thread::sleep_for(250ms);
      }
    }

  }  // namespace

  bool endpoint() {
    return config::split.role == "endpoint"sv;
  }

  bool source() {
    return config::split.role == "source"sv;
  }

  void endpoint_init() {
    std::thread {attach_loop}.detach();
  }

  bool wait_for_caps() {
    auto shutdown = mail::man->event<bool>(mail::shutdown);
    std::unique_lock ul {lock};
    while (!caps_known && !ended) {
      cv.wait_for(ul, 200ms);
      if (shutdown->peek()) {
        return false;
      }
    }
    return !ended;
  }

  void endpoint_listening() {
    std::lock_guard lg {lock};
    listening = true;
    send_state();
  }

  void session_started(void *channel_data, safe::mail_t mail, const stream::config_t &config, const std::string &input_session_id, std::function<void()> stop) {
    wire::start_t start {
      0,
      config.monitor,
      config.audio.packetDuration,
      config.audio.channels,
      config.audio.mask,
      config.audio.customStreamParams,
      (std::uint32_t) config.audio.flags.to_ulong(),
      input_session_id,
    };
    std::lock_guard lg {lock};
    if (live) {
      BOOST_LOG(warning) << "split: a second client session started; the newer one gets the source"sv;
    }
    live = live_t {channel_data, std::move(mail), std::move(start), std::move(stop)};
    controllers = {};
    // A new connection numbers its frames from 1, as a whole worker does.
    next_frame = 1;
    last_frame_at = steady::now();
    release(slots.promote_pending_if_any(), "session");
    if (slots.current) {
      slots.current->started = false;
      slots.current->delivering = false;
      slots.current->pending_hdr.reset();
      start_if_ready(*slots.current);
    }
    notify(msg_e::SESSION_STARTED);
  }

  void session_ended(void *channel_data) {
    std::lock_guard lg {lock};
    if (!live || live->channel_data != channel_data) {
      return;
    }
    live.reset();
    release(slots.promote_pending_if_any(), "session");
    if (slots.current && slots.current->started) {
      // The source stays attached and warm for the next session; it only stops capturing.
      slots.current->link->send(msg_e::STOP);
      slots.current->started = false;
      slots.current->delivering = false;
      slots.current->pending_hdr.reset();
    }
    notify(msg_e::SESSION_ENDED);
  }

  void on_idr(void *channel_data) {
    std::lock_guard lg {lock};
    if (live && live->channel_data == channel_data && slots.current && slots.current->started) {
      slots.current->link->send(msg_e::IDR);
    }
  }

  void on_rfi(void *channel_data, std::int64_t first, std::int64_t last) {
    std::lock_guard lg {lock};
    if (!live || live->channel_data != channel_data || !slots.current || !slots.current->started) {
      return;
    }
    if (!slots.current->delivering || first < slots.current->base) {
      // The client names frames an earlier source produced; this source cannot invalidate them.
      BOOST_LOG(info) << "split: rfi "sv << first << '-' << last << " predates source "sv << slots.current->epoch << "; idr"sv;
      slots.current->link->send(msg_e::IDR);
      return;
    }
    std::int64_t range[2] {first - slots.current->offset, last - slots.current->offset};
    slots.current->link->send(msg_e::RFI, range, sizeof(range));
  }

  void on_input(void *channel_data, std::vector<std::uint8_t> &&packet) {
    std::lock_guard lg {lock};
    if (!live || live->channel_data != channel_data) {
      return;
    }
    controllers.note(packet);
    if (slots.current && slots.current->delivering) {
      slots.current->link->send(msg_e::INPUT, packet);
    }
  }
}  // namespace split
