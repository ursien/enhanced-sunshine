# Enhanced Sunshine Architecture

This document explains the technical design of Enhanced Sunshine (`v2026.914.233613-h8`) and the six patch layers applied on top of upstream [`SunshineStream/Sunshine`](https://github.com/SunshineStream/Sunshine) `v2026.914.233613` (`63d35f702ee9e362e43263742981836ec0710384`).

All six patches live verbatim under [`hydra/third-party/sunshine/patches/`](../../hydra/third-party/sunshine/patches/) and are compiled and verified on Windows with 29 dedicated GoogleTest unit tests.

---

## 1. Resilient Display Re-Resolution & Wait (`Patch 0001`)

**Files:** `src/video.h`, `src/video.cpp`, `src/platform/windows/display.h`, `src/platform/windows/display_base.cpp`, `tests/unit/test_video.cpp`

### Problem in Stock Behavior
When capture re-initializes on Windows (display disabled/re-enabled, virtual display toggled, GDI `\\.\DISPLAY*` renumbered, or Desktop Duplication returning transient `E_ACCESSDENIED` during a mode switch or secure-desktop transition), `refresh_displays()` matches only the stale active display name and falls back to index `0`. In multi-monitor or multi-seat setups, that silently switches a Moonlight client onto another monitor—and stays stuck there even after the intended monitor returns.

### Design
1. **Configured-display tracking (`following_configured`):** Once `display_device::map_output_name(output_name)` resolves on capture start (or after an explicit hotkey returns to it), every capture re-init refreshes `platf::display_names()` first and re-resolves `output_name` by stable `libdisplaydevice` device identity (`{uuid}`), following Windows GDI renumbering and name reuse.
2. **Wait instead of index-0 fallback:** If the configured display is temporarily absent, capture keeps RTSP/ENet alive and retries every 200 ms instead of falling back to display `0`. Explicit `Ctrl+Alt+Shift+F1..F13` hotkey switches and session shutdown (including on the synchronous capture path) remain honored.
3. **Stock behavior preserved when unconfigured:** When `output_name` is empty or legacy `"0"`, capture remains on the active display while enumerated and keeps standard index-0 fallback if removed.
4. **Transient DXGI `E_ACCESSDENIED` tolerance during enumeration:** In `display_base.cpp`, `accept_duplication_test_status()` keeps attached outputs that transiently return `E_ACCESSDENIED` (`0x80070005`) during `enumeration_only == true`, while permanently incompatible failures (`DXGI_ERROR_UNSUPPORTED`, `E_INVALIDARG`, etc.) stay excluded. Actual capture open (`enumeration_only == false`) still requires `DuplicateOutput()` to return `S_OK`.

---

## 2. Live In-Place & Cross-Adapter Display Retargeting (`Patches 0004–0005`)

**Files:** `src/platform/common.h`, `src/platform/windows/display.h`, `src/platform/windows/display_base.cpp`, `src/platform/windows/display_vram.cpp`, `src/video.h`, `src/video.cpp`, `src/nvhttp.cpp`, `tests/unit/test_video.cpp`

### Live Retarget (`Patch 0004`)
- Guards `config::video.output_name` and `adapter_name` behind a mutex with a monotonic `target_generation` counter and `force_encoder_reprobe` flag.
- Exposes loopback-only mTLS endpoints (`POST /api/hydra/retarget` and `POST /api/hydra/retarget/cross-adapter`) on `nvhttp::https_server` (verifying both client certificate and `net::from_address == net::PC`).
- Advancing `target_generation` interrupts active async and sync capture loops cleanly, resets configured-display tracking, republishes `touch_port` and HDR metadata, and transitions capture without restarting `sunshine.exe` or disconnecting Moonlight.

### Cross-Adapter Two-Tier Encoder Planner (`Patch 0005`)
To support live retargeting across heterogeneous graphics adapters (for example, NVIDIA dGPU ↔ AMD/Intel iGPU) without dropping the active RTSP/ENet session, `capture_async()` decouples per-reinit encoder selection from startup `chosen_encoder`:

1. **Tier 1 — Zero-copy native hardware encoder:** Re-selects a compatible hardware encoder on the target display's own adapter (`NVENC` ↔ `AMF` ↔ `QuickSync`) using a cached, side-effect-free on-demand `validate_config()` probe isolated onto a private packet queue.
2. **Tier 2 — Cross-adapter D3D11 bridge:** Whenever the capture adapter cannot encode the already-negotiated codec, chroma subsampling, or bit depth (for example, AV1 or YUV 4:4:4 on an adapter without hardware support, or an encoder-less display adapter), stages captured frames on an encoder-thread D3D11 device on the capture adapter and uploads to an alternate hardware encode adapter (preferring the prior working adapter), preserving HDR FP16 PQ shaders, SDR, rotation, scaling, and cursor rendering.
3. **Stream integrity across reinit:** Forces an IDR keyframe on every new encode session without an unnecessary black-frame flash, filters stale pre-reinit RFI ranges, and keeps AVCodec SPS/VPS replacement buffers alive across session teardown (`packet_raw_t::replacements_owner`).

---

## 3. Session-Independent Endpoint / Source Split (`Patch 0006`)

**Files:** `src/split/{wire,endpoint,handoff,probe_cache,source}.{h,cpp}`, hooks in `src/main.cpp`, `src/display_device.cpp`, `src/stream.cpp`, `src/nvhttp.cpp`, `src/video.*`, `src/config.*`, `src/platform/windows/{display_base,misc}.cpp`, `tests/unit/test_split.cpp`

### Why Split at the Mail Bus
On Windows, Desktop Duplication (`IDXGIOutputDuplication`), `SendInput`, virtual gamepads (`ViGEmBus` / `libvirtualhid`), and WASAPI loopback are bound to an interactive Windows session, whereas what a Moonlight client actually needs to stay connected is the **protocol state** (HTTPS launch/resume, RTSP, ENet control peer, UDP media sockets, AES ciphers, sequence numbers, and a monotonic frame counter).

Enhanced Sunshine runs the **same `sunshine.exe` binary** in two roles cut cleanly at Sunshine's in-process mail bus:

```text
  Moonlight Client (LAN / Tailscale)
         │  HTTPS / RTSP / ENet / UDP (RTP + FEC + AES)
         ▼
┌──────────────────────────────────────────────────────────────────────┐
│  sunshine.exe  [split_role = endpoint]  (Session 0, SYSTEM)          │
│  • Owns client connection, ciphers, sequence numbers, frame counter  │
│  • No display, no GPU encoder, no audio capture, no input injection  │
│  • IDR-gated make-before-break handoff & pad-state replay            │
└───────────────▲────────────────────────────────────▲─────────────────┘
                │ Attach Channel                     │ Source Link
                │ (SYSTEM-only overlapped pipe)      │ (SYSTEM-only overlapped pipe)
                │ ATTACH / DETACH / END / RETARGET   │ HELLO / VIDEO / AUDIO / HDR
                │ STATE / SESSION_* / SOURCE_*       │ START / STOP / IDR / RFI / INPUT
                │                                    │
┌───────────────┴──────────────┐      ┌──────────────┴───────────────────────────┐
│  Orchestrator (e.g. Hydra)   │      │  sunshine.exe --source <pipe>            │
│  • Creates pipes & launches  │      │  (Interactive Windows User Session)      │
│    sources in target session │      │  • DXGI capture + HW encode (0001/04/05) │
│  • Never sees/parses media   │      │  • Adapter-keyed encoder probe cache     │
└──────────────────────────────┘      │  • WASAPI loopback + input/pad injection │
                                      └──────────────────────────────────────────┘
```

### Role Behavior
- **Endpoint (`split_role = endpoint`, `split_attach_pipe = \\.\pipe\...`):**
  - Skips tray, `libvirtualhid` license query, `display_device::init`, `nvprefs`, `platf::init`, input/gamepad init, and encoder probing.
  - Connects to the attach channel (verifying `GetNamedPipeServerProcessId` runs as `LocalSystem`), and opens its client listeners only after the first attached source reports its hardware encoder capabilities (`HELLO`).
  - Maps each attached source's frame numbers onto its own monotonically increasing frame series; suppresses frames from a new source until its first IDR arrives; translates any RFI predating the current source into an IDR request; replays neutral gamepad arrivals to each new source.
  - **Make-before-break handoff (`src/split/handoff.h`):** When a replacement source attaches while a live source is actively delivering (without an upfront `DETACH`), the endpoint stages the replacement as `pending` and keeps the active source streaming until the replacement delivers its first IDR frame, cutting same-seat picture gaps to ~1 frame. Upfront `DETACH` releases the departing source immediately for strict cross-seat / sign-out isolation.
  - **Attach-channel resilience:** If the orchestrator restarts and the attach channel drops, the endpoint keeps both the live Moonlight session and the current source running and reconnects every 250 ms, reporting `STATE` on reconnect for clean adoption.
- **Source (`sunshine.exe "<source.conf>" --source \\.\pipe\<name>`):**
  - Runs inside the target Windows session with no network listeners.
  - Restores hardware encoder capabilities in `< 1 ms` from an **adapter-keyed probe cache** (`src/split/probe_cache.*`, keyed by DXGI adapter LUID, PCI vendor/device ID, UMD driver version, Sunshine build version, and codec config), self-healing via full re-probe on any mismatch, `RETARGET`, or unexpected capture exit.
  - Skips redundant all-monitor `test_dxgi_duplication` probes inside `platf::display_names()`, validating Desktop Duplication once on the configured output in `display_base_t::init()` and reusing the D3D11 device.
  - Runs `streaming_will_start()` / `streaming_will_stop()` paired 1-for-1 in the interactive session (cleanly restoring Mouse Keys on headless seats).
  - On `STOP` or link close, resets all held keyboard keys, mouse buttons, touch contacts, and pads (`input::reset`) before exiting.
- **Standard non-split compatibility:** Starting `sunshine.exe` without `split_role` or `--source` behaves identically to a normal single-process Sunshine worker.

### Attach-Channel & Source-Link Wire Framing
Every message on both overlapped byte-mode named pipes uses `[u32 type][u32 length][payload]` (little-endian, max payload 64 MiB):

- **Attach channel (Orchestrator ⇄ Endpoint):** `ATTACH (1)`, `DETACH (2)`, `END (3)`, `RETARGET (4)` inbound; `SESSION_STARTED (10)`, `SESSION_ENDED (11)`, `SOURCE_LOST (12)`, `STATE (13)`, `SOURCE_STREAMING (14)` outbound.
- **Source link (Source ⇄ Endpoint):** `HELLO (20)`, `VIDEO (21)`, `AUDIO (22)`, `HDR (23)`, `FEEDBACK (24)`, `STOPPED (25)` from source; `START (30)`, `IDR (31)`, `RFI (32)`, `INPUT (33)`, `STOP (34)`, `RETARGET (35)` from endpoint.

---

## 4. `libvirtualhid` Licensing Boundary & Fast-Fail (`Patches 0002–0003`)

- **Patch `0002`:** Drops the `#include` of LizardByte's source-available `lvh_windows_broker_config.hpp` from MIT-licensed `windows_license.cpp` (leaving the two purchase/account status URLs empty while keeping broker license checks and the driver channel intact). Before compiling, `hydra/build-windows.sh` removes the unused source-available driver/broker paths (`LB_SAL_PATHS` in `hydra/upstream.env`) and verifies via `ninja -t deps` that zero compiled translation units depend on them.
- **Patch `0003`:** Checks Windows SCM service state on the first `ERROR_FILE_NOT_FOUND` for `\\.\pipe\libvirtualhid_broker` instead of spinning through 500 `Sleep(10)` retries (~7.8 s per call × 3 calls = ~24 s), and skips broker license queries when `gamepad_driver = vigembus` is configured.
