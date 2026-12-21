"""Write THIRD-PARTY-LICENSES.txt for Hydra's Enhanced Sunshine worker (OWE-473).

The worker zip carries GPL-3.0 (`LICENSE`) and the modification notice (`NOTICE`); this file adds
the full licence text and copyright notices of every component linked into `sunshine.exe` or
shipped beside it, as the permissive and LGPL licences of those components require. Sources:

  - the upstream Sunshine tree the binary was built from (submodule licence files);
  - the MSYS2 packages recorded in `build-provenance.json` (their `share/licenses/` files, read
    from the pacman database of the build box);
  - `third-party/sunshine/licenses/` for components whose package ships no licence file, copied
    verbatim from their upstream source.

Run by `third-party/sunshine/build-windows.sh` inside MSYS2 after it writes the provenance:

    /usr/bin/python3 tools/sunshine_licenses.py --upstream <src> --provenance <json> \
        --pacman-db "$(cygpath -m /var/lib/pacman/local)" --msys2-root "$(cygpath -m /)" --out <file>

Standalone (stdlib only), because the MSYS2 build box runs it outside the repo's Python setup.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HYDRA_TEXTS = ROOT / "third-party" / "sunshine" / "licenses"
MSYS2_PREFIX = "mingw-w64-ucrt-x86_64-"
SOURCE_URL = "https://hydramultiseat.com/download/open-source/"
FFMPEG = "third-party/build-deps/third-party/FFmpeg"


@dataclass
class Component:
    name: str
    license: str
    source: str
    texts: list[tuple[str, str]] = field(default_factory=list)  # (label, text)
    copyright: str = ""


# (name, SPDX licence, copyright line when the licence text has none, files in the upstream tree).
# Windows build only: glad, nvfbc and the Wayland/X11 trees are Linux-only, tray is built off.
UPSTREAM_COMPONENTS: tuple[tuple[str, str, str, tuple[str, ...]], ...] = (
    (
        "Sunshine",
        "GPL-3.0-only",
        "Copyright (C) the Sunshine contributors",
        ("LICENSE",),
    ),
    (
        "FFmpeg (libavcodec, libavutil, libswscale; configured with --enable-gpl)",
        "GPL-2.0-or-later",
        "Copyright (C) the FFmpeg developers",
        (f"{FFMPEG}/FFmpeg/LICENSE.md", f"{FFMPEG}/FFmpeg/COPYING.GPLv2"),
    ),
    ("AMD Advanced Media Framework (AMF) headers", "MIT", "", (f"{FFMPEG}/AMF/LICENSE.txt",)),
    (
        "moonlight-common-c",
        "GPL-3.0-or-later",
        "Copyright (C) the Moonlight Game Streaming Project contributors",
        ("third-party/moonlight-common-c/LICENSE.txt",),
    ),
    ("ENet (in moonlight-common-c)", "MIT", "", ("third-party/moonlight-common-c/enet/LICENSE",)),
    (
        "nanors (in moonlight-common-c)",
        "MIT",
        "",
        ("third-party/moonlight-common-c/nanors/LICENSE",),
    ),
    ("Simple-Web-Server", "MIT", "", ("third-party/Simple-Web-Server/LICENSE",)),
    ("ViGEmClient", "MIT", "", ("third-party/ViGEmClient/LICENSE",)),
    ("libdisplaydevice", "MIT", "", ("third-party/libdisplaydevice/LICENSE",)),
    ("lizardbyte-common", "MIT", "", ("third-party/lizardbyte-common/LICENSE",)),
    (
        "libvirtualhid (MIT; keyboard/mouse protocol headers tagged LicenseRef-LizardByte-SAL-1.0)",
        "MIT AND LicenseRef-LizardByte-SAL-1.0",
        "Copyright (c) 2026 LizardByte",
        (
            "third-party/libvirtualhid/LICENSE.md",
            "third-party/libvirtualhid/LICENSES/MIT.md",
            "third-party/libvirtualhid/LICENSES/license-map.md",
            "third-party/libvirtualhid/LICENSES/LicenseRef-LizardByte-SAL-1.0.md",
        ),
    ),
    ("NVIDIA NVAPI", "MIT", "", ("third-party/nvapi/License.txt",)),
)
# Software encoders, present only in the upstream-prebuilt FFmpeg comparison build.
SW_ENCODER_COMPONENTS: tuple[tuple[str, str, str, tuple[str, ...]], ...] = (
    ("x264", "GPL-2.0-or-later", "Copyright (C) the x264 project", (f"{FFMPEG}/x264/COPYING",)),
    (
        "x265",
        "GPL-2.0-or-later",
        "Copyright (C) MulticoreWare, Inc. and the x265 contributors",
        (f"{FFMPEG}/x265_git/COPYING",),
    ),
    (
        "SVT-AV1",
        "BSD-3-Clause-Clear",
        "",
        (f"{FFMPEG}/SVT-AV1/LICENSE.md", f"{FFMPEG}/SVT-AV1/PATENTS.md"),
    ),
)
# Licences embedded in a source header rather than a licence file: (name, SPDX, source, texts).
HYDRA_COMPONENTS: tuple[tuple[str, str, str, tuple[str, ...]], ...] = (
    (
        "NVIDIA nv-codec-headers (FFmpeg NVENC)",
        "MIT",
        "cpm-deps/nv_codec_headers_*/include/ffnvcodec/",
        ("nv-codec-headers/LICENSE",),
    ),
    (
        "TPCircularBuffer",
        "Zlib",
        "upstream/third-party/TPCircularBuffer/TPCircularBuffer.h",
        ("TPCircularBuffer/LICENSE",),
    ),
)
# MSYS2 packages that ship no licence file; texts copied verbatim from the package's source.
MSYS2_FALLBACK_TEXTS: dict[str, tuple[str, ...]] = {
    "MinHook": ("MinHook/LICENSE.txt",),
    "libidn2": (
        "libidn2/NOTICE",
        "libidn2/COPYING.LESSERv3",
        "libidn2/COPYINGv2",
        "libidn2/COPYING.unicode",
    ),
}
# Copyright lines for MSYS2 packages whose licence files are bare GNU licence texts.
MSYS2_COPYRIGHT: dict[str, str] = {
    "libunistring": "Copyright (C) Free Software Foundation, Inc.",
    "libiconv": "Copyright (C) Free Software Foundation, Inc.",
    "libgcc": "Copyright (C) Free Software Foundation, Inc.",
    "libstdc++": "Copyright (C) Free Software Foundation, Inc.",
    "gcc": "Copyright (C) Free Software Foundation, Inc.",
}
# Packages whose code is in sunshine.exe (or is zlib1.dll), checked against the symbols of the
# h2 build. Each must end up with a licence text; other recorded packages (pactree's superset:
# icu, bzip2, xz, ...) are included when they ship one. An entry is satisfied by any of its names,
# as the installed package name or as its %BASE% (both without the MSYS2 prefix), exactly or with a
# "-variant" suffix (libssh2-wincng): pacman -Q resolves onevpl to libvpl, which provides and
# replaces it (h2 recorded the requested name, onevpl). Since gcc 16 MSYS2 splits the runtime into
# libgcc and libstdc++ (base mingw-w64-gcc); older boxes have them in gcc-libs.
LINKED_MSYS2: tuple[tuple[str, ...], ...] = (
    ("boost",),
    ("curl-winssl",),
    ("libssh2",),
    ("brotli",),
    ("zstd",),
    ("libidn2",),
    ("libunistring",),
    ("libiconv",),
    ("libpsl",),
    ("miniupnpc",),
    ("MinHook",),
    ("nlohmann-json",),
    ("libvpl", "onevpl"),
    ("openssl",),
    ("opus",),
    ("zlib",),
    ("libgcc", "gcc-libs"),
    ("libstdc++", "gcc-libs"),
    ("libwinpthread", "winpthreads"),
    ("crt",),
)
MSYS2_BASE_PREFIX = "mingw-w64-"


def read_text(path: Path) -> str:
    text = path.read_bytes().decode("utf-8", errors="replace")
    return text.lstrip("\ufeff").replace("\r\n", "\n").strip("\n") + "\n"


def short_name(pkg: str) -> str:
    return pkg[len(MSYS2_PREFIX) :] if pkg.startswith(MSYS2_PREFIX) else pkg


def upstream_components(upstream: Path, ffmpeg_mode: str) -> list[Component]:
    table = UPSTREAM_COMPONENTS + (
        SW_ENCODER_COMPONENTS if ffmpeg_mode == "upstream-prebuilt" else ()
    )
    out: list[Component] = []
    for name, spdx, copyright_line, rels in table:
        texts = []
        for rel in rels:
            path = upstream / rel
            if not path.is_file():
                raise ValueError(f"licence file missing from the upstream tree: {rel}")
            texts.append((rel, read_text(path)))
        out.append(Component(name, spdx, f"upstream/{rels[0]}", texts, copyright_line))
    for name, spdx, source, rels in HYDRA_COMPONENTS:
        texts = [(rel, read_text(HYDRA_TEXTS / rel)) for rel in rels]
        out.append(Component(name, spdx, source, texts))
    return out


def msys2_licence_files(db: Path, name: str, version: str) -> list[str]:
    files = db / f"{name}-{version}" / "files"
    if not files.is_file():
        raise ValueError(f"MSYS2 package {name} {version} is not in the pacman database {db}")
    return sorted(
        line.strip()
        for line in files.read_text(encoding="utf-8").splitlines()
        if "/share/licenses/" in line and not line.strip().endswith("/")
    )


def msys2_components(provenance: dict[str, object], db: Path, msys2_root: Path) -> list[Component]:
    versions = provenance.get("msys2_ucrt64_packages") or {}
    bases = provenance.get("msys2_ucrt64_package_bases") or {}
    if not isinstance(versions, dict) or not isinstance(bases, dict):
        raise ValueError("build-provenance.json: msys2_ucrt64_packages must be an object")
    out: list[Component] = []
    for name, version in sorted(versions.items()):
        short = short_name(name)
        texts = [
            (rel, read_text(msys2_root / rel)) for rel in msys2_licence_files(db, name, version)
        ]
        if not texts:
            texts = [
                (rel, read_text(HYDRA_TEXTS / rel)) for rel in MSYS2_FALLBACK_TEXTS.get(short, ())
            ]
        base = bases.get(name) or name
        out.append(
            Component(
                f"{short} {version} (MSYS2 UCRT64 package)",
                "see licence text",
                f"msys2-sources/{base}-{version}.src.tar.zst",
                texts,
                MSYS2_COPYRIGHT.get(short, ""),
            )
        )

    def names_of(pkg: str) -> set[str]:
        base = str(bases.get(pkg) or "")
        names = {short_name(pkg)}
        if base.startswith(MSYS2_BASE_PREFIX):
            names.add(base[len(MSYS2_BASE_PREFIX) :])
        return names

    with_text = {n for n, c in zip(sorted(versions), out, strict=True) if c.texts}
    for alternatives in LINKED_MSYS2:
        matches = {
            pkg
            for pkg in versions
            if any(n == a or n.startswith(a + "-") for n in names_of(pkg) for a in alternatives)
        }
        label = " or ".join(alternatives)
        if not matches:
            raise ValueError(
                f"linked MSYS2 package '{label}' is not recorded in build-provenance.json"
            )
        if not matches & with_text:
            raise ValueError(f"no licence text for linked MSYS2 package '{label}'")
    return [c for c in out if c.texts]


def render(package_version: str, components: list[Component]) -> str:
    rule = "=" * 78
    lines = [
        f"Enhanced Sunshine {package_version}: third-party licences",
        rule,
        "",
        "Enhanced Sunshine is a modified version of Sunshine, modified by URSIEN LTDA",
        "for Hydra Multi-Seat. Not affiliated with or endorsed by LizardByte or the",
        "Sunshine project. The program as a whole is licensed under the GNU General",
        "Public License version 3 (LICENSE); see NOTICE for the modifications.",
        "",
        "This file reproduces the licence texts and copyright notices of the",
        "components linked into sunshine.exe or shipped beside it (zlib1.dll). Their",
        "complete source code is in the Corresponding Source archive for this version:",
        f"  {SOURCE_URL}",
        "",
        "Contents",
    ]
    for i, comp in enumerate(components, 1):
        lines.append(f"  {i:>2}. {comp.name}")
    seen: dict[str, str] = {}
    for i, comp in enumerate(components, 1):
        lines += ["", "", rule, f"{i}. {comp.name}", f"   Licence: {comp.license}"]
        if comp.copyright:
            lines.append(f"   {comp.copyright}")
        lines += [f"   Source: {comp.source}", rule]
        for label, text in comp.texts:
            digest = hashlib.sha256(text.encode("utf-8")).hexdigest()
            lines += ["", f"--- {label} ---", ""]
            if digest in seen:
                lines.append(f"[Same text as {seen[digest]} above.]")
            else:
                seen[digest] = f"{label} under {i}. {comp.name}"
                lines.append(text.rstrip("\n"))
    return "\n".join(lines) + "\n"


def generate(
    *,
    upstream: Path,
    provenance_path: Path,
    pacman_db: Path,
    msys2_root: Path,
) -> str:
    provenance = json.loads(provenance_path.read_text(encoding="utf-8"))
    ffmpeg_mode = str(provenance.get("ffmpeg_mode", "hw-only"))
    components = upstream_components(upstream, ffmpeg_mode)
    components += msys2_components(provenance, pacman_db, msys2_root)
    return render(str(provenance.get("package_version", "")), components)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--upstream", type=Path, required=True, help="Sunshine source tree as built")
    ap.add_argument("--provenance", type=Path, required=True, help="build-provenance.json")
    ap.add_argument("--out", type=Path, required=True, help="THIRD-PARTY-LICENSES.txt to write")
    ap.add_argument("--pacman-db", type=Path, default=Path("/var/lib/pacman/local"))
    ap.add_argument("--msys2-root", type=Path, default=Path("/"))
    args = ap.parse_args(argv)
    try:
        text = generate(
            upstream=args.upstream,
            provenance_path=args.provenance,
            pacman_db=args.pacman_db,
            msys2_root=args.msys2_root,
        )
    except (ValueError, OSError) as err:
        print(f"sunshine_licenses: {err}", file=sys.stderr)
        return 2
    args.out.write_text(text, encoding="utf-8", newline="\n")
    print(f"sunshine_licenses: wrote {args.out} ({len(text.encode('utf-8'))} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
