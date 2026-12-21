/**
 * @file src/split/source.cpp
 * @brief Source role: capture, encode and inject input for one session, with no network.
 *
 * `sunshine <conf> --source <pipe>`: the Hydra service starts it in the target session. After a
 * worker's start-up (display mapping, encoder probe, input) it connects the source link, says HELLO,
 * and stays warm until the endpoint sends START for a live session. It runs the same capture, encoder
 * and input code as a worker, against a local mail, and relays what a worker would put on the network.
 */
// standard includes
#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

// platform includes
// winsock2.h must come before windows.h
#include <winsock2.h>
#include <windows.h>

// local includes
#include "source.h"
#include "src/audio.h"
#include "src/config.h"
#include "src/globals.h"
#include "src/input.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/windows/utf_utils.h"
#include "src/rtsp.h"  // stream.h uses rtsp_stream::launch_session_t
#include "src/stream.h"
#include "src/video.h"
#include "wire.h"

using namespace std::literals;

namespace split {
  namespace {
    using wire::msg_e;

    /// One served session. A stale packet from a stopped run carries an older tag and is dropped.
    struct run_t {
      std::uint32_t run;  ///< the endpoint's number for this START
      void *tag;  ///< channel_data of this run's packets; never reused, unlike the run's address
      safe::mail_t mail;
      std::shared_ptr<input::input_t> input;
      std::shared_ptr<std::atomic_bool> stopping = std::make_shared<std::atomic_bool>(false);
      std::thread video;
      std::thread audio;
      std::thread hdr;
      std::thread feedback;
    };

    wire::link_t *link;
    std::mutex lock;
    std::mutex lifecycle_lock;  ///< Serializes start_run / stop_run so streaming_will_start/stop pair 1-for-1.
    std::uintptr_t next_tag = 1;
    std::unique_ptr<run_t> run;
    probe_gate_t probe_gate;

    void send_text(msg_e type, std::string_view text) {
      link->send(type, text.data(), text.size());
    }

    void send_video(std::uint32_t run_id, video::packet_t &packet) {
      std::string_view payload {(char *) packet->data(), packet->data_size()};
      std::vector<std::uint8_t> replaced;
      // The endpoint never sees the source's replacement table, so apply it here, as the broadcast
      // thread would before packetizing.
      if (packet->is_idr() && packet->replacements) {
        for (auto &r : *packet->replacements) {
          replaced = stream::replace(payload, r.old, r._new);
          payload = {(char *) replaced.data(), replaced.size()};
        }
      }
      wire::video_hdr_t hdr {
        run_id,
        packet->frame_index(),
        packet->frame_timestamp ? packet->frame_timestamp->time_since_epoch().count() : 0,
        packet->is_idr(),
        packet->after_ref_frame_invalidation,
      };
      std::vector<std::uint8_t> out(sizeof(hdr) + payload.size());
      std::memcpy(out.data(), &hdr, sizeof(hdr));
      std::memcpy(out.data() + sizeof(hdr), payload.data(), payload.size());
      link->send(msg_e::VIDEO, out);
    }

    /// The run a packet belongs to, if it is the current one.
    std::optional<std::uint32_t> current_run(void *tag) {
      std::lock_guard lg {lock};
      if (run && run->tag == tag) {
        return run->run;
      }
      return std::nullopt;
    }

    /// Relays this process's encoded output. The queues are process-wide, as in a worker.
    void pump_video() {
      auto packets = mail::man->queue<video::packet_t>(mail::video_packets);
      while (auto packet = packets->pop()) {
        if (auto r = current_run(packet->channel_data)) {
          send_video(*r, packet);
        }
      }
    }

    void pump_audio() {
      auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets);
      while (auto packet = packets->pop()) {
        if (auto r = current_run(packet->first)) {
          std::vector<std::uint8_t> out(sizeof(*r) + packet->second.size());
          std::memcpy(out.data(), &*r, sizeof(*r));
          std::copy(std::begin(packet->second), std::end(packet->second), out.begin() + sizeof(*r));
          link->send(msg_e::AUDIO, out);
        }
      }
    }

    /// Run a task after everything already queued on the task pool (input resets go there) and wait.
    void drain_task_pool() {
      std::promise<void> done;
      auto future = done.get_future();
      task_pool.push([&done]() {
        done.set_value();
      });
      future.wait();
    }

    void stop_run_locked() {
      std::unique_ptr<run_t> r;
      {
        std::lock_guard lg {lock};
        r = std::move(run);
      }
      if (!r) {
        return;
      }
      r->stopping->store(true);
      r->mail->event<bool>(mail::shutdown)->raise(true);
      r->mail->event<video::hdr_info_t>(mail::hdr)->stop();
      r->mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback)->stop();
      r->video.join();
      r->audio.join();
      r->hdr.join();
      r->feedback.join();
      // Release every key, button and pad this source holds, as a worker does at session stop, and
      // make sure it has happened before this source takes new input or exits.
      input::reset(r->input);
      drain_task_pool();
      platf::streaming_will_stop();
      BOOST_LOG(info) << "split-source: stop; input reset done"sv;
    }

    void stop_run() {
      std::lock_guard lg {lifecycle_lock};
      stop_run_locked();
    }

    void start_run(const wire::start_t &start) {
      std::lock_guard lifecycle_lg {lifecycle_lock};
      stop_run_locked();
      if (mail::man->event<bool>(mail::shutdown)->peek()) {
        return;
      }
      // main() already probed encoders before source_main(); re-probe only after RETARGET or an
      // unexpected capture exit so a fresh source swap does not pay a second multi-second probe.
      if (!probe_gate.ensure_probed(video::probe_encoders)) {
        BOOST_LOG(error) << "split-source: no working encoder"sv;
        send_text(msg_e::STOPPED, "no working encoder"sv);
        return;
      }
      auto r = std::make_unique<run_t>();
      r->run = start.run;
      r->tag = (void *) next_tag++;
      r->mail = std::make_shared<safe::mail_raw_t>();
      r->input = input::alloc(r->mail, start.input_session_id);
      auto tag = r->tag;
      auto mail = r->mail;
      auto stopping = r->stopping;
      auto &v = start.video;
      BOOST_LOG(info) << "split-source: start "sv << v.width << 'x' << v.height << '@' << v.framerate << " format="sv << v.videoFormat;

      // Run session-scoped streaming setup (DWM MMCSS, nvprefs, Mouse Keys for headless seats) in
      // the source's interactive session; paired 1-for-1 with streaming_will_stop() in stop_run_locked().
      platf::streaming_will_start();

      r->hdr = std::thread {[mail]() {
        auto hdr = mail->event<video::hdr_info_t>(mail::hdr);
        while (auto info = hdr->pop()) {
          link->send(msg_e::HDR, info.get(), sizeof(video::hdr_info_raw_t));
        }
      }};
      r->feedback = std::thread {[mail]() {
        auto feedback = mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
        while (auto msg = feedback->pop()) {
          link->send(msg_e::FEEDBACK, &*msg, sizeof(*msg));
        }
      }};
      // Publish the run and start capture in one step: its first packet (the IDR) must find the run
      // current, and a STOP or shutdown in between must find all its threads.
      std::lock_guard lg {lock};
      r->video = std::thread {[mail, tag, stopping, cfg = start.video]() {
        platf::set_thread_name("source::video");
        video::capture(mail, cfg, tag);
        // Capture ends on STOP, or by itself when it cannot go on (no encoder for the negotiated
        // stream on any adapter). Only the second is news for the endpoint.
        if (!stopping->load()) {
          video::invalidate_encoder_probe_cache();
          probe_gate.mark_needed();
          BOOST_LOG(warning) << "split-source: capture ended; stopped sent"sv;
          send_text(msg_e::STOPPED, "capture ended"sv);
        }
      }};
      r->audio = std::thread {[mail, tag, cfg = wire::audio_config(start)]() {
        platf::set_thread_name("source::audio");
        audio::capture(mail, cfg, tag);
      }};
      run = std::move(r);
    }

    wire::caps_t caps() {
      wire::caps_t c {
        video::active_hevc_mode,
        video::active_av1_mode,
        video::last_encoder_probe_supported_ref_frames_invalidation,
      };
      for (int x = 0; x < 3; ++x) {
        c.yuv444[x] = video::last_encoder_probe_supported_yuv444_for_codec[x];
      }
      return c;
    }

    template<class F>
    void with_run(F &&fn) {
      std::lock_guard lg {lock};
      if (run) {
        fn(*run);
      }
    }

    void retarget(const wire::target_t &target) {
      const auto applied = video::set_display_target(target.output_name, std::string_view {target.adapter_name});
      probe_gate.mark_needed();
      BOOST_LOG(info) << "split-source: retarget output="sv << applied.output_name << " adapter="sv << applied.adapter_name
                      << " generation="sv << applied.generation;
    }

    /// Serve the endpoint's messages until the link ends.
    void read_link() {
      while (auto frame = link->recv()) {
        switch (frame->type) {
          case msg_e::START:
            if (auto start = wire::decode_start(frame->payload)) {
              start_run(*start);
            }
            break;
          case msg_e::STOP:
            stop_run();
            break;
          case msg_e::IDR:
            with_run([](run_t &r) {
              r.mail->event<bool>(mail::idr)->raise(true);
            });
            break;
          case msg_e::RFI:
            if (auto range = wire::pod<std::array<std::int64_t, 2>>(frame->payload)) {
              with_run([&](run_t &r) {
                r.mail->event<std::pair<std::int64_t, std::int64_t>>(mail::invalidate_ref_frames)->raise(std::make_pair((*range)[0], (*range)[1]));
              });
            }
            break;
          case msg_e::INPUT:
            with_run([&](run_t &r) {
              input::passthrough(r.input, std::move(frame->payload));
            });
            break;
          case msg_e::RETARGET_SOURCE:
            if (auto target = wire::decode_target(frame->payload.data(), frame->payload.size())) {
              retarget(*target);
            }
            break;
          default:
            BOOST_LOG(warning) << "split-source: unexpected message from the endpoint "sv << (std::uint32_t) frame->type;
        }
      }
      // The endpoint released this source or ended.
      BOOST_LOG(info) << "split-source: link closed"sv;
      mail::man->event<bool>(mail::shutdown)->raise(true);
    }
  }  // namespace

  int source_main() {
    auto name = utf_utils::from_utf8(config::split.link);
    auto h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      BOOST_LOG(error) << "split-source: cannot open link "sv << config::split.link << ": "sv << GetLastError();
      return 2;
    }
    // Lives as long as the process: the threads that use it may still be blocked at exit.
    link = new wire::link_t {h, false};

    auto hello = caps();
    link->send(msg_e::HELLO, &hello, sizeof(hello));
    BOOST_LOG(info) << "split-source: link "sv << config::split.link << " connected; hello sent"sv;

    std::thread {pump_video}.detach();
    std::thread {pump_audio}.detach();
    std::thread {read_link}.detach();

    mail::man->event<bool>(mail::shutdown)->view();
    stop_run();
    return 0;
  }
}  // namespace split
