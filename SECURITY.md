# Security Policy

## Reporting a Vulnerability

If you discover a security vulnerability in Enhanced Sunshine (especially in our patches, the endpoint/source split pipe protocol, or our packaged Windows worker builds), please report it privately to:

- **Email:** `support@hydramultiseat.com` (subject prefix: `[Security] Enhanced Sunshine`)

Please include reproduction steps, affected version (e.g. `2026.914.233613-h8`), and any relevant logs. We will acknowledge receipt promptly and coordinate a fix and disclosure timeline.

For vulnerabilities in unmodified upstream Sunshine, please also consider upstream's security process at [SunshineStream/Sunshine Security Advisories](https://github.com/SunshineStream/Sunshine/security/advisories).

---

## Security & CVE Maintenance Policy

URSIEN maintains Enhanced Sunshine on a deliberate, stability-first cadence rather than auto-tracking daily upstream tags. We review advisories monthly (and immediately upon critical disclosures) across:

1. **Upstream Sunshine** (`SunshineStream/Sunshine` advisories — noting Enhanced Sunshine workers run without the Web UI/tray and with UPnP disabled)
2. **OpenSSL** (statically linked via MSYS2 UCRT64 — used for TLS/mTLS and AES stream crypto; can be rebuilt without an upstream Sunshine tag bump)
3. **FFmpeg** (statically linked via pinned `LizardByte/build-deps` — encoder/swscale/CBS paths only; no untrusted demuxing/decoding)
4. **`libdisplaydevice`** and secondary statically linked libraries (`zlib`, `libcurl`, `libopus`, `boost`, `moonlight-common-c`, `enet`, `MinHook`, `Simple-Web-Server`, `ViGEmClient`, `libvirtualhid`)

Critical or remotely exploitable vulnerabilities affecting reachable RTSP, ENet, or TLS paths trigger an immediate rebuild, re-sign, and refreshed Corresponding Source publication.
