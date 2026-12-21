#!/usr/bin/env bash
# Reproducible, idempotent Windows AMD64 build for Hydra's enhanced Sunshine worker.
# Runs inside MSYS2 UCRT64 (or invoke via build-windows.ps1 from PowerShell).
#
# Reads pinned tag, commit, FFmpeg mode, and patch series from upstream.env.
# A tag bump is updating UPSTREAM_TAG + UPSTREAM_COMMIT (and PATCHES if renamed)
# in third-party/sunshine/upstream.env.
#
# Usage (MSYS2 UCRT64 bash):
#   third-party/sunshine/build-windows.sh [options]
#
# Options:
#   --work-dir <dir>      Persistent build/cache directory (default: /c/hydra-sunshine-build)
#   --out-dir <dir>       Staged payload directory (default: <work-dir>/out/<pkg-ver>/stage)
#   --ffmpeg-mode <mode>  Override FFMPEG_MODE: upstream-prebuilt | hw-only
#   --jobs <n>            Parallel build jobs (default: nproc)
#   --skip-pacman         Skip pacman dependency installation/update
#   --skip-tests          Skip running test_sunshine.exe (not recommended)
#   --with-tray           Enable SUNSHINE_ENABLE_TRAY=ON (installs qt6-static; off by default)
#   --no-strip            Leave debug symbols in staged sunshine.exe
#   --source-dir <dir>    Build from an unpacked Corresponding Source tree (the upstream/ folder
#                         of sunshine-<ver>-source.tar.gz) instead of fetching UPSTREAM_TAG
#   -h, --help            Show this help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=upstream.env
source "${SCRIPT_DIR}/upstream.env"

WORK_DIR="/c/hydra-sunshine-build"
OUT_DIR=""
FFMPEG_MODE_OVERRIDE=""
JOBS="$(nproc 2>/dev/null || echo 4)"
SKIP_PACMAN=0
SKIP_TESTS=0
WITH_TRAY=0
NO_STRIP=0
SOURCE_DIR=""

usage() {
    sed -n '2,23p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --work-dir)     WORK_DIR="$2"; shift 2 ;;
        --out-dir)      OUT_DIR="$2"; shift 2 ;;
        --ffmpeg-mode)  FFMPEG_MODE_OVERRIDE="$2"; shift 2 ;;
        --jobs)         JOBS="$2"; shift 2 ;;
        --skip-pacman)  SKIP_PACMAN=1; shift ;;
        --skip-tests)   SKIP_TESTS=1; shift ;;
        --with-tray)    WITH_TRAY=1; shift ;;
        --no-strip)     NO_STRIP=1; shift ;;
        --source-dir)   SOURCE_DIR="$2"; shift 2 ;;
        -h|--help)      usage; exit 0 ;;
        *)              echo "build-windows.sh: unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -n "${FFMPEG_MODE_OVERRIDE}" ]]; then
    FFMPEG_MODE="${FFMPEG_MODE_OVERRIDE}"
fi
case "${FFMPEG_MODE}" in
    upstream-prebuilt|hw-only) ;;
    *) echo "build-windows.sh: invalid FFMPEG_MODE '${FFMPEG_MODE}' (expected upstream-prebuilt or hw-only)" >&2; exit 2 ;;
esac

if [[ "${MSYSTEM:-}" != "UCRT64" ]]; then
    echo "build-windows.sh: must run inside an MSYS2 UCRT64 shell (MSYSTEM=${MSYSTEM:-unset})." >&2
    echo "Use third-party/sunshine/build-windows.ps1 from PowerShell, or launch msys2_shell.cmd -ucrt64." >&2
    exit 1
fi

UPSTREAM_VER="${UPSTREAM_TAG#v}"
PACKAGE_VERSION="${UPSTREAM_VER}-${HYDRA_PATCH_REV}"
if [[ -z "${OUT_DIR}" ]]; then
    OUT_DIR="${WORK_DIR}/out/${PACKAGE_VERSION}/stage"
fi
OUT_PARENT="$(dirname "${OUT_DIR}")"
SRC_DIR="${WORK_DIR}/src"
BUILD_DIR="${WORK_DIR}/build-${PACKAGE_VERSION}-${FFMPEG_MODE}"

echo "=== Hydra Enhanced Sunshine Worker Build ==="
echo "  upstream tag    : ${UPSTREAM_TAG} (${UPSTREAM_COMMIT})"
echo "  package version : ${PACKAGE_VERSION}"
echo "  ffmpeg mode     : ${FFMPEG_MODE}"
echo "  tray enabled    : ${WITH_TRAY}"
echo "  work dir        : ${WORK_DIR}"
echo "  stage out dir   : ${OUT_DIR}"

# ── 1. Verify native Windows Node.js prerequisite ───────────────────────────────
# Upstream cmake/targets/common.cmake:51-76 requires native Windows npm/node at
# configure time even when only building sunshine + test_sunshine (MSYS2 node is rejected).
find_native_npm_dir() {
    local candidate
    for candidate in \
        "/c/Program Files/nodejs" \
        "/c/Program Files (x86)/nodejs" \
        "$(cygpath "${ProgramFiles:-C:/Program Files}/nodejs" 2>/dev/null || true)"; do
        if [[ -n "${candidate}" && -f "${candidate}/npm.cmd" && -f "${candidate}/node.exe" ]]; then
            echo "${candidate}"
            return 0
        fi
    done
    local win_npm
    win_npm="$(where.exe npm.cmd 2>/dev/null | tr -d '\r' | head -n1 || true)"
    if [[ -n "${win_npm}" ]]; then
        cygpath "$(dirname "${win_npm}")"
        return 0
    fi
    return 1
}

NATIVE_NODE_DIR="$(find_native_npm_dir || true)"
if [[ -z "${NATIVE_NODE_DIR}" ]]; then
    echo "build-windows.sh: native Windows Node.js (npm.cmd + node.exe) not found." >&2
    echo "Sunshine's CMake configure requires native Windows Node.js (MSYS2 nodejs is rejected)." >&2
    echo "Install once on the build box: winget install OpenJS.NodeJS.LTS" >&2
    exit 1
fi
export PATH="${PATH}:${NATIVE_NODE_DIR}"
NATIVE_NPM_WIN="$(cygpath -m "${NATIVE_NODE_DIR}/npm.cmd")"
echo "  native npm      : ${NATIVE_NPM_WIN}"

# ── 2. Install/update MSYS2 UCRT64 dependencies (matching upstream ci-windows.yml) ──
if [[ "${SKIP_PACMAN}" -eq 0 ]]; then
    echo "--- [1/7] Installing MSYS2 UCRT64 dependencies ---"
    # pacman-contrib (pactree) resolves the transitive static packages recorded in
    # build-provenance.json; python runs tools/sunshine_licenses.py.
    pacman_pkgs=(
        git
        pacman-contrib
        python
        mingw-w64-ucrt-x86_64-boost
        mingw-w64-ucrt-x86_64-cmake
        mingw-w64-ucrt-x86_64-cppwinrt
        mingw-w64-ucrt-x86_64-curl-winssl
        mingw-w64-ucrt-x86_64-gcc
        mingw-w64-ucrt-x86_64-miniupnpc
        mingw-w64-ucrt-x86_64-MinHook
        mingw-w64-ucrt-x86_64-nlohmann-json
        mingw-w64-ucrt-x86_64-onevpl
        mingw-w64-ucrt-x86_64-openssl
        mingw-w64-ucrt-x86_64-opus
        mingw-w64-ucrt-x86_64-toolchain
    )
    if [[ "${WITH_TRAY}" -eq 1 ]]; then
        pacman_pkgs+=(mingw-w64-ucrt-x86_64-qt6-static)
    fi
    if [[ "${FFMPEG_MODE}" == "hw-only" ]]; then
        # Extra tools matching LizardByte/build-deps ci.yml Windows-AMD64
        pacman_pkgs+=(
            diffutils
            make
            patch
            pkg-config
            mingw-w64-ucrt-x86_64-binutils
            mingw-w64-ucrt-x86_64-make
            mingw-w64-ucrt-x86_64-nasm
            mingw-w64-ucrt-x86_64-ninja
        )
    fi
    pacman -S --needed --noconfirm "${pacman_pkgs[@]}"
fi

# ── 3. Retrieve pinned upstream tag + submodules (idempotent, LF endings) ─────
mkdir -p "${WORK_DIR}"
if [[ -n "${SOURCE_DIR}" ]]; then
    # A fresh copy each run, so the patches always apply to the tree as published.
    echo "--- [2/7] Copying Corresponding Source tree ${SOURCE_DIR} ---"
    rm -rf "${SRC_DIR}"
    mkdir -p "${SRC_DIR}"
    cp -a "${SOURCE_DIR}/." "${SRC_DIR}/"
    ACTUAL_BD_COMMIT="${BUILD_DEPS_COMMIT}"
else
    echo "--- [2/7] Fetching pinned upstream ${UPSTREAM_TAG} ---"
    if [[ ! -d "${SRC_DIR}/.git" ]]; then
        git -c core.autocrlf=false clone --depth 1 --branch "${UPSTREAM_TAG}" "${UPSTREAM_REPO}" "${SRC_DIR}"
    else
        git -C "${SRC_DIR}" config core.autocrlf false
        git -C "${SRC_DIR}" reset --hard HEAD
        git -C "${SRC_DIR}" clean -fdx
        git -C "${SRC_DIR}" fetch --depth 1 --force origin "refs/tags/${UPSTREAM_TAG}:refs/tags/${UPSTREAM_TAG}"
        git -C "${SRC_DIR}" checkout --force "refs/tags/${UPSTREAM_TAG}"
    fi

    ACTUAL_COMMIT="$(git -C "${SRC_DIR}" rev-parse HEAD)"
    if [[ "${ACTUAL_COMMIT}" != "${UPSTREAM_COMMIT}" ]]; then
        echo "build-windows.sh: commit mismatch for ${UPSTREAM_TAG}!" >&2
        echo "  expected: ${UPSTREAM_COMMIT}" >&2
        echo "  actual  : ${ACTUAL_COMMIT}" >&2
        exit 1
    fi

    git -C "${SRC_DIR}" submodule sync --recursive
    git -C "${SRC_DIR}" -c core.autocrlf=false submodule update --init --recursive --depth 1
    # Patch 0002 edits the libvirtualhid submodule and step 4 deletes files inside submodules; the
    # top-level reset above does not touch submodule working trees, so restore them here too.
    git -C "${SRC_DIR}" submodule foreach --quiet --recursive 'git reset --quiet --hard && git clean --quiet -fdx'

    ACTUAL_BD_COMMIT="$(git -C "${SRC_DIR}/third-party/build-deps" rev-parse HEAD)"
    if [[ -n "${BUILD_DEPS_COMMIT:-}" && "${ACTUAL_BD_COMMIT}" != "${BUILD_DEPS_COMMIT}" ]]; then
        echo "build-windows.sh: WARNING: third-party/build-deps commit ${ACTUAL_BD_COMMIT} != pinned ${BUILD_DEPS_COMMIT}" >&2
    fi
    # Ensure build-deps tag is visible for upstream's cmake/dependencies/ffmpeg.cmake lookup.
    git -C "${SRC_DIR}/third-party/build-deps" fetch --tags --depth 1 >/dev/null 2>&1 || true
fi

# ── 4. Remove the uncompiled LB-SAL files, then apply Hydra patch series ──────
# libvirtualhid's Windows driver and broker, and the shared headers only they use, are under the
# LizardByte Source-Available License and are not part of what we build or publish. We build from
# the same tree tools/sunshine_source_bundle.py publishes: LB_SAL_PATHS (upstream.env) removed.
echo "--- [3/7] Removing uncompiled LB-SAL files and applying Hydra patches ---"
for rel in "${LB_SAL_PATHS[@]}"; do
    echo "  removing ${rel}"
    rm -rf "${SRC_DIR:?}/${rel}"
done

for patch_name in "${PATCHES[@]}"; do
    patch_file="${SCRIPT_DIR}/patches/${patch_name}"
    if [[ ! -f "${patch_file}" ]]; then
        echo "build-windows.sh: missing patch file: ${patch_file}" >&2
        exit 1
    fi
    echo "  applying ${patch_name}"
    git -C "${SRC_DIR}" apply --whitespace=nowarn "${patch_file}"
done

# ── 5. Optional hw-only FFmpeg build (cached per build-deps commit) ───────────
EXTRA_CMAKE_ARGS=()
if [[ "${FFMPEG_MODE}" == "hw-only" ]]; then
    FFMPEG_CACHE="${WORK_DIR}/ffmpeg-hw-only-${ACTUAL_BD_COMMIT}"
    FFMPEG_PREFIX="${FFMPEG_CACHE}/ffmpeg"
    if [[ ! -f "${FFMPEG_PREFIX}/lib/libavcodec.a" ]]; then
        echo "--- [4/7] Building hardware-encoder-only FFmpeg (no libx264/libx265/libsvtav1) ---"
        BD_BUILD="${WORK_DIR}/build-deps-${ACTUAL_BD_COMMIT}-hw-only"
        rm -rf "${BD_BUILD}" "${FFMPEG_CACHE}"
        mkdir -p "${FFMPEG_CACHE}"
        export MSYS2_ROOT="${MSYS2_ROOT:-C:/msys64}"
        cmake \
            -B "${BD_BUILD}" \
            -S "${SRC_DIR}/third-party/build-deps" \
            -G "MSYS Makefiles" \
            -DBUILD_ALL=OFF \
            -DBUILD_FFMPEG=ON \
            -DBUILD_FFMPEG_X264=OFF \
            -DBUILD_FFMPEG_X265=OFF \
            -DBUILD_FFMPEG_SVT_AV1=OFF \
            -DCMAKE_INSTALL_PREFIX="${FFMPEG_CACHE}" \
            -DPARALLEL_BUILDS="${JOBS}"
        make -C "${BD_BUILD}" --jobs="${JOBS}"
        make -C "${BD_BUILD}" install
    else
        echo "--- [4/7] Reusing cached hw-only FFmpeg at ${FFMPEG_PREFIX} ---"
    fi
    for forbidden in libx264.a libx265.a libSvtAv1Enc.a libhdr10plus.a; do
        if [[ -e "${FFMPEG_PREFIX}/lib/${forbidden}" ]]; then
            echo "build-windows.sh: forbidden software encoder archive present in hw-only FFmpeg: ${forbidden}" >&2
            exit 1
        fi
    done
    EXTRA_CMAKE_ARGS+=("-DFFMPEG_PREPARED_BINARIES=$(cygpath -m "${FFMPEG_PREFIX}")")
else
    echo "--- [4/7] Using upstream prebuilt FFmpeg from LizardByte/build-deps ---"
fi

# ── 6. Configure and build Sunshine + unit tests ──────────────────────────────
echo "--- [5/7] Configuring and building sunshine + test_sunshine ---"
TRAY_OPT="OFF"
if [[ "${WITH_TRAY}" -eq 1 ]]; then
    TRAY_OPT="ON"
fi

# -DDOTNET_EXECUTABLE=OFF skips WiX 4.0.4 NuGet restore during configure when dotnet is
# installed on the build box (Hydra builds sunshine + test_sunshine, not upstream's MSI).
# -DSUNSHINE_COMPILE_OPTIONS=-Wno-error=deprecated-declarations keeps -DBUILD_WERROR=ON
# across both sunshine and test_sunshine (tests/CMakeLists.txt overwrites CMAKE_CXX_FLAGS)
# while tolerating MSYS2 UCRT64 OpenSSL 4.1.1's deprecation warning on upstream
# ASN1_STRING_length in src/crypto.cpp:417 and tests/unit/test_crypto.cpp:43.
BRANCH="hydra" \
BUILD_VERSION="${PACKAGE_VERSION}" \
COMMIT="${UPSTREAM_COMMIT}+hydra-${HYDRA_PATCH_REV}" \
cmake \
    -B "${BUILD_DIR}" \
    -G Ninja \
    -S "${SRC_DIR}" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DBUILD_WERROR=ON \
    -DSUNSHINE_COMPILE_OPTIONS:STRING=-Wno-error=deprecated-declarations \
    -DBUILD_DOCS=OFF \
    -DDOTNET_EXECUTABLE=OFF \
    -DSUNSHINE_ASSETS_DIR=assets \
    -DSUNSHINE_ENABLE_TRAY="${TRAY_OPT}" \
    -DNPM="${NATIVE_NPM_WIN}" \
    -DSUNSHINE_PUBLISHER_NAME="URSIEN LTDA (Hydra Multi-Seat)" \
    -DSUNSHINE_PUBLISHER_WEBSITE="https://hydramultiseat.com" \
    -DSUNSHINE_PUBLISHER_ISSUE_URL="https://hydramultiseat.com/support" \
    ${EXTRA_CMAKE_ARGS[@]+"${EXTRA_CMAKE_ARGS[@]}"}

ninja -C "${BUILD_DIR}" -j "${JOBS}" sunshine test_sunshine

# Gate (Corresponding Source): no compiled translation unit may depend on a path the source bundle
# leaves out. Ninja keeps every TU's depfile (source plus each header it included) in its deps log.
# Native ninja.exe writes CRLF and may write backslashes.
echo "--- Checking compiled sources against the Corresponding Source ---"
mapfile -t dep_paths < <(ninja -C "${BUILD_DIR}" -t deps | tr -d '\r' | awk '/^    / { sub(/^ +/, ""); gsub(/\\/, "/"); print }' | sort -u)
# grep reads to EOF (no -q): with pipefail, an early exit would SIGPIPE printf and fail a valid build.
if ! printf '%s\n' ${dep_paths[@]+"${dep_paths[@]}"} | grep 'libvirtualhid/src/platform/windows/windows_backend\.cpp$' >/dev/null; then
    echo "build-windows.sh: ninja recorded no dependencies for libvirtualhid's windows_backend.cpp; cannot check them" >&2
    exit 1
fi
excluded_re="$(printf '(^|/)%s(/|$)|' "${LB_SAL_PATHS[@]}" | sed 's/[.+]/\\&/g; s/|$//')"
excluded_rc=0
excluded_deps="$(printf '%s\n' "${dep_paths[@]}" | grep -E "${excluded_re}")" || excluded_rc=$?
if [[ "${excluded_rc}" -ge 2 ]]; then
    echo "build-windows.sh: could not check the compiled dependencies (grep exit ${excluded_rc})" >&2
    exit 1
fi
if [[ "${excluded_rc}" -eq 0 ]]; then
    echo "build-windows.sh: compiled sources depend on files left out of the Corresponding Source:" >&2
    echo "${excluded_deps}" >&2
    exit 1
fi
echo "  ${#dep_paths[@]} compiled source and header files, all in the Corresponding Source"

# ── 7. Verify Windows DLL linkage (matching upstream ci-windows.yml) ──────────
echo "--- [6/7] Checking Windows DLL linkage and running unit tests ---"
LINKAGE="$(ldd "${BUILD_DIR}/sunshine.exe")"
echo "${LINKAGE}"
UNEXPECTED_DEPS="$(awk '
    BEGIN { IGNORECASE = 1 }
    $1 == "zlib1.dll" { next }
    $1 ~ /^api-ms-win-/ { next }
    $1 ~ /^ext-ms-win-/ { next }
    $0 ~ /=>[[:space:]]+not found/ { print }
    $0 ~ /=>[[:space:]]+\/(clangarm64|clang64|mingw32|mingw64|ucrt64)\/bin\// { print }
' <<< "${LINKAGE}")"
if [[ -n "${UNEXPECTED_DEPS}" ]]; then
    echo "build-windows.sh: unexpected non-packaged runtime DLL dependencies in sunshine.exe:" >&2
    echo "${UNEXPECTED_DEPS}" >&2
    exit 1
fi

# Whether the build box has an NVIDIA, AMD or Intel display adapter (PCI vendor 10DE/1002/8086).
has_gpu() {
    local count
    count="$(MSYS2_ARG_CONV_EXCL='*' powershell.exe -NoProfile -NonInteractive -Command \
        '@(Get-CimInstance Win32_VideoController | Where-Object { $_.PNPDeviceID -match "^PCI\\VEN_(10DE|1002|8086)" }).Count' \
        2>/dev/null | tr -d '\r' || true)"
    [[ "${count}" =~ ^[0-9]+$ && "${count}" -gt 0 ]]
}

if [[ "${SKIP_TESTS}" -eq 0 ]]; then
    (
        cd "${BUILD_DIR}/tests"
        # Hard gate: our continuous-streaming, live-retarget and endpoint/source split tests must pass.
        ./test_sunshine.exe --gtest_color=yes --gtest_filter='VideoRefreshDisplaysTest.*:VideoLiveRetargetTest.*:SplitWireTest.*:SplitProbeCacheTest.*:SplitHandoffTest.*'
        # Broader unit suite. Without a GPU every encoder test is excluded: the NVENC
        # ValidateEncoder case crashes the whole run on a GPU-less box (Lab, h2). In hw-only
        # mode EncoderTest.*/software is excluded because upstream test_video.cpp:36
        # intentionally FAIL()s when libx264 is absent.
        if ! has_gpu; then
            echo "  no GPU on this build box: excluding *EncoderTest* from the unit suite"
            ./test_sunshine.exe --gtest_color=yes --gtest_filter='-*EncoderTest*'
        elif [[ "${FFMPEG_MODE}" == "hw-only" ]]; then
            ./test_sunshine.exe --gtest_color=yes --gtest_filter='-*EncoderTest*software*'
        else
            ./test_sunshine.exe --gtest_color=yes
        fi
    )
fi

# ── 8. Stage unsigned worker payload ──────────────────────────────────────────
echo "--- [7/7] Staging worker payload to ${OUT_DIR} ---"
rm -rf "${OUT_DIR}"
mkdir -p "${OUT_DIR}/assets/shaders/directx" "${OUT_PARENT}"

# Preserve unstripped binary outside the staged folder for crash symbols.
cp -f "${BUILD_DIR}/sunshine.exe" "${OUT_PARENT}/sunshine.unstripped.exe"
cp -f "${BUILD_DIR}/sunshine.exe" "${OUT_DIR}/sunshine.exe"
if [[ "${NO_STRIP}" -eq 0 ]]; then
    strip "${OUT_DIR}/sunshine.exe"
fi

ZLIB_DLL="/ucrt64/bin/zlib1.dll"
if [[ ! -f "${ZLIB_DLL}" ]]; then
    echo "build-windows.sh: missing ${ZLIB_DLL}" >&2
    exit 1
fi
cp -f "${ZLIB_DLL}" "${OUT_DIR}/zlib1.dll"

# Notices and GPL-3.0 text.
cp -f "${SCRIPT_DIR}/LICENSE" "${OUT_DIR}/LICENSE"
cp -f "${SCRIPT_DIR}/NOTICE" "${OUT_DIR}/NOTICE"

# Runtime assets required by headless Hydra workers (no assets/web/ Vite bundle).
cp -f "${SRC_DIR}/src_assets/windows/assets/apps.json" "${OUT_DIR}/assets/apps.json"
for img in box.png desktop.png desktop-alt.png steam.png; do
    cp -f "${SRC_DIR}/src_assets/common/assets/${img}" "${OUT_DIR}/assets/${img}"
done
# Copy real files (dereferencing any junctions/symlinks).
cp -rL "${SRC_DIR}/src_assets/windows/assets/shaders/directx/." "${OUT_DIR}/assets/shaders/directx/"

# Record build provenance (for Lab records and GPL Corresponding Source).
SUNSHINE_SHA="$(sha256sum "${OUT_DIR}/sunshine.exe" | awk '{print $1}')"
ZLIB_SHA="$(sha256sum "${OUT_DIR}/zlib1.dll" | awk '{print $1}')"
UNSTRIPPED_SHA="$(sha256sum "${OUT_PARENT}/sunshine.unstripped.exe" | awk '{print $1}')"
BUILD_DATE_UTC="$(date -u +%Y-%m-%dT%H:%M:%SZ)"

# Every MSYS2 package whose code is linked into sunshine.exe (or ships beside it: zlib1.dll), plus
# the transitive dependencies pactree resolves for it: curl-winssl links libssh2, brotli, zstd,
# libidn2, libunistring, libiconv and libpsl statically. tools/sunshine_source_bundle.py fetches
# the source of each recorded package and tools/sunshine_licenses.py collects its licence files,
# so a missing package would be missing from both; a superset only adds a source archive. gcc is
# recorded without its own dependencies, which are the compiler's (binutils, isl, ...), not code
# linked into the binary; its runtime (libgcc, libstdc++, libwinpthread) arrives through boost.
MSYS2_PREFIX="mingw-w64-ucrt-x86_64-"
msys2_roots=(boost curl-winssl crt miniupnpc MinHook nlohmann-json onevpl openssl opus zlib)
if [[ "${WITH_TRAY}" -eq 1 ]]; then
    msys2_roots+=(qt6-static)
fi
# "<name> <version> <pkgbase>" per installed package (pacman -Q resolves provided names, e.g.
# onevpl -> libvpl; %BASE% names the source package the source archive is published under).
mapfile -t msys2_pkgs < <(
    {
        for root in "${msys2_roots[@]}"; do
            # A failed pactree leaves an UNRESOLVED marker, which pacman -Q cannot resolve either.
            pactree -u -l "${MSYS2_PREFIX}${root}" || echo "UNRESOLVED:${MSYS2_PREFIX}${root}"
        done
        echo "${MSYS2_PREFIX}gcc"
    } | awk '{ print $1 }' | sort -u | while read -r dep; do
        pacman -Q "${dep}" || echo "UNRESOLVED ${dep} -"
    done | sort -u | while read -r name ver; do
        base="$(sed -n '/^%BASE%$/{n;p;q}' "/var/lib/pacman/local/${name}-${ver}/desc" 2>/dev/null || true)"
        echo "${name} ${ver} ${base:-UNRESOLVED}"
    done
)
if [[ "${#msys2_pkgs[@]}" -lt "${#msys2_roots[@]}" ]] || printf '%s\n' "${msys2_pkgs[@]}" | grep -q UNRESOLVED; then
    echo "build-windows.sh: could not resolve the linked MSYS2 packages:" >&2
    printf '  %s\n' ${msys2_pkgs[@]+"${msys2_pkgs[@]}"} >&2
    exit 1
fi

msys2_json_map() {  # $1 = field (2 = version, 3 = source package base)
    local line first=1
    for line in "${msys2_pkgs[@]}"; do
        read -r -a f <<< "${line}"
        if [[ "${first}" -eq 0 ]]; then printf ',\n'; fi
        first=0
        printf '    "%s": "%s"' "${f[0]}" "${f[$1 - 1]}"
    done
    printf '\n'
}

cat > "${OUT_PARENT}/build-provenance.json" <<EOF
{
  "package_version": "${PACKAGE_VERSION}",
  "upstream_repo": "${UPSTREAM_REPO}",
  "upstream_tag": "${UPSTREAM_TAG}",
  "upstream_commit": "${UPSTREAM_COMMIT}",
  "hydra_patch_rev": "${HYDRA_PATCH_REV}",
  "build_deps_commit": "${ACTUAL_BD_COMMIT}",
  "ffmpeg_mode": "${FFMPEG_MODE}",
  "tray_enabled": $([[ "${WITH_TRAY}" -eq 1 ]] && echo "true" || echo "false"),
  "built_at_utc": "${BUILD_DATE_UTC}",
  "unsigned_sha256": {
    "sunshine.exe": "${SUNSHINE_SHA}",
    "sunshine.unstripped.exe": "${UNSTRIPPED_SHA}",
    "zlib1.dll": "${ZLIB_SHA}"
  },
  "msys2_ucrt64_packages": {
$(msys2_json_map 2)
  },
  "msys2_ucrt64_package_bases": {
$(msys2_json_map 3)
  }
}
EOF

# Full licence texts and copyright notices of everything linked in, shipped beside the binary.
# MSYS2's own python: in a UCRT64 shell a bare python3 is the native /ucrt64 one, which would read
# /var/lib/pacman/local as C:\var\lib\pacman\local. The MSYS2 paths are passed as Windows paths too.
/usr/bin/python3 "${SCRIPT_DIR}/../../tools/sunshine_licenses.py" \
    --upstream "${SRC_DIR}" \
    --provenance "${OUT_PARENT}/build-provenance.json" \
    --pacman-db "$(cygpath -m /var/lib/pacman/local)" \
    --msys2-root "$(cygpath -m /)" \
    --out "${OUT_DIR}/THIRD-PARTY-LICENSES.txt"

echo "=== Build and stage complete ==="
echo "  staged payload  : ${OUT_DIR}"
echo "  unstripped exe  : ${OUT_PARENT}/sunshine.unstripped.exe"
echo "  provenance      : ${OUT_PARENT}/build-provenance.json"
echo "Next: EV-sign sunshine.exe and zlib1.dll, then run:"
echo "  python3 -m tools.sunshine_pack --dir <signed-stage> --out third-party/sunshine/sunshine-worker-${PACKAGE_VERSION}.zip"
