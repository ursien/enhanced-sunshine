# Building & Running Enhanced Sunshine on Windows

Enhanced Sunshine is built reproducibly on Windows x64 using MSYS2 UCRT64 and the scripts under [`hydra/third-party/sunshine/`](../../hydra/third-party/sunshine/).

---

## 1. Prerequisites (Install Once)

1. **[MSYS2](https://www.msys2.org/)** installed at `C:\msys64`.
2. **Native Windows Node.js LTS** (`winget install OpenJS.NodeJS.LTS`) — required by upstream Sunshine's CMake configuration even when skipping the Web UI (`MSYS2`'s own `nodejs` is rejected by upstream CMake).

---

## 2. One-Command Build from This Repository

From PowerShell on Windows:

```powershell
powershell -ExecutionPolicy Bypass -File hydra\third-party\sunshine\build-windows.ps1
```

### What the Build Script Does
1. Verifies/installs pinned MSYS2 UCRT64 build dependencies.
2. Checks out upstream `SunshineStream/Sunshine` at the exact `UPSTREAM_TAG` / `UPSTREAM_COMMIT` in [`hydra/third-party/sunshine/upstream.env`](../../hydra/third-party/sunshine/upstream.env) (`core.autocrlf=false`).
3. Deletes unused non-redistributable `LB_SAL_PATHS` from the local `libvirtualhid` checkout and applies `hydra/third-party/sunshine/patches/0001..0006` in order.
4. Builds (or reuses the cached) **hardware-encoder-only FFmpeg** from pinned `LizardByte/build-deps` (`NVENC`, `AMF`, `QuickSync`, `Media Foundation`) and asserts `libx264.a`, `libx265.a`, `libSvtAv1Enc.a`, and `libhdr10plus.a` are absent.
   - To compare against or build with upstream's prebuilt FFmpeg (including software encoders), pass:
     ```powershell
     powershell -ExecutionPolicy Bypass -File hydra\third-party\sunshine\build-windows.ps1 -FfmpegMode upstream-prebuilt
     ```
5. Configures CMake with `-DSUNSHINE_ENABLE_TRAY=OFF -DBUILD_DOCS=OFF -DDOTNET_EXECUTABLE=OFF -DBUILD_WERROR=ON` and builds `sunshine.exe` + `test_sunshine.exe`.
6. Runs automated gates:
   - **`ninja -t deps` Corresponding Source gate:** fails the build if any compiled translation unit depends on any excluded `LB_SAL_PATHS` file.
   - **`ldd` linkage gate:** allows only Windows system DLLs + `zlib1.dll`.
   - **GoogleTest unit-test gate:** runs all 29 Enhanced Sunshine tests (`VideoRefreshDisplaysTest.*`, `VideoLiveRetargetTest.*`, `SplitWireTest.*`, `SplitProbeCacheTest.*`, `SplitHandoffTest.*`) plus the upstream unit-test suite.
7. Strips `sunshine.exe` and writes outputs under `C:\hydra-sunshine-build\out\<version>\`:
   - `stage\` — `sunshine.exe`, `zlib1.dll`, `LICENSE`, `NOTICE`, `THIRD-PARTY-LICENSES.txt`, `assets\apps.json`, `assets\*.png`, `assets\shaders\directx\**`
   - `sunshine.unstripped.exe` — unstripped symbols (not redistributed)
   - `build-provenance.json` — exact upstream commits, hashes, and MSYS2 package + `pactree` dependency versions

---

## 3. Building Offline from the GPL-3.0 Corresponding Source Archive

Every published version's complete Corresponding Source archive (`sunshine-<version>-source.tar.gz`) is hosted permanently at [https://hydramultiseat.com/download/open-source/](https://hydramultiseat.com/download/open-source/) with its `.sha256` checksum:

```powershell
# Verify checksum
certutil -hashfile sunshine-2026.914.233613-h8-source.tar.gz SHA256

# Extract and build offline from the bundled upstream/ tree
tar -xzf sunshine-2026.914.233613-h8-source.tar.gz
powershell -ExecutionPolicy Bypass -File sunshine-2026.914.233613-h8-source\hydra\third-party\sunshine\build-windows.ps1 `
  -SourceDir sunshine-2026.914.233613-h8-source\upstream
```

---

## 4. Running Your Own Build

### Standalone (Outside Hydra)
Enhanced Sunshine is built without the Sunshine tray icon or Web UI (headless worker configuration). You can run it directly with any standard Sunshine configuration file:

```powershell
.\sunshine.exe path\to\sunshine.conf
```

For interactive desktop setup with a Web UI and system tray, upstream [`SunshineStream/Sunshine`](https://github.com/SunshineStream/Sunshine) remains the recommended interactive desktop installer.

### Using a Self-Built or Modified `sunshine.exe` with Hydra Multi-Seat
Hydra verifies cryptographic hashes only on its own bundled component copy. To run your own modified build (or stock Sunshine) with Hydra:

1. Place your built `sunshine.exe`, `zlib1.dll`, and `assets\` folder in a directory of your choice (or install standard Sunshine).
2. In Hydra Panel, open **Streaming settings** and choose **"Use standard Sunshine instead"**, pointing Hydra to your installation.

Nothing in Hydra's license agreement restricts your rights under GPL-3.0 to modify and run Enhanced Sunshine.
