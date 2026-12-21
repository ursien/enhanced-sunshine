# Changelog

All notable revisions of Enhanced Sunshine on top of upstream [`SunshineStream/Sunshine`](https://github.com/SunshineStream/Sunshine).

---

## `v2026.914.233613-h8` — 2026-12-20

Based on upstream `SunshineStream/Sunshine` `v2026.914.233613` (`63d35f702ee9e362e43263742981836ec0710384`), FFmpeg mode `hw-only` (`LizardByte/build-deps` `v2026.910.121303`).

### Added & Improved
- **Session-independent endpoint/source split (`Patch 0006`):** Splits `sunshine.exe` into a Session-0 **endpoint** (owning HTTPS/RTSP/ENet/UDP, ciphers, sequence numbers, and monotonic frame counters) and replaceable in-session **sources** (`--source <pipe>`) so Moonlight sessions survive Windows sign-out, Switch User, seat moves, and Clone/Extra transitions.
- **IDR-gated make-before-break handoff (`src/split/handoff.h`):** Holds the active source uninterrupted while a replacement source attaches until its first IDR arrives, cutting same-seat swap gaps to ~1 frame while preserving upfront `DETACH` isolation on cross-seat transitions.
- **Adapter-keyed encoder probe cache (`src/split/probe_cache.*`):** Caches hardware encoder capabilities per DXGI adapter LUID, PCI IDs, driver version, build version, and codec config, restoring capabilities in `< 1 ms` instead of repeating 14–19 s cold probes on every source launch, with automatic self-healing invalidation.
- **Faster source startup (`h8`):** Skips per-spawn `nvprefs` DRS load/undo contention, skips log-only `display_device::init` CCD enumeration when `dd_configuration_option = disabled`, skips throwaway all-monitor `test_dxgi_duplication` probes inside `platf::display_names()` (validating Desktop Duplication once on the configured output and reusing the D3D11 device), and pairs `streaming_will_start()`/`streaming_will_stop()` 1-for-1 in the interactive session.
- **Unit tests:** 15 GoogleTest cases covering wire framing, probe cache invalidation, and make-before-break handoff (`SplitWireTest.*`, `SplitProbeCacheTest.*`, `SplitHandoffTest.*`), bringing total Enhanced Sunshine tests to 29.

### Earlier Revisions on `v2026.914.233613` (Included in `h8`)
- **`h6` (`Patch 0005`):** Cross-adapter live display retargeting (`POST /api/hydra/retarget/cross-adapter`) with Tier 1 native hardware encoder re-selection (`NVENC` ↔ `AMF` ↔ `QuickSync`) and Tier 2 D3D11 cross-adapter staging/upload bridge (+5 GoogleTest cases).
- **`h5` (`Patch 0004`):** Loopback mTLS `POST /api/hydra/retarget` for in-place live display retargeting without restarting `sunshine.exe` or disconnecting Moonlight (+4 GoogleTest cases).
- **`h4` (`Patch 0003`):** Fast-fail `libvirtualhid` broker named-pipe connection via SCM check when the optional broker service is absent, eliminating ~24 s of startup delay.
- **`h3` (`Patch 0002`):** Remove `lvh_windows_broker_config.hpp` include from MIT `windows_license.cpp`, exclude unused `LB_SAL_PATHS` from build & Corresponding Source, and enforce `ninja -t deps` + `THIRD-PARTY-LICENSES.txt` gates.
- **`h2` (`Patch 0001`):** Re-resolve configured `output_name` on capture re-init, wait cleanly on 200 ms retries instead of falling back to display index `0`, and tolerate transient DXGI `E_ACCESSDENIED` during enumeration (+5 GoogleTest cases).
