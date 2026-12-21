"""Generate the GPL-3.0 Corresponding Source bundle for Hydra's enhanced Sunshine worker.

Collects into a deterministic `.tar.gz` archive (plus `.sha256`):
  - `LICENSE` (GPL-3.0) and `NOTICE`
  - `MANIFEST.json` (exact upstream/submodule commits, CPM tags, patches, build-deps & MSYS2 refs)
  - `hydra/` (upstream.env, patches, Windows build scripts, pack tool, README, optional provenance)
  - `upstream/` (pinned SunshineStream/Sunshine tree + recursive submodules, including build-deps
    and FFmpeg/AMF/x264/x265/SVT-AV1; in `hw-only` mode x264/x265/SVT-AV1 are omitted because
    they are not compiled or linked)
  - `cpm-deps/` (CPM packages from build-deps/package-lock.cmake used on Windows: nv-codec-headers)
  - `msys2-sources/` (exact MSYS2 source archives from repo.msys2.org for every package recorded in
    `build-provenance.json`: the statically linked libraries and their transitive dependencies)
  - `README.md` (how to build, and how to run a modified `sunshine.exe`)

libvirtualhid's Source-Available files that Sunshine does not compile (its Windows driver and
broker and the shared headers only they use: `LB_SAL_PATHS` in upstream.env) are left out; the
build removes the same files before compiling and fails if a compiled file depends on one, so the
archive holds everything the binary was built from.

A release bundle needs `--provenance` and `--fetch-msys2-sources`, and fails if any MSYS2 source
archive cannot be fetched; `--draft` builds a local bundle without them.

Publishing target (requires release authority; this tool writes local files only):
  https://hydramultiseat.com/download/open-source/sunshine-<version>-source.tar.gz

Usage:
    python3 -m tools.sunshine_source_bundle --out <path.tar.gz> [options]
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.error
import urllib.request
from pathlib import Path

from tools.sunshine_pack import ROOT, UPSTREAM_ENV, date_from_version, parse_upstream_env

SUNSHINE_DIR = ROOT / "third-party" / "sunshine"
PUBLISH_BASE_URL = "https://hydramultiseat.com/download/open-source"

# Submodules under third-party/build-deps/third-party/FFmpeg/ that are unused in hw-only mode.
SW_ENCODER_SUBMODULE_SUFFIXES = (
    "third-party/build-deps/third-party/FFmpeg/x264",
    "third-party/build-deps/third-party/FFmpeg/x265_git",
    "third-party/build-deps/third-party/FFmpeg/SVT-AV1",
)
# Linux/macOS/FreeBSD-only submodules not used by Windows AMD64 builds (still listed in manifest).
NON_WINDOWS_SUBMODULES = frozenset(
    {
        "packaging/linux/flatpak/deps/flatpak-builder-tools",
        "third-party/plasma-wayland-protocols",
        "third-party/wayland-protocols",
        "third-party/wlr-protocols",
        "third-party/build-deps/third-party/FFmpeg/Vulkan-Headers",
        "third-party/build-deps/third-party/FFmpeg/Vulkan-Loader",
    }
)
MSYS2_PREFIX = "mingw-w64-ucrt-x86_64-"
MSYS2_SOURCES_URL = "https://repo.msys2.org/mingw/sources"


def parse_env_array(env_path: Path, name: str) -> list[str]:
    """Extract the entries of a NAME=( ... ) array from upstream.env."""
    text = env_path.read_text(encoding="utf-8")
    m = re.search(rf"^{name}\s*=\s*\((.*?)\)", text, re.S | re.M)
    if not m:
        return []
    entries: list[str] = []
    for raw in m.group(1).splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        if len(line) >= 2 and line[0] == line[-1] and line[0] in ('"', "'"):
            line = line[1:-1]
        if line:
            entries.append(line)
    return entries


def parse_patches_from_env(env_path: Path) -> list[str]:
    """Extract the PATCHES=( ... ) array entries from upstream.env."""
    return parse_env_array(env_path, "PATCHES")


def under_any(rel: str, prefixes: tuple[str, ...] | list[str]) -> bool:
    return any(rel == p or rel.startswith(p + "/") for p in prefixes)


def parse_cpm_package_lock(lock_path: Path) -> list[dict[str, str]]:
    """Parse CPMDeclarePackage(GIT_REPOSITORY, GIT_TAG) entries from package-lock.cmake."""
    if not lock_path.is_file():
        return []
    text = lock_path.read_text(encoding="utf-8")
    vars_map: dict[str, str] = {}
    for m in re.finditer(r"set\(\s*([A-Za-z0-9_]+)\s+([^\s\)]+)\s*\)", text):
        vars_map[m.group(1)] = m.group(2).strip('"')

    def expand(val: str) -> str:
        return re.sub(
            r"\$\{([A-Za-z0-9_]+)\}", lambda mm: vars_map.get(mm.group(1), mm.group(0)), val
        )

    pkgs: list[dict[str, str]] = []
    for m in re.finditer(r"CPMDeclarePackage\s*\((.*?)\)", text, re.S):
        body = m.group(1)
        tokens = body.split()
        if not tokens:
            continue
        name = tokens[0]
        repo_m = re.search(r"GIT_REPOSITORY\s+(\S+)", body)
        tag_m = re.search(r"GIT_TAG\s+(\S+)", body)
        if repo_m and tag_m:
            pkgs.append(
                {
                    "name": name,
                    "repo": expand(repo_m.group(1)),
                    "tag": expand(tag_m.group(1)),
                }
            )
    return pkgs


def run_git(args: list[str], cwd: Path | None = None) -> str:
    proc = subprocess.run(
        ["git", *args],
        cwd=str(cwd) if cwd else None,
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"git {' '.join(args)} failed: {proc.stderr.strip() or proc.stdout.strip()}"
        )
    return proc.stdout


def _gitmodules_url_map(gitmodules: Path) -> dict[str, str]:
    """Parse path -> url pairs from a .gitmodules file."""
    if not gitmodules.is_file():
        return {}
    mapping: dict[str, str] = {}
    cur_path = ""
    cur_url = ""
    for line in gitmodules.read_text(encoding="utf-8").splitlines():
        if line.strip().startswith("[submodule "):
            if cur_path and cur_url:
                mapping[cur_path] = cur_url
            cur_path = ""
            cur_url = ""
            continue
        pm = re.match(r"^\s*path\s*=\s*(.+?)\s*$", line)
        if pm:
            cur_path = pm.group(1)
            continue
        um = re.match(r"^\s*url\s*=\s*(.+?)\s*$", line)
        if um:
            cur_url = um.group(1)
    if cur_path and cur_url:
        mapping[cur_path] = cur_url
    return mapping


def collect_submodule_records(repo_dir: Path) -> list[dict[str, str]]:
    """Return sorted recursive submodule records {path, commit, url}."""
    records: list[dict[str, str]] = []
    top_urls = _gitmodules_url_map(repo_dir / ".gitmodules")
    try:
        out = run_git(["submodule", "status", "--recursive"], cwd=repo_dir)
    except RuntimeError:
        return records
    for line in out.splitlines():
        line = line.strip()
        if not line:
            continue
        m = re.match(r"^[-+U ]?([0-9a-f]{40})\s+(\S+)", line)
        if not m:
            continue
        commit, sub_path = m.group(1), m.group(2)
        sub_dir = repo_dir / sub_path
        url = ""
        if (sub_dir / ".git").exists():
            try:
                url = run_git(["config", "--get", "remote.origin.url"], cwd=sub_dir).strip()
            except RuntimeError:
                url = ""
        if not url:
            url = top_urls.get(sub_path, "")
        records.append({"path": sub_path, "commit": commit, "url": url})
    records.sort(key=lambda r: r["path"])
    return records


def clone_upstream(
    repo_url: str,
    tag: str,
    expected_commit: str,
    dest: Path,
    *,
    ffmpeg_mode: str,
) -> None:
    """Shallow-clone pinned upstream tag and required recursive submodules."""
    run_git(
        ["-c", "core.autocrlf=false", "clone", "--depth", "1", "--branch", tag, repo_url, str(dest)]
    )
    actual = run_git(["rev-parse", "HEAD"], cwd=dest).strip()
    if actual != expected_commit:
        raise ValueError(f"commit mismatch for {tag}: expected {expected_commit}, got {actual}")

    # Initialize top-level submodules excluding Linux-only protocol trees.
    top_subs = _gitmodules_paths(dest / ".gitmodules")
    needed_top = [p for p in top_subs if p not in NON_WINDOWS_SUBMODULES]
    if needed_top:
        run_git(
            [
                "-c",
                "core.autocrlf=false",
                "submodule",
                "update",
                "--init",
                "--depth",
                "1",
                "--",
                *needed_top,
            ],
            cwd=dest,
        )

    # Initialize nested submodules (e.g. build-deps/third-party/FFmpeg/* and lizardbyte-common/*).
    for sub in needed_top:
        sub_dir = dest / sub
        gm = sub_dir / ".gitmodules"
        if not gm.is_file():
            continue
        nested = _gitmodules_paths(gm)
        keep_nested: list[str] = []
        for npath in nested:
            full_rel = f"{sub}/{npath}"
            if full_rel in NON_WINDOWS_SUBMODULES:
                continue
            if ffmpeg_mode == "hw-only" and full_rel in SW_ENCODER_SUBMODULE_SUFFIXES:
                continue
            keep_nested.append(npath)
        if keep_nested:
            run_git(
                [
                    "-c",
                    "core.autocrlf=false",
                    "submodule",
                    "update",
                    "--init",
                    "--recursive",
                    "--depth",
                    "1",
                    "--",
                    *keep_nested,
                ],
                cwd=sub_dir,
            )


def _gitmodules_paths(gitmodules: Path) -> list[str]:
    if not gitmodules.is_file():
        return []
    paths: list[str] = []
    for line in gitmodules.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^\s*path\s*=\s*(.+?)\s*$", line)
        if m:
            paths.append(m.group(1))
    return paths


def fetch_cpm_packages(
    pkgs: list[dict[str, str]], dest: Path, cpm_cache: Path | None
) -> list[dict[str, object]]:
    """Fetch Windows-relevant CPM packages (nv-codec-headers) into dest/<name>/."""
    results: list[dict[str, object]] = []
    dest.mkdir(parents=True, exist_ok=True)
    for pkg in pkgs:
        name = pkg["name"]
        # libva is Linux-only (disabled on WIN32 in build-deps/cmake/ffmpeg/_main.cmake:9).
        if name == "libva":
            results.append(
                {**pkg, "included_in_bundle": False, "reason": "Linux-only (disabled on WIN32)"}
            )
            continue
        target = dest / name
        if cpm_cache and (cpm_cache / name).is_dir():
            shutil.copytree(cpm_cache / name, target, ignore=shutil.ignore_patterns(".git"))
        else:
            run_git(
                [
                    "-c",
                    "core.autocrlf=false",
                    "clone",
                    "--depth",
                    "1",
                    "--branch",
                    pkg["tag"],
                    pkg["repo"],
                    str(target),
                ]
            )
        results.append({**pkg, "included_in_bundle": True})
    return results


def msys2_source_refs(
    msys2_pkgs: dict[str, str], bases: dict[str, str] | None = None
) -> list[dict[str, str]]:
    """Build exact repo.msys2.org source-package references for recorded MSYS2 packages.

    Source archives are published under the package base (`%BASE%` in the pacman database,
    recorded by build-windows.sh): e.g. curl-winssl -> mingw-w64-curl, libvpl -> mingw-w64-libvpl.
    Without a recorded base the name is derived from the binary package name.
    """
    refs: list[dict[str, str]] = []
    seen: set[str] = set()
    for pkg, ver in sorted(msys2_pkgs.items()):
        if not ver or ver == "unknown":
            raise ValueError(f"build-provenance.json records no version for {pkg}")
        base = (bases or {}).get(pkg) or (
            "mingw-w64-" + pkg[len(MSYS2_PREFIX) :] if pkg.startswith(MSYS2_PREFIX) else pkg
        )
        filename = f"{base}-{ver}.src.tar.zst"
        if filename in seen:  # several binary packages from one source (gcc -> libgcc, libstdc++)
            continue
        seen.add(filename)
        refs.append(
            {
                "binary_package": pkg,
                "version": ver,
                "source_filename": filename,
                "url": f"{MSYS2_SOURCES_URL}/{filename}",
            }
        )
    return refs


def fetch_msys2_sources(refs: list[dict[str, str]], dest: Path) -> list[dict[str, str]]:
    dest.mkdir(parents=True, exist_ok=True)
    updated: list[dict[str, str]] = []
    for ref in refs:
        out = dest / ref["source_filename"]
        rec = dict(ref)
        try:
            urllib.request.urlretrieve(ref["url"], out)
            rec["sha256"] = hashlib.sha256(out.read_bytes()).hexdigest()
            rec["bundled"] = "true"
        except (urllib.error.URLError, OSError) as err:
            rec["bundled"] = "false"
            rec["fetch_error"] = str(err)
        updated.append(rec)
    return updated


def add_dir_deterministic(
    tf: tarfile.TarFile,
    src_dir: Path,
    arc_prefix: str,
    *,
    mtime: int,
    exclude_rel_prefixes: tuple[str, ...] = (),
    drop_lb_sal: tuple[str, ...] | None = None,
) -> list[str]:
    """Add all files under src_dir deterministically, omitting .git metadata.

    With `drop_lb_sal` (the LB_SAL_PATHS prefixes: libvirtualhid's Source-Available files that
    Sunshine does not compile), files under those prefixes are left out; their relative paths are
    returned. build-windows.sh fails if a compiled dependency is one of them.
    """
    dropped: list[str] = []
    files: list[tuple[str, Path]] = []
    for root, dirs, filenames in os.walk(src_dir):
        dirs[:] = sorted(d for d in dirs if d != ".git")
        root_path = Path(root)
        for fn in sorted(filenames):
            if fn == ".git":
                continue
            full = root_path / fn
            if full.is_symlink():
                continue
            rel = full.relative_to(src_dir).as_posix()
            if under_any(rel, exclude_rel_prefixes):
                continue
            files.append((rel, full))
    files.sort(key=lambda pair: pair[0])

    for rel, full in files:
        if drop_lb_sal is not None and under_any(rel, drop_lb_sal):
            dropped.append(rel)
            continue
        data = full.read_bytes()
        mode = 0o755 if os.access(full, os.X_OK) and full.suffix in (".sh", "") else 0o644
        add_bytes_deterministic(tf, f"{arc_prefix}/{rel}", data, mtime=mtime, mode=mode)
    return dropped


def add_bytes_deterministic(
    tf: tarfile.TarFile, arc_name: str, data: bytes, *, mtime: int, mode: int = 0o644
) -> None:
    info = tarfile.TarInfo(name=arc_name)
    info.size = len(data)
    info.mtime = mtime
    info.uid = 0
    info.gid = 0
    info.uname = ""
    info.gname = ""
    info.mode = mode
    tf.addfile(info, io.BytesIO(data))


def bundle_readme(manifest: dict[str, object]) -> str:
    """README.md at the top of the archive: what it holds, how to build, how to run the result."""
    ver = manifest["package_version"]
    tag = manifest["upstream_tag"]
    patch_records: list[dict[str, str]] = manifest["patches"]  # type: ignore[assignment]
    excluded: list[str] = manifest.get("lb_sal_excluded") or []  # type: ignore[assignment]
    patches = "\n".join(
        f"  - `hydra/third-party/sunshine/patches/{p['name']}`" for p in patch_records
    )
    excluded_list = "\n".join(f"  - `upstream/{rel}`" for rel in excluded) or "  - (none)"
    return f"""# Enhanced Sunshine {ver}: Corresponding Source

Enhanced Sunshine {ver} is a modified version of Sunshine, based on Sunshine {tag}
(<{manifest["upstream_repo"]}>, commit `{manifest["upstream_commit"]}`) and modified by
URSIEN LTDA for Hydra Multi-Seat. Not affiliated with or endorsed by LizardByte or the Sunshine
project. It is licensed under the GNU General Public License version 3 (`LICENSE`); `NOTICE`
lists the modifications and the bundled libraries.

This archive is the complete Corresponding Source of the `sunshine.exe` in Hydra's
`sunshine-worker-{ver}.zip`.

## Contents

- `upstream/`: Sunshine {tag} with all submodules used on Windows, unmodified, except that the
  files below are left out (see "Not included").
- `hydra/third-party/sunshine/`: the build scripts (`build-windows.sh`, `build-windows.ps1`),
  `upstream.env` (pinned revisions), and the patches applied on top of `upstream/`:
{patches}
- `hydra/tools/`: `sunshine_pack.py` (packs the worker zip) and `sunshine_licenses.py` (writes
  `THIRD-PARTY-LICENSES.txt`).
- `hydra/build-provenance.json`: exact versions of every MSYS2 package used by the build.
- `cpm-deps/`: header packages the FFmpeg build fetches (NVIDIA nv-codec-headers).
- `msys2-sources/`: the MSYS2 source archives (PKGBUILD plus upstream source) of every
  statically linked library and its dependencies, at the versions in `build-provenance.json`.
- `MANIFEST.json`: commits, tags, checksums and the list of excluded files.

## Not included

libvirtualhid's Windows driver and broker, and the shared headers only they use, are under the
LizardByte Source-Available License, are not compiled into Sunshine and are not in this archive;
`build-windows.sh` deletes the same files before compiling and fails if any compiled file depends
on one of them. Patch 0002 removes the one include of such a header (the broker's purchase and
account URLs) from libvirtualhid's MIT `windows_license.cpp`. Left out:

{excluded_list}

Everything compiled is included, among it libvirtualhid's keyboard and mouse protocol headers,
which carry LizardByte's Source-Available tag, with libvirtualhid's licence texts and license map
(`upstream/third-party/libvirtualhid/LICENSES/`).

## Building

On Windows x64, install MSYS2 (<https://www.msys2.org/>) at `C:\\msys64` and native Node.js LTS
(`winget install OpenJS.NodeJS.LTS`; Sunshine's CMake requires it). Unpack this archive, then
from PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File hydra\\third-party\\sunshine\\build-windows.ps1 -SourceDir upstream
```

or from an MSYS2 UCRT64 shell:

```bash
hydra/third-party/sunshine/build-windows.sh --source-dir upstream
```

The script installs the MSYS2 packages, removes the files listed above, applies the patches,
builds FFmpeg with hardware encoders only and then `sunshine.exe`, runs the unit tests, and
stages the worker files in `C:\\hydra-sunshine-build\\out\\{ver}\\stage\\`. pacman installs the
current MSYS2 packages; to reproduce the exact binary, install the versions recorded in
`hydra/build-provenance.json` from <https://repo.msys2.org/mingw/ucrt64/>. Without
`--source-dir` the script fetches Sunshine {tag} from GitHub instead.

## Running a modified sunshine.exe

Standalone: put your `sunshine.exe` in a folder with `zlib1.dll` and the `assets\\` folder from
the stage (or from Hydra's worker zip) and run `sunshine.exe <path-to-sunshine.conf>`. Sunshine's
documentation describes the configuration file.

With Hydra: Hydra checks its bundled Enhanced Sunshine against the version it shipped, so run a
modified build as your own Sunshine. Install standard Sunshine (or copy your `sunshine.exe`,
`zlib1.dll` and `assets\\` into `C:\\Program Files\\Sunshine\\`), replace its `sunshine.exe` with
yours, and in Hydra's streaming settings choose "Use standard Sunshine instead". Hydra then
starts your `sunshine.exe` for every seat.
"""


def build_bundle(
    *,
    out: Path,
    env_path: Path = UPSTREAM_ENV,
    sunshine_dir: Path = SUNSHINE_DIR,
    pack_script: Path = ROOT / "tools" / "sunshine_pack.py",
    ffmpeg_mode_override: str | None = None,
    upstream_dir: Path | None = None,
    cpm_cache: Path | None = None,
    provenance_path: Path | None = None,
    fetch_msys2: bool = False,
    skip_cpm: bool = False,
    release: bool = False,
) -> dict[str, object]:
    """Write the bundle. `release` requires the provenance and every MSYS2 source archive."""
    if release and (provenance_path is None or not fetch_msys2):
        raise ValueError(
            "a release bundle needs --provenance and --fetch-msys2-sources (use --draft for a local bundle)"
        )
    env = parse_upstream_env(env_path)
    lb_sal_paths = parse_env_array(env_path, "LB_SAL_PATHS")
    upstream_repo = env["UPSTREAM_REPO"]
    upstream_tag = env["UPSTREAM_TAG"]
    upstream_commit = env["UPSTREAM_COMMIT"]
    patch_rev = env["HYDRA_PATCH_REV"]
    ffmpeg_mode = ffmpeg_mode_override or env.get("FFMPEG_MODE", "upstream-prebuilt")
    if ffmpeg_mode not in ("upstream-prebuilt", "hw-only"):
        raise ValueError(f"invalid ffmpeg_mode: {ffmpeg_mode}")

    pkg_version = f"{upstream_tag.lstrip('v')}-{patch_rev}"
    patches = parse_patches_from_env(env_path)
    date_tuple = date_from_version(pkg_version)
    # Deterministic POSIX epoch seconds for the fixed UTC date.
    import calendar

    mtime = int(calendar.timegm((*date_tuple, 0, 0, 0)))

    provenance: dict[str, object] | None = None
    if provenance_path is not None:
        provenance = json.loads(provenance_path.read_text(encoding="utf-8"))

    with tempfile.TemporaryDirectory(prefix="sunshine-src-bundle.") as tmp_str:
        tmp = Path(tmp_str)
        if upstream_dir is not None:
            src_dir = upstream_dir
            actual = run_git(["rev-parse", "HEAD"], cwd=src_dir).strip()
            if actual != upstream_commit:
                raise ValueError(
                    f"commit mismatch in --upstream-dir: expected {upstream_commit}, got {actual}"
                )
        else:
            src_dir = tmp / "upstream"
            clone_upstream(
                upstream_repo, upstream_tag, upstream_commit, src_dir, ffmpeg_mode=ffmpeg_mode
            )

        submodules = collect_submodule_records(src_dir)
        bd_lock = src_dir / "third-party" / "build-deps" / "package-lock.cmake"
        cpm_declared = parse_cpm_package_lock(bd_lock)
        cpm_dir = tmp / "cpm-deps"
        if skip_cpm:
            cpm_manifest: list[dict[str, object]] = [
                {**p, "included_in_bundle": False, "reason": "skipped by --skip-cpm"}
                for p in cpm_declared
            ]
        else:
            cpm_manifest = fetch_cpm_packages(cpm_declared, cpm_dir, cpm_cache)

        patch_records: list[dict[str, str]] = []
        for pname in patches:
            pfile = sunshine_dir / "patches" / pname
            if not pfile.is_file():
                raise ValueError(f"missing patch file: {pfile}")
            patch_records.append(
                {
                    "name": pname,
                    "sha256": hashlib.sha256(pfile.read_bytes()).hexdigest(),
                }
            )

        msys2_refs: list[dict[str, str]] = []
        msys2_dir = tmp / "msys2-sources"
        if provenance and isinstance(provenance.get("msys2_ucrt64_packages"), dict):
            bases = provenance.get("msys2_ucrt64_package_bases")
            msys2_refs = msys2_source_refs(
                provenance["msys2_ucrt64_packages"],  # type: ignore[arg-type]
                bases if isinstance(bases, dict) else None,
            )
            if fetch_msys2 and msys2_refs:
                msys2_refs = fetch_msys2_sources(msys2_refs, msys2_dir)
        if release:
            if not msys2_refs:
                raise ValueError("build-provenance.json records no MSYS2 packages")
            failed = [r["source_filename"] for r in msys2_refs if r.get("bundled") != "true"]
            if failed:
                raise ValueError(f"MSYS2 source archives could not be fetched: {', '.join(failed)}")

        build_deps_tag = env.get("BUILD_DEPS_TAG", "")
        build_deps_repo = env.get("BUILD_DEPS_REPO", "https://github.com/LizardByte/build-deps.git")
        manifest: dict[str, object] = {
            "schema_version": 1,
            "package_version": pkg_version,
            "license": "GPL-3.0-only",
            "upstream_repo": upstream_repo,
            "upstream_tag": upstream_tag,
            "upstream_commit": upstream_commit,
            "hydra_patch_rev": patch_rev,
            "ffmpeg_mode": ffmpeg_mode,
            "build_deps_repo": build_deps_repo,
            "build_deps_tag": build_deps_tag,
            "build_deps_commit": env.get("BUILD_DEPS_COMMIT", ""),
            "build_deps_prebuilt_asset": (
                f"https://github.com/LizardByte/build-deps/releases/download/{build_deps_tag}/Windows-AMD64-ffmpeg.tar.gz"
                if ffmpeg_mode == "upstream-prebuilt" and build_deps_tag
                else None
            ),
            "publishing_url_default": f"{PUBLISH_BASE_URL}/sunshine-{pkg_version}-source.tar.gz",
            "patches": patch_records,
            "submodules": submodules,
            "cpm_packages": cpm_manifest,
            "msys2_linked_sources": msys2_refs,
            "build_provenance_included": provenance is not None,
            "release": release,
            "lb_sal_paths": lb_sal_paths,
        }

        prefix = f"sunshine-{pkg_version}-source"
        out.parent.mkdir(parents=True, exist_ok=True)
        exclude_subs: tuple[str, ...] = tuple(NON_WINDOWS_SUBMODULES) + (
            SW_ENCODER_SUBMODULE_SUFFIXES if ffmpeg_mode == "hw-only" else ()
        )

        with open(out, "wb") as raw_fh:
            with gzip.GzipFile(
                filename="", mode="wb", fileobj=raw_fh, compresslevel=6, mtime=0
            ) as gz:
                with tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as tf:
                    # Top-level LICENSE, NOTICE, MANIFEST.json
                    add_bytes_deterministic(
                        tf,
                        f"{prefix}/LICENSE",
                        (sunshine_dir / "LICENSE").read_bytes(),
                        mtime=mtime,
                    )
                    add_bytes_deterministic(
                        tf, f"{prefix}/NOTICE", (sunshine_dir / "NOTICE").read_bytes(), mtime=mtime
                    )

                    # Hydra patches, scripts, notices, pack tool
                    hydra_files = [
                        ("third-party/sunshine/upstream.env", env_path),
                        ("third-party/sunshine/LICENSE", sunshine_dir / "LICENSE"),
                        ("third-party/sunshine/NOTICE", sunshine_dir / "NOTICE"),
                        ("third-party/sunshine/README.md", sunshine_dir / "README.md"),
                        (
                            "third-party/sunshine/build-windows.sh",
                            sunshine_dir / "build-windows.sh",
                        ),
                        (
                            "third-party/sunshine/build-windows.ps1",
                            sunshine_dir / "build-windows.ps1",
                        ),
                        ("tools/sunshine_pack.py", pack_script),
                        (
                            "tools/sunshine_licenses.py",
                            pack_script.with_name("sunshine_licenses.py"),
                        ),
                    ]
                    licenses_dir = sunshine_dir / "licenses"
                    if licenses_dir.is_dir():
                        hydra_files += [
                            (
                                f"third-party/sunshine/licenses/{f.relative_to(licenses_dir).as_posix()}",
                                f,
                            )
                            for f in licenses_dir.rglob("*")
                            if f.is_file()
                        ]
                    for rel, fp in sorted(hydra_files, key=lambda p: p[0]):
                        if fp.is_file():
                            mode = 0o755 if fp.suffix == ".sh" else 0o644
                            add_bytes_deterministic(
                                tf, f"{prefix}/hydra/{rel}", fp.read_bytes(), mtime=mtime, mode=mode
                            )
                    for pname in sorted(patches):
                        fp = sunshine_dir / "patches" / pname
                        add_bytes_deterministic(
                            tf,
                            f"{prefix}/hydra/third-party/sunshine/patches/{pname}",
                            fp.read_bytes(),
                            mtime=mtime,
                        )
                    if provenance_path is not None:
                        add_bytes_deterministic(
                            tf,
                            f"{prefix}/hydra/build-provenance.json",
                            provenance_path.read_bytes(),
                            mtime=mtime,
                        )

                    # Upstream Sunshine + submodules, without LB-SAL files
                    lb_sal_excluded = add_dir_deterministic(
                        tf,
                        src_dir,
                        f"{prefix}/upstream",
                        mtime=mtime,
                        exclude_rel_prefixes=exclude_subs,
                        drop_lb_sal=tuple(lb_sal_paths),
                    )
                    manifest["lb_sal_excluded"] = lb_sal_excluded
                    add_bytes_deterministic(
                        tf,
                        f"{prefix}/MANIFEST.json",
                        (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8"),
                        mtime=mtime,
                    )
                    add_bytes_deterministic(
                        tf,
                        f"{prefix}/README.md",
                        bundle_readme(manifest).encode("utf-8"),
                        mtime=mtime,
                    )

                    # CPM deps (Windows nv-codec-headers)
                    if cpm_dir.is_dir() and any(cpm_dir.iterdir()):
                        add_dir_deterministic(tf, cpm_dir, f"{prefix}/cpm-deps", mtime=mtime)

                    # Optional MSYS2 source tarballs
                    if msys2_dir.is_dir() and any(msys2_dir.iterdir()):
                        add_dir_deterministic(tf, msys2_dir, f"{prefix}/msys2-sources", mtime=mtime)

    digest = hashlib.sha256(out.read_bytes()).hexdigest()
    sha_file = out.with_name(out.name + ".sha256")
    sha_file.write_text(f"{digest}  {out.name}\n", encoding="utf-8")
    manifest["bundle_path"] = str(out)
    manifest["bundle_sha256"] = digest
    manifest["bundle_bytes"] = out.stat().st_size
    return manifest


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description="Build the GPL-3.0 Corresponding Source tarball for Hydra's enhanced Sunshine worker."
    )
    ap.add_argument("--out", type=Path, required=True, help="output .tar.gz path")
    ap.add_argument(
        "--ffmpeg-mode",
        choices=("upstream-prebuilt", "hw-only"),
        default=None,
        help="override FFMPEG_MODE from third-party/sunshine/upstream.env",
    )
    ap.add_argument(
        "--upstream-dir",
        type=Path,
        default=None,
        help="reuse an existing Sunshine git checkout instead of cloning from GitHub",
    )
    ap.add_argument(
        "--cpm-cache",
        type=Path,
        default=None,
        help="reuse pre-fetched CPM package directories (<cache>/<name>/)",
    )
    ap.add_argument(
        "--provenance",
        type=Path,
        default=None,
        help="build-provenance.json produced by build-windows.sh (records exact MSYS2 versions)",
    )
    ap.add_argument(
        "--fetch-msys2-sources",
        action="store_true",
        help="download the .src.tar.zst archive of every recorded MSYS2 package from repo.msys2.org "
        "into msys2-sources/ (required for a release bundle)",
    )
    ap.add_argument(
        "--draft",
        action="store_true",
        help="local bundle that may lack --provenance or the MSYS2 sources (not for publishing)",
    )
    ap.add_argument(
        "--skip-cpm",
        action="store_true",
        help="skip fetching CPM packages (record them in MANIFEST.json only)",
    )
    args = ap.parse_args(argv)

    try:
        result = build_bundle(
            out=args.out,
            ffmpeg_mode_override=args.ffmpeg_mode,
            upstream_dir=args.upstream_dir,
            cpm_cache=args.cpm_cache,
            provenance_path=args.provenance,
            fetch_msys2=args.fetch_msys2_sources,
            skip_cpm=args.skip_cpm,
            release=not args.draft,
        )
    except (ValueError, RuntimeError, OSError) as err:
        print(f"sunshine_source_bundle: {err}", file=sys.stderr)
        return 2

    print(
        f"sunshine_source_bundle: wrote {result['bundle_path']} "
        f"({result['bundle_bytes']} bytes, sha256={result['bundle_sha256']})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
