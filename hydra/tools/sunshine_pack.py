"""Pack Hydra's enhanced Sunshine worker payload into a deterministic zip and print its pins.

Peer of `tools/mttvdd_pack.py` for the enhanced Sunshine worker (`OWE-473` / `Q1086`).
Writes a deterministic deflated zip (level 9, fixed timestamp, Unix 0644, sorted POSIX paths,
no data descriptors) matching the unpacker in `hydra_config::sunshine_component`:

    python3 -m tools.sunshine_pack --dir <signed stage dir> --out <zip>

Prints the `PACKAGE_VERSION`, `ZIP_NAME`, `ZIP_SHA256`, and `FILES` values for
`platform/config/src/sunshine_component.rs` (or `--json` for machine-readable output).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UPSTREAM_ENV = ROOT / "third-party" / "sunshine" / "upstream.env"

# LICENSE (GPL-3.0), NOTICE (modifications, source offer) and THIRD-PARTY-LICENSES.txt (full texts
# and copyright notices of the linked libraries, written by build-windows.sh) travel in the zip.
REQUIRED_FILES = (
    "LICENSE",
    "NOTICE",
    "THIRD-PARTY-LICENSES.txt",
    "assets/apps.json",
    "assets/box.png",
    "assets/desktop.png",
    "sunshine.exe",
    "zlib1.dll",
)
ALLOWED_CODE_FILES = frozenset({"sunshine.exe", "zlib1.dll"})
CODE_SUFFIXES = frozenset({".exe", ".dll", ".sys", ".ps1", ".cat", ".ocx", ".scr"})
FORBIDDEN_SUFFIXES = frozenset({".pdb", ".ilk", ".exp", ".lib", ".obj"})
FORBIDDEN_NAMES = frozenset({".ds_store", "thumbs.db", "desktop.ini"})
SHADERS_PREFIX = "assets/shaders/directx/"
VERSION_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
DEFAULT_DATE = (2026, 1, 1, 0, 0, 0)


def parse_upstream_env(path: Path = UPSTREAM_ENV) -> dict[str, str]:
    """Parse simple KEY="VALUE" assignments from third-party/sunshine/upstream.env."""
    env: dict[str, str] = {}
    if not path.is_file():
        return env
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if val.startswith("("):
            continue
        if len(val) >= 2 and val[0] == val[-1] and val[0] in ('"', "'"):
            val = val[1:-1]
        env[key] = val
    return env


def default_package_version(env_path: Path = UPSTREAM_ENV) -> str:
    env = parse_upstream_env(env_path)
    tag = env.get("UPSTREAM_TAG", "").lstrip("v")
    rev = env.get("HYDRA_PATCH_REV", "")
    if not tag or not rev:
        raise ValueError(f"UPSTREAM_TAG and HYDRA_PATCH_REV must be set in {env_path}")
    return f"{tag}-{rev}"


def date_from_version(version: str) -> tuple[int, int, int, int, int, int]:
    """Derive a stable ZIP timestamp from CalVer tags like 2026.914.233613-h1."""
    m = re.match(r"^(\d{4})\.(\d{3,4})\.\d+", version)
    if not m:
        return DEFAULT_DATE
    year = int(m.group(1))
    md = m.group(2)
    month = int(md[:-2])
    day = int(md[-2:])
    if 1980 <= year <= 2107 and 1 <= month <= 12 and 1 <= day <= 31:
        return (year, month, day, 0, 0, 0)
    return DEFAULT_DATE


def parse_date(text: str) -> tuple[int, int, int, int, int, int]:
    m = re.match(r"^(\d{4})-(\d{2})-(\d{2})$", text)
    if not m:
        raise ValueError(f"invalid --date '{text}' (expected YYYY-MM-DD)")
    year, month, day = int(m.group(1)), int(m.group(2)), int(m.group(3))
    if not (1980 <= year <= 2107 and 1 <= month <= 12 and 1 <= day <= 31):
        raise ValueError(f"out-of-range --date '{text}'")
    return (year, month, day, 0, 0, 0)


def collect_and_validate(src: Path) -> list[tuple[str, Path]]:
    """Return sorted (posix_rel_path, abs_path) pairs after validating the staged tree."""
    if not src.is_dir():
        raise ValueError(f"stage directory does not exist: {src}")

    entries: list[tuple[str, Path]] = []
    for item in sorted(src.rglob("*")):
        if item.is_symlink():
            raise ValueError(f"symlink not allowed in worker package: {item.relative_to(src)}")
        if item.is_dir():
            continue
        rel = item.relative_to(src).as_posix()
        parts = rel.split("/")
        if any(p in ("", ".", "..") or p.startswith(".") for p in parts):
            raise ValueError(f"unsafe or hidden path in worker package: {rel}")
        name_low = item.name.lower()
        suf_low = item.suffix.lower()
        if name_low in FORBIDDEN_NAMES:
            raise ValueError(f"junk file not allowed in worker package: {rel}")
        if suf_low in FORBIDDEN_SUFFIXES:
            raise ValueError(f"debug/build artifact not allowed in worker package: {rel}")
        if suf_low in CODE_SUFFIXES and rel not in ALLOWED_CODE_FILES:
            raise ValueError(
                f"unexpected executable/code file in worker package: {rel} "
                f"(allowed: {', '.join(sorted(ALLOWED_CODE_FILES))})"
            )
        entries.append((rel, item))

    entries.sort(key=lambda pair: pair[0])
    present = {rel for rel, _ in entries}

    missing = [req for req in REQUIRED_FILES if req not in present]
    if missing:
        raise ValueError(f"missing required file(s) in {src}: {', '.join(missing)}")

    has_shader = any(
        rel.startswith(SHADERS_PREFIX) and rel.lower().endswith(".hlsl") for rel in present
    )
    if not has_shader:
        raise ValueError(f"no DirectX .hlsl shaders found under {src / SHADERS_PREFIX}")

    return entries


def verify_ev_signatures(src: Path, expected_cn: str = "URSIEN LTDA") -> None:
    """Verify sunshine.exe and zlib1.dll carry valid Authenticode signatures from expected_cn."""
    if shutil.which("osslsigncode") is None:
        raise RuntimeError("osslsigncode is required for --check-signed")
    for rel in sorted(ALLOWED_CODE_FILES):
        target = src / rel
        proc = subprocess.run(
            ["osslsigncode", "verify", "-in", str(target)],
            capture_output=True,
            text=True,
            check=False,
        )
        report = proc.stdout + proc.stderr
        if f"CN={expected_cn}" not in report:
            raise ValueError(f"{rel}: not signed by CN={expected_cn}")
        cur = re.search(r"Current message digest\s*:\s*(\S+)", report)
        calc = re.search(r"Calculated message digest\s*:\s*(\S+)", report)
        if not cur or not calc or cur.group(1).lower() != calc.group(1).lower():
            raise ValueError(f"{rel}: Authenticode message digest verification failed")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def pack(
    src: Path,
    out: Path,
    *,
    date: tuple[int, int, int, int, int, int] = DEFAULT_DATE,
    compression: str = "deflated",
) -> list[tuple[str, str]]:
    """Write deterministic zip at `out` and return sorted (posix_path, sha256) pairs."""
    if compression == "deflated":
        method = zipfile.ZIP_DEFLATED
        level: int | None = 9
    elif compression == "stored":
        method = zipfile.ZIP_STORED
        level = None
    else:
        raise ValueError(f"unsupported compression: {compression}")

    entries = collect_and_validate(src)
    file_hashes: list[tuple[str, str]] = []
    out.parent.mkdir(parents=True, exist_ok=True)

    with zipfile.ZipFile(out, "w", compression=method) as zf:
        for rel, path in entries:
            data = path.read_bytes()
            file_hashes.append((rel, sha256_bytes(data)))
            info = zipfile.ZipInfo(rel, date_time=date)
            info.create_system = 3  # Unix
            info.external_attr = 0o644 << 16
            info.compress_type = method
            # writestr writes exact sizes and CRC in the local header (flag_bits bit 3 = 0,
            # no data descriptors), matching hydra_config's local-header zip reader.
            zf.writestr(info, data, compress_type=method, compresslevel=level)

    return file_hashes


def format_rust_pins(
    package_version: str, zip_name: str, zip_sha256: str, file_hashes: list[tuple[str, str]]
) -> str:
    lines = [
        f'pub const PACKAGE_VERSION: &str = "{package_version}";',
        f'pub const ZIP_NAME: &str = "{zip_name}";',
        f'pub const ZIP_SHA256: &str = "{zip_sha256}";',
        f"pub const FILES: [(&str, &str); {len(file_hashes)}] = [",
    ]
    for rel, digest in file_hashes:
        lines.append(f'    ("{rel}", "{digest}"),')
    lines.append("];")
    return "\n".join(lines)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description="Pack Hydra's enhanced Sunshine worker into a deterministic zip and print pins."
    )
    ap.add_argument("--dir", type=Path, required=True, help="staged (and signed) worker folder")
    ap.add_argument("--out", type=Path, required=True, help="output zip path")
    ap.add_argument(
        "--version",
        default=None,
        help="package version segment (default: derived from third-party/sunshine/upstream.env)",
    )
    ap.add_argument(
        "--compression",
        choices=("deflated", "stored"),
        default="deflated",
        help="zip compression method (default: deflated, level 9)",
    )
    ap.add_argument(
        "--date",
        default=None,
        help="fixed UTC date YYYY-MM-DD for zip entries (default: derived from version)",
    )
    ap.add_argument(
        "--check-signed",
        action="store_true",
        help="require EV Authenticode signatures (CN=URSIEN LTDA) on sunshine.exe and zlib1.dll",
    )
    ap.add_argument(
        "--json",
        action="store_true",
        help="print machine-readable JSON pins instead of Rust constants",
    )
    args = ap.parse_args(argv)

    try:
        version = args.version if args.version is not None else default_package_version()
        if not VERSION_RE.match(version):
            raise ValueError(f"invalid --version '{version}' (must be a single safe path segment)")
        date = parse_date(args.date) if args.date else date_from_version(version)
        if args.check_signed:
            verify_ev_signatures(args.dir)
        file_hashes = pack(args.dir, args.out, date=date, compression=args.compression)
    except (ValueError, RuntimeError) as err:
        print(f"sunshine_pack: {err}", file=sys.stderr)
        return 2

    zip_sha = sha256_bytes(args.out.read_bytes())
    zip_name = args.out.name
    if args.json:
        payload = {
            "package_version": version,
            "zip_name": zip_name,
            "zip_sha256": zip_sha,
            "zip_bytes": args.out.stat().st_size,
            "compression": args.compression,
            "files": [{"path": rel, "sha256": digest} for rel, digest in file_hashes],
        }
        print(json.dumps(payload, indent=2))
    else:
        print(format_rust_pins(version, zip_name, zip_sha, file_hashes))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
