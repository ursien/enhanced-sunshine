/**
 * @file tests/unit/test_split.cpp
 * @brief Tests for the endpoint/source split wire format and pipe link (Hydra patch 0006).
 */
#ifdef _WIN32

  // standard includes
  #include <atomic>
  #include <chrono>
  #include <future>
  #include <string>
  #include <thread>
  #include <utility>

  // platform includes
  // winsock2.h must come before windows.h
  #include <winsock2.h>
  #include <windows.h>

  // lib includes
  #include <gtest/gtest.h>

  // local includes
  #include "src/split/handoff.h"
  #include "src/split/probe_cache.h"
  #include "src/split/source.h"
  #include "src/split/wire.h"

using namespace split::wire;

namespace {
  /// A connected duplex pipe pair, as the Hydra service makes one per source.
  struct pipe_pair_t {
    HANDLE server = INVALID_HANDLE_VALUE;
    HANDLE client = INVALID_HANDLE_VALUE;

    pipe_pair_t() {
      static std::atomic<int> n {0};
      auto name = L"\\\\.\\pipe\\sunshine-split-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(n++);
      // Both ends overlapped, as the contract requires of the service and as the roles open theirs.
      server = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 16, 1 << 16, 0, nullptr);
      client = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    }
  };
}  // namespace

TEST(SplitWireTest, StartRoundTrip) {
  start_t start {};
  start.run = 7;
  start.video.width = 2560;
  start.video.height = 1440;
  start.video.videoFormat = 1;
  start.video.dynamicRange = 1;
  start.audio_packet_duration = 5;
  start.audio_channels = 6;
  start.audio_custom.mapping[5] = 3;
  start.audio_flags = 0b101;
  start.input_session_id = "client-cert-id";

  auto decoded = decode_start(encode(start));
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->run, 7u);
  EXPECT_EQ(decoded->video.width, 2560);
  EXPECT_EQ(decoded->video.height, 1440);
  EXPECT_EQ(decoded->video.videoFormat, 1);
  EXPECT_EQ(decoded->video.dynamicRange, 1);
  EXPECT_EQ(decoded->audio_channels, 6);
  EXPECT_EQ(decoded->audio_custom.mapping[5], 3);
  EXPECT_EQ(audio_config(*decoded).flags.to_ulong(), 0b101u);
  EXPECT_EQ(decoded->input_session_id, "client-cert-id");

  EXPECT_FALSE(decode_start(std::vector<std::uint8_t>(3)));
}

TEST(SplitWireTest, TargetRoundTripAndTruncation) {
  target_t target {"{8a2b-uuid}", "NVIDIA GeForce RTX 5090"};
  auto bytes = encode(target);
  auto decoded = decode_target(bytes.data(), bytes.size());
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->output_name, target.output_name);
  EXPECT_EQ(decoded->adapter_name, target.adapter_name);

  auto empty_adapter = encode(target_t {"\\\\.\\DISPLAY3", ""});
  decoded = decode_target(empty_adapter.data(), empty_adapter.size());
  ASSERT_TRUE(decoded);
  EXPECT_TRUE(decoded->adapter_name.empty());

  EXPECT_FALSE(decode_target(bytes.data(), bytes.size() - 1));
  bytes.push_back(0);
  EXPECT_FALSE(decode_target(bytes.data(), bytes.size()));
}

TEST(SplitWireTest, LinkCarriesMessagesInOrder) {
  pipe_pair_t pipe;
  ASSERT_NE(pipe.server, INVALID_HANDLE_VALUE);
  ASSERT_NE(pipe.client, INVALID_HANDLE_VALUE);
  link_t server {pipe.server, true};
  link_t client {pipe.client, false};

  // Larger than the pipe buffer: send() must not block, the writer thread does.
  std::vector<std::uint8_t> big(1 << 20, 0x5a);
  ASSERT_TRUE(server.send(msg_e::VIDEO, big));
  ASSERT_TRUE(server.send(msg_e::IDR));
  ASSERT_TRUE(server.send(msg_e::SOURCE_LOST, u64_and_text(9, "gone")));

  auto a = client.recv();
  ASSERT_TRUE(a);
  EXPECT_EQ(a->type, msg_e::VIDEO);
  EXPECT_EQ(a->payload, big);
  auto b = client.recv();
  ASSERT_TRUE(b);
  EXPECT_EQ(b->type, msg_e::IDR);
  EXPECT_TRUE(b->payload.empty());
  auto c = client.recv();
  ASSERT_TRUE(c);
  EXPECT_EQ(pod_prefix<std::uint64_t>(c->payload).value_or(0), 9u);
  EXPECT_EQ(std::string(c->payload.begin() + 8, c->payload.end()), "gone");
}

// A link waiting in recv() must still send: on a synchronous handle Windows serializes the two, and a
// source waiting for the endpoint's next message would hold its frames back.
TEST(SplitWireTest, SendsWhileItsReaderWaits) {
  pipe_pair_t pipe;
  link_t source {pipe.client, false};
  link_t endpoint {pipe.server, true};

  auto waiting = std::async(std::launch::async, [&source]() {
    return source.recv();
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));  // let recv() block first

  ASSERT_TRUE(source.send(msg_e::VIDEO, std::vector<std::uint8_t>(3, 7)));
  auto frame = std::async(std::launch::async, [&endpoint]() {
    return endpoint.recv();
  });
  const bool delivered = frame.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  EXPECT_TRUE(delivered) << "a send waited behind the link's own pending read";
  if (delivered) {
    auto f = frame.get();
    ASSERT_TRUE(f);
    EXPECT_EQ(f->type, msg_e::VIDEO);
  }

  // Unblock the waiting reader the normal way.
  ASSERT_TRUE(endpoint.send(msg_e::IDR));
  ASSERT_EQ(waiting.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  auto idr = waiting.get();
  ASSERT_TRUE(idr);
  EXPECT_EQ(idr->type, msg_e::IDR);
  if (!delivered) {
    endpoint.close();
  }
}

TEST(SplitWireTest, FinishDeliversThenEnds) {
  pipe_pair_t pipe;
  link_t server {pipe.server, true};
  link_t client {pipe.client, false};

  server.send(msg_e::STOP);
  server.finish();
  EXPECT_FALSE(server.send(msg_e::IDR));

  auto stop = client.recv();
  ASSERT_TRUE(stop);
  EXPECT_EQ(stop->type, msg_e::STOP);
  // The server disconnected after STOP was read: the source sees the end of its link.
  EXPECT_FALSE(client.recv());
}

TEST(SplitWireTest, OversizedLengthBreaksTheLink) {
  pipe_pair_t pipe;
  link_t client {pipe.client, false};
  const std::uint32_t head[2] {(std::uint32_t) msg_e::VIDEO, MAX_PAYLOAD + 1};
  auto event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  unsigned long put = 0;
  ASSERT_TRUE(overlapped_io(pipe.server, event, [&](OVERLAPPED *ov) {
    return WriteFile(pipe.server, head, sizeof(head), nullptr, ov);
  }, put));
  CloseHandle(event);
  EXPECT_FALSE(client.recv());
  CloseHandle(pipe.server);
}

TEST(SplitWireTest, SourceProbeGateSkipsInitialAndReprobesOnRetargetOrFailure) {
  split::probe_gate_t gate;
  int calls = 0;

  // Fresh source already probed in main(): initial START must skip probing.
  EXPECT_FALSE(gate.needed());
  EXPECT_TRUE(gate.ensure_probed([&]() {
    ++calls;
    return 0;
  }));
  EXPECT_EQ(calls, 0);

  // RETARGET_SOURCE or unexpected capture exit marks a re-probe needed.
  gate.mark_needed();
  EXPECT_TRUE(gate.needed());

  // Failed re-probe must leave needed set so a subsequent START retries.
  EXPECT_FALSE(gate.ensure_probed([&]() {
    ++calls;
    return -1;
  }));
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(gate.needed());

  // Successful re-probe clears needed; a following START skips again.
  EXPECT_TRUE(gate.ensure_probed([&]() {
    ++calls;
    return 0;
  }));
  EXPECT_EQ(calls, 2);
  EXPECT_FALSE(gate.needed());

  EXPECT_TRUE(gate.ensure_probed([&]() {
    ++calls;
    return 0;
  }));
  EXPECT_EQ(calls, 2);
}

TEST(SplitWireTest, AcceptSucceedsOnConnectedAndPendingPipe) {
  // Already-connected pipe (ERROR_PIPE_CONNECTED) + recv() reusing read_event_.
  {
    pipe_pair_t pipe;
    ASSERT_NE(pipe.server, INVALID_HANDLE_VALUE);
    ASSERT_NE(pipe.client, INVALID_HANDLE_VALUE);
    link_t server {pipe.server, true};
    link_t client {pipe.client, false};

    unsigned long err = 0;
    ASSERT_TRUE(server.accept(&err));
    ASSERT_TRUE(client.send(msg_e::IDR));
    auto frame = server.recv();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->type, msg_e::IDR);
  }

  // Pending pipe (ERROR_IO_PENDING -> client connects) + recv() reusing read_event_.
  {
    static std::atomic<int> n {0};
    auto name = L"\\\\.\\pipe\\sunshine-split-pending-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(n++);
    HANDLE server_handle = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 16, 1 << 16, 0, nullptr);
    ASSERT_NE(server_handle, INVALID_HANDLE_VALUE);

    link_t server {server_handle, true};
    auto accepting = std::async(std::launch::async, [&server]() {
      unsigned long err = 0;
      return server.accept(&err);
    });

    HANDLE client_handle = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (client_handle == INVALID_HANDLE_VALUE) {
      server.close();
      accepting.wait();
    }
    ASSERT_NE(client_handle, INVALID_HANDLE_VALUE);
    link_t client {client_handle, false};

    ASSERT_EQ(accepting.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_TRUE(accepting.get());
    ASSERT_TRUE(client.send(msg_e::IDR));
    auto frame = server.recv();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->type, msg_e::IDR);
  }
}

TEST(SplitWireTest, FinishBeforeConnectCancelsPendingConnect) {
  static std::atomic<int> n {0};
  auto name = L"\\\\.\\pipe\\sunshine-split-unconn-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(n++);
  HANDLE server_handle = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 16, 1 << 16, 0, nullptr);
  ASSERT_NE(server_handle, INVALID_HANDLE_VALUE);

  link_t server {server_handle, true};
  auto connecting = std::async(std::launch::async, [&server]() {
    unsigned long err = 0;
    const bool ok = server.accept(&err);
    return std::pair {ok, err};
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));

  server.send(msg_e::STOP);
  server.finish();

  const bool finished = connecting.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  if (!finished) {
    server.close();
  }
  ASSERT_TRUE(finished);
  auto [ok, err] = connecting.get();
  EXPECT_FALSE(ok);
  EXPECT_EQ(err, (unsigned long) ERROR_OPERATION_ABORTED);
}

TEST(SplitWireTest, FinishBeforeAcceptFailsImmediatelyOnConnectedPipe) {
  pipe_pair_t pipe;
  ASSERT_NE(pipe.server, INVALID_HANDLE_VALUE);
  ASSERT_NE(pipe.client, INVALID_HANDLE_VALUE);
  link_t server {pipe.server, true};
  link_t client {pipe.client, false};

  ASSERT_TRUE(server.send(msg_e::STOP));
  server.finish();

  // Deterministic barrier (no sleep): client reading STOP then EOF proves write_loop() already
  // flushed, set closed_, cancelled I/O, and called DisconnectNamedPipe on the server handle.
  auto stop = client.recv();
  ASSERT_TRUE(stop);
  EXPECT_EQ(stop->type, msg_e::STOP);
  EXPECT_FALSE(client.recv());

  // accept() must observe closed_ and fail immediately rather than re-arming PIPE_LISTENING.
  auto accepting = std::async(std::launch::async, [&server]() {
    unsigned long err = 0;
    const bool ok = server.accept(&err);
    return std::pair {ok, err};
  });
  const bool finished = accepting.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  if (!finished) {
    server.close();
  }
  ASSERT_TRUE(finished) << "accept() blocked on a disconnected server pipe after finish()";
  auto [ok, err] = accepting.get();
  EXPECT_FALSE(ok);
  EXPECT_EQ(err, (unsigned long) ERROR_OPERATION_ABORTED);
}

TEST(SplitWireTest, FinishBeforeAcceptFailsImmediatelyOnUnconnectedPipe) {
  static std::atomic<int> n {0};
  auto name = L"\\\\.\\pipe\\sunshine-split-unconn-after-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(n++);
  HANDLE server_handle = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 16, 1 << 16, 0, nullptr);
  ASSERT_NE(server_handle, INVALID_HANDLE_VALUE);

  link_t server {server_handle, true};
  ASSERT_TRUE(server.send(msg_e::STOP));
  server.finish();

  // Deterministic (no sleep): whichever ordering wins between write_loop() failing WriteFile and
  // accept() issuing ConnectNamedPipe, accept() must fail promptly with ERROR_OPERATION_ABORTED.
  auto run_accept = [&server]() {
    auto accepting = std::async(std::launch::async, [&server]() {
      unsigned long err = 0;
      const bool ok = server.accept(&err);
      return std::pair {ok, err};
    });
    const bool finished = accepting.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!finished) {
      server.close();
    }
    EXPECT_TRUE(finished) << "accept() blocked on an unconnected pipe after finish()";
    if (!finished) {
      accepting.wait();
      return std::pair {true, 0ul};
    }
    return accepting.get();
  };

  auto [ok1, err1] = run_accept();
  EXPECT_FALSE(ok1);
  EXPECT_EQ(err1, (unsigned long) ERROR_OPERATION_ABORTED);

  // After the first call returns ERROR_OPERATION_ABORTED, closed_ is guaranteed true and
  // CancelIoEx has already run: a second call deterministically exercises the post-exit path.
  auto [ok2, err2] = run_accept();
  EXPECT_FALSE(ok2);
  EXPECT_EQ(err2, (unsigned long) ERROR_OPERATION_ABORTED);
}

TEST(SplitProbeCacheTest, PathSharesHydraWorkersRootAndRejectsZeroLuid) {
  namespace pc = split::probe_cache;
  EXPECT_TRUE(pc::cache_path_for({}, 0x9130).empty());
  EXPECT_TRUE(pc::cache_path_for(R"(C:\ProgramData\Hydra\remote-host\vd-workers\slot0\source-a.log)", 0).empty());

  const auto slot0 = pc::cache_path_for(R"(C:\ProgramData\Hydra\remote-host\vd-workers\slot0\source-a.log)", 0x9130);
  const auto slot1 = pc::cache_path_for(R"(C:\ProgramData\Hydra\remote-host\vd-workers\slot1\source-b.log)", 0x9130);
  EXPECT_EQ(slot0, slot1);
  EXPECT_EQ(slot0.filename().string(), "encoder-probe-cache-0000000000009130.json");
  EXPECT_EQ(slot0.parent_path().filename().string(), "vd-workers");

  // Standalone directory (not vd-workers\slotN) keeps the cache beside its own log file.
  const auto standalone = pc::cache_path_for(R"(C:\Temp\my-sunshine\sunshine.log)", 0x1234abcd);
  EXPECT_EQ(standalone.parent_path().filename().string(), "my-sunshine");
  EXPECT_EQ(standalone.filename().string(), "encoder-probe-cache-000000001234abcd.json");
}

TEST(SplitProbeCacheTest, SaveLoadHitMismatchCorruptAndInvalidate) {
  namespace pc = split::probe_cache;
  const auto temp_dir = std::filesystem::temp_directory_path() /
                        ("sunshine-probe-cache-test-" + std::to_string(GetCurrentProcessId()));
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
  ASSERT_TRUE(std::filesystem::create_directories(temp_dir, ec));

  pc::cache_entry_t entry;
  entry.schema_version = pc::SCHEMA_VERSION;
  entry.key.build_version = "2026.914.233613-h7+abc123";
  entry.key.adapter_luid = 0x9130;
  entry.key.vendor_id = 0x10DE;
  entry.key.device_id = 0x2B85;
  entry.key.driver_version = 0x00200000000f1c73ULL;
  entry.key.requested_encoder = "";
  entry.key.requested_hevc_mode = 0;
  entry.key.requested_av1_mode = 0;
  entry.key.force_video_header_replace = false;
  entry.key.nvenc_preset = 1;
  entry.chosen_encoder_name = "nvenc";
  entry.h264_flags = 0b101011;
  entry.hevc_flags = 0b111111;
  entry.av1_flags = 0b000111;
  entry.active_hevc_mode = 5;
  entry.active_av1_mode = 3;
  entry.ref_frames_invalidation = true;

  const auto path = pc::cache_path_for(temp_dir / "source-a.log", entry.key.adapter_luid);
  ASSERT_FALSE(path.empty());

  // Cold miss before save.
  EXPECT_FALSE(pc::load(path, entry.key).has_value());

  // Atomic save + exact key hit.
  ASSERT_TRUE(pc::save(path, entry));
  const auto loaded = pc::load(path, entry.key);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(*loaded, entry);

  // Any identity mismatch must miss cleanly.
  {
    auto k = entry.key;
    k.adapter_luid = 0x9131;
    EXPECT_FALSE(pc::load(path, k).has_value());
  }
  {
    auto k = entry.key;
    k.driver_version += 1;
    EXPECT_FALSE(pc::load(path, k).has_value());
  }
  {
    auto k = entry.key;
    k.build_version = "2026.914.233613-h8+def456";
    EXPECT_FALSE(pc::load(path, k).has_value());
  }
  {
    auto k = entry.key;
    k.requested_encoder = "amdvce";
    EXPECT_FALSE(pc::load(path, k).has_value());
  }
  {
    auto k = entry.key;
    k.requested_hevc_mode = 2;
    EXPECT_FALSE(pc::load(path, k).has_value());
  }
  {
    auto k = entry.key;
    k.nvenc_preset = 4;
    EXPECT_FALSE(pc::load(path, k).has_value());
  }

  // Corrupt / wrong schema JSON must return nullopt without throwing.
  EXPECT_FALSE(pc::deserialize("{truncated").has_value());
  {
    auto bad_schema = entry;
    bad_schema.schema_version = 999;
    EXPECT_FALSE(pc::deserialize(pc::serialize(bad_schema)).has_value());
  }

  // Fail-safe invalidation removes the cache file so next launch re-probes.
  ASSERT_TRUE(pc::invalidate(path));
  EXPECT_FALSE(std::filesystem::exists(path));
  EXPECT_FALSE(pc::load(path, entry.key).has_value());
  EXPECT_TRUE(pc::invalidate(path));  // idempotent when already absent

  std::filesystem::remove_all(temp_dir, ec);
}

TEST(SplitHandoffTest, PromotesPendingOnIdrAndPreservesCurrentUntilReady) {
  struct mock_att_t {
    std::uint64_t epoch;
  };
  split::handoff_slots_t<mock_att_t> slots;

  auto s1 = std::make_shared<mock_att_t>(mock_att_t {1});
  auto s2 = std::make_shared<mock_att_t>(mock_att_t {2});
  auto s3 = std::make_shared<mock_att_t>(mock_att_t {3});

  // Cold attach replaces immediately.
  auto [r1p, r1c] = slots.attach(s1, false);
  EXPECT_EQ(r1p, nullptr);
  EXPECT_EQ(r1c, nullptr);
  EXPECT_TRUE(slots.is_current(s1));
  EXPECT_EQ(slots.pending, nullptr);
  EXPECT_EQ(slots.reported_epoch(), 1u);

  // Same-seat make-before-break while streaming holds s1 delivering and stages s2 as pending.
  auto [r2p, r2c] = slots.attach(s2, true);
  EXPECT_EQ(r2p, nullptr);
  EXPECT_EQ(r2c, nullptr);
  EXPECT_TRUE(slots.is_current(s1));
  EXPECT_TRUE(slots.is_pending(s2));
  EXPECT_EQ(slots.reported_epoch(), 2u);
  EXPECT_EQ(slots.find_by_epoch(1u), s1);
  EXPECT_EQ(slots.find_by_epoch(2u), s2);

  // Superseding pending before IDR releases old pending (s2) while leaving current (s1) untouched.
  auto [r3p, r3c] = slots.attach(s3, true);
  EXPECT_EQ(r3p, s2);
  EXPECT_EQ(r3c, nullptr);
  EXPECT_TRUE(slots.is_current(s1));
  EXPECT_TRUE(slots.is_pending(s3));

  // Promoting s3 on its first IDR swaps s3 -> current and returns s1 to release.
  auto old = slots.promote_pending(s3);
  EXPECT_EQ(old, s1);
  EXPECT_TRUE(slots.is_current(s3));
  EXPECT_EQ(slots.pending, nullptr);
  EXPECT_EQ(slots.reported_epoch(), 3u);
}

TEST(SplitHandoffTest, FailureDetachAndSessionBoundariesLeaveNoLeaks) {
  struct mock_att_t {
    std::uint64_t epoch;
  };
  split::handoff_slots_t<mock_att_t> slots;

  auto s1 = std::make_shared<mock_att_t>(mock_att_t {10});
  auto s2 = std::make_shared<mock_att_t>(mock_att_t {11});
  auto s3 = std::make_shared<mock_att_t>(mock_att_t {12});

  slots.attach(s1, false);
  slots.attach(s2, true);

  // Pending failure drops only pending and keeps current streaming undisturbed.
  const auto drop_pending = slots.drop(s2);
  EXPECT_TRUE(drop_pending.matched);
  EXPECT_TRUE(drop_pending.was_pending);
  EXPECT_FALSE(drop_pending.promoted_pending);
  EXPECT_TRUE(slots.is_current(s1));
  EXPECT_EQ(slots.pending, nullptr);

  // Current failure while pending is warming promotes pending instead of going empty.
  slots.attach(s3, true);
  const auto drop_current = slots.drop(s1);
  EXPECT_TRUE(drop_current.matched);
  EXPECT_FALSE(drop_current.was_pending);
  EXPECT_TRUE(drop_current.promoted_pending);
  EXPECT_TRUE(slots.is_current(s3));
  EXPECT_EQ(slots.pending, nullptr);

  // Cross-seat upfront DETACH clears current; next ATTACH installs cleanly with zero overlap.
  EXPECT_EQ(slots.detach_by_epoch(12u), s3);
  EXPECT_EQ(slots.current, nullptr);
  EXPECT_EQ(slots.reported_epoch(), 0u);

  // Session boundary promotes pending and releases superseded current; clear_all drains both.
  auto s4 = std::make_shared<mock_att_t>(mock_att_t {13});
  auto s5 = std::make_shared<mock_att_t>(mock_att_t {14});
  slots.attach(s4, false);
  slots.attach(s5, true);
  EXPECT_EQ(slots.promote_pending_if_any(), s4);
  EXPECT_TRUE(slots.is_current(s5));
  EXPECT_EQ(slots.pending, nullptr);

  auto s6 = std::make_shared<mock_att_t>(mock_att_t {15});
  slots.attach(s6, true);
  auto [end_p, end_c] = slots.clear_all();
  EXPECT_EQ(end_p, s6);
  EXPECT_EQ(end_c, s5);
  EXPECT_EQ(slots.current, nullptr);
  EXPECT_EQ(slots.pending, nullptr);
}

#endif
