# Enhanced Sunshine

**A Windows-focused, GPL-3.0 build of [Sunshine](https://github.com/SunshineStream/Sunshine) engineered to stream an independent Windows desktop over Moonlight while someone else continues using your PC—with resilient display tracking, live cross-adapter retargeting, and sessions that survive Windows sign-out and seat transitions.**

Maintained by [URSIEN](https://hydramultiseat.com) for [Hydra Multi-Seat](https://hydramultiseat.com), and published as free open-source software under the **GNU General Public License v3.0 (GPL-3.0-only)**.

> **Upstream attribution & non-affiliation:** Enhanced Sunshine is a modified version of [SunshineStream/Sunshine](https://github.com/SunshineStream/Sunshine) (currently based on tag `v2026.914.233613`, commit `63d35f70`). It is **not affiliated with or endorsed by LizardByte or the Sunshine project**.

---

## Why Enhanced Sunshine Exists

Upstream Sunshine is an outstanding self-hosted game stream host for [Moonlight](https://moonlight-stream.org/), designed primarily around a single interactive Windows desktop session streaming a mostly static monitor.

When streaming multi-monitor, multi-GPU, or multi-seat Windows workstations—where displays are renumbered, moved between users, switched between physical and virtual monitors, or locked and signed out—several structural gaps show up:

1. **Display renumbering and transient access errors break capture:** When Windows renumbers `\\.\DISPLAY*` indices or DXGI `DuplicateOutput()` transiently returns `E_ACCESSDENIED` during mode switches or secure-desktop transitions, capture can silently fall back to display index `0` instead of following the intended display.
2. **Changing displays or GPUs drops the Moonlight stream:** Switching capture from one monitor to another—especially across graphics adapters (e.g., an iGPU and a discrete NVIDIA/AMD GPU)—normally requires restarting Sunshine and reconnecting Moonlight.
3. **Windows session boundaries kill the stream:** Because Desktop Duplication, WASAPI loopback, and input injection are session-scoped on Windows, a process tied to one user session cannot outlive sign-out, Switch User, or moving a remote display to another workstation session.
4. **Startup stalls without optional virtual-HID broker:** On systems without LizardByte's optional `libvirtualhid_broker` service installed, repeated named-pipe retries add ~24 seconds of synchronous startup delay before encoder probing and HTTP listen.

Enhanced Sunshine addresses these problems with a minimal, auditable, unit-tested patch series on top of upstream Sunshine—without changing Moonlight protocol compatibility.

---

## Key Improvements & Practical Benefits

| Enhancement | What Changed | Practical Benefit |
|---|---|---|
| **1. Resilient Display Re-Resolution & Wait** (`Patch 0001`) | Re-resolves configured `output_name` via `libdisplaydevice` on every capture re-init; keeps outputs with transient DXGI `E_ACCESSDENIED` enumerated; waits cleanly on 200 ms retries instead of silently jumping to display `0`. | Streams stay locked to the intended physical or virtual monitor across GDI renumbering, resolution/HDR mode switches, and UAC/secure-desktop transitions—never leaking another monitor. Explicit `Ctrl+Alt+Shift+F1..F13` hotkeys and stock unconfigured fallback still work normally. |
| **2. Session-Independent Endpoint / Source Split** (`Patch 0006`) | Splits `sunshine.exe` cleanly at Sunshine's internal mail bus into two roles: a Session-0 **endpoint** (owns HTTPS/RTSP/ENet/UDP, ciphers, sequence numbers, and monotonic frame counter) and a replaceable in-session **source** (capture, hardware encode, WASAPI loopback, and input injection over an overlapped local pipe). | A Moonlight connection stays live across Windows sign-out, Switch User, seat moves, and Clone/Extra display transitions. Same-seat replacements use **IDR-gated make-before-break handoffs** (~1 frame picture gap), while cross-seat transitions detach cleanly and reset held input. |
| **3. Live In-Place & Cross-Adapter Display Retargeting** (`Patches 0004–0005`) | Adds loopback mTLS `POST /api/hydra/retarget` and decouples per-reinit encoder selection from startup `chosen_encoder` via a two-tier planner: **Tier 1** zero-copy native hardware encoder re-selection (`NVENC` ↔ `AMF` ↔ `QuickSync`), and **Tier 2** D3D11 cross-adapter staging/upload bridge when the capture GPU lacks the negotiated codec/chroma/HDR mode. | Move an active stream between displays on the same GPU or across heterogeneous GPUs without restarting `sunshine.exe` or disconnecting Moonlight. Forces a clean IDR keyframe without black-frame flashes. |
| **4. Adapter-Keyed Encoder Probe Cache** (`Patch 0006`) | Caches hardware encoder capability probes per DXGI adapter LUID, PCI vendor/device ID, driver version, build version, and codec config, with automatic invalidation on config/driver change or capture failure. | Eliminates 14–19 s cold encoder probe stalls on subsequent source launches (`< 1 ms` restore), making session transitions and source swaps fast. |
| **5. Fast Startup Without Optional HID Broker** (`Patch 0003`) | Checks Windows SCM service state on the first `ERROR_FILE_NOT_FOUND` for `\\.\pipe\libvirtualhid_broker` and skips broker license queries when `gamepad_driver = vigembus` is configured. | Removes ~24 s of unnecessary synchronous startup wait on machines without the optional broker service, while preserving full retry behavior whenever the broker is installed and running. |
| **6. Hardware-Encoder-Only FFmpeg & Clean Licensing** (`Patch 0002`, `hw-only`) | Builds FFmpeg from pinned `LizardByte/build-deps` with hardware encoder wrappers only (`NVENC`, `AMF`, `QuickSync`, `Media Foundation`; no software `libx264`/`libx265`/`SVT-AV1`), and excludes non-redistributable `libvirtualhid` driver/broker files from compilation and Corresponding Source. | Smaller, auditable binary with strict GPL-3.0 compliance and verified `ninja -t deps` + `ldd` gates. Anyone building from source can opt into upstream prebuilt FFmpeg with `-FfmpegMode upstream-prebuilt`. |

All 6 patches carry **29 GoogleTest unit tests** (`VideoRefreshDisplaysTest.*`, `VideoLiveRetargetTest.*`, `SplitWireTest.*`, `SplitProbeCacheTest.*`, `SplitHandoffTest.*`) run as a hard gate on every build.

---

## How Enhanced Sunshine Relates to Hydra Multi-Seat

It is important to draw a clear line between this open-source project and our commercial product:

- **Enhanced Sunshine (this repository — Open Source, GPL-3.0-only):**  
  The standalone Windows streaming host (`sunshine.exe`) based on Sunshine. You have full rights under GPL-3.0 to inspect, modify, rebuild, and redistribute it at no charge, and to run it standalone with Moonlight or with your own tooling.
- **[Hydra Multi-Seat](https://hydramultiseat.com) (Commercial Windows Software):**  
  A separate multi-seat platform for Windows that lets multiple people use one PC simultaneously—each with their own independent desktop session, monitors, keyboard/mouse, audio, and optional remote workstations over Moonlight (on TVs, laptops, tablets, or away from home over private networks like Tailscale).

Hydra bundles Enhanced Sunshine as an **isolated worker component** (`C:\ProgramData\Hydra\streaming\worker\<version>\`) and communicates with it strictly as an independent external process (configuration files, command-line flags, loopback mTLS GameStream routes, and a documented local control pipe). Hydra never modifies a user's own `%ProgramFiles%\Sunshine` installation, and Hydra users can switch to their own standard or self-built Sunshine binary at any time via **"Use standard Sunshine instead"** in Hydra's streaming settings.

If you are looking for turnkey multi-user remote workstations on one Windows PC—without manually managing sessions, virtual displays, per-seat audio, or worker pipes—take a look at **[Hydra Multi-Seat](https://hydramultiseat.com/remote-workstation/)**.

---

## Current Release

| Field | Value |
|---|---|
| **Release** | `v2026.914.233613-h8` ([Release Notes](https://github.com/ursien/enhanced-sunshine/releases/tag/v2026.914.233613-h8)) |
| **Upstream Base** | `SunshineStream/Sunshine` tag `v2026.914.233613` (`63d35f702ee9e362e43263742981836ec0710384`) |
| **FFmpeg Build Mode** | `hw-only` (`LizardByte/build-deps` `v2026.910.121303`, commit `a1fe2841`) |
| **Complete GPL-3.0 Corresponding Source** | [`sunshine-2026.914.233613-h8-source.tar.gz`](https://hydramultiseat.com/download/open-source/sunshine-2026.914.233613-h8-source.tar.gz) ([`.sha256`](https://hydramultiseat.com/download/open-source/sunshine-2026.914.233613-h8-source.tar.gz.sha256)) |
| **Corresponding Source SHA-256** | `89659124accbf5f85d24fe5990a10078adf4c34c24f8c0339ec0d3e1a59c10fb` |
| **All Open-Source Releases** | [hydramultiseat.com/download/open-source/](https://hydramultiseat.com/download/open-source/) |

---

## Documentation

- [**Architecture & Technical Deep Dive**](docs/enhanced-sunshine/architecture.md) — Endpoint/source split design, attach-channel & source-link pipe protocol, two-tier cross-adapter encoder selection, IDR-gated make-before-break handoff, and display recovery semantics.
- [**Building & Running on Windows**](docs/enhanced-sunshine/building.md) — One-command reproducible MSYS2 UCRT64 build, building from the Corresponding Source tarball, running unit tests, and running standalone or inside Hydra.
- [**Changelog**](CHANGELOG.md) — Revision history (`h2` through `h8`).
- [**Security & CVE Maintenance**](SECURITY.md) — How we track upstream Sunshine, OpenSSL, FFmpeg, and linked library security advisories.

---

## Quick Start: Building on Windows

Prerequisites (installed once):
- [MSYS2](https://www.msys2.org/) at `C:\msys64`
- Native Windows Node.js LTS (`winget install OpenJS.NodeJS.LTS`)

Run from PowerShell:
```powershell
powershell -ExecutionPolicy Bypass -File hydra\third-party\sunshine\build-windows.ps1
```

To build with upstream's prebuilt FFmpeg (including software encoders) instead of `hw-only`:
```powershell
powershell -ExecutionPolicy Bypass -File hydra\third-party\sunshine\build-windows.ps1 -FfmpegMode upstream-prebuilt
```

See [docs/enhanced-sunshine/building.md](docs/enhanced-sunshine/building.md) for offline builds from the Corresponding Source archive, running `sunshine.exe` standalone, and verifying build outputs.

---

## License & Corresponding Source

- **License:** [GNU General Public License v3.0 (GPL-3.0-only)](LICENSE).
- **Modification & Attribution Notice:** [NOTICE](NOTICE).
- **Third-Party Library Licenses:** [THIRD-PARTY-LICENSES.txt](THIRD-PARTY-LICENSES.txt).
- **Complete Corresponding Source:** Every released version's full machine-readable Corresponding Source (pinned upstream Sunshine + submodules, our patches, build scripts, pinned FFmpeg `build-deps`, and exact MSYS2 `.src.tar.zst` archives for every statically linked library) is permanently published at no charge and without login at [https://hydramultiseat.com/download/open-source/](https://hydramultiseat.com/download/open-source/).

For questions, source requests, or security reports: `support@hydramultiseat.com`.
