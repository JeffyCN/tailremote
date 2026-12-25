<div align="center">

<br />

<img src="docs/assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**0.4 MB native remote desktop (win+mac), ultra-low-latency, butter smooth, built on Tailscale.**

**[Website](https://tailremote.com)** &nbsp;·&nbsp; **[Docs](https://tailremote.com/docs)** &nbsp;·&nbsp; **[SKILL.md](SKILL.md)** &nbsp;·&nbsp; **[Support](https://buymeacoffee.com/lewisorton)**

<sub>
<b>English</b> ·
<a href="docs/i18n/README.zh-CN.md">简体中文</a> ·
<a href="docs/i18n/README.zh-TW.md">繁體中文</a> ·
<a href="docs/i18n/README.ja.md">日本語</a> ·
<a href="docs/i18n/README.ko.md">한국어</a> ·
<a href="docs/i18n/README.de.md">Deutsch</a> ·
<a href="docs/i18n/README.fr.md">Français</a> ·
<a href="docs/i18n/README.es.md">Español</a> ·
<a href="docs/i18n/README.pt.md">Português</a>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/hero-light.svg" />
  <img src="docs/assets/hero-dark.svg" width="900" alt="TailRemote: under-0.5 MB native macOS and Windows remote desktop host streaming 120fps hardware HEVC via P2P WebRTC to any browser over Tailscale or LAN" />
</picture>

</div>

<br />

> Every modern browser already decodes hardware HEVC over WebRTC. Your devices already share an encrypted WireGuard tunnel. Yet remote desktop software still demands 100 MB Electron clients, cloud accounts, and third-party relays.
>
> **TailRemote is the missing 0.4 MB native host.** Install it on macOS or Windows, open a link or scan a QR code on any desktop, iPad, or phone, and your screen is right there - at up to 120fps, peer-to-peer.

<br />

## Fork Additions (`JeffyCN/tailremote`)

Fork additions: Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>.

This fork extends upstream **TailRemote v2.3.1** (`AGPL-3.0`) for private overlay meshes (**EasyTier**, WireGuard, Headscale, or isolated LANs) without Tailscale cloud certificates:

- **Zero-Token EasyTier HTTPS Gateway & Multi-Host Portal (`deploy/proxy/easytier_gateway.py`)**: Pure-Python TLS reverse proxy and host-discovery portal with strict CIDR allowlisting, automatic `tr_direct` cookie injection for official Windows/Linux hosts, Keep-Alive/Gzip asset acceleration, and LAN clipboard helper injection.
- **Multiplexed SFTP File Hub (`/files`, `deploy/proxy/files_ui.html`)**: Browser-based cross-host file manager backed by SSH `ControlMaster` SFTP with batch operations, inline preview, cross-host copy, and OS/SSH anti-lockout path protection.
- **Experimental Linux X11/Xvfb Native Host (`linux/`)**: Headless C11 `trlinux` host built on `tailrtc` with `--bind` and `--allow-cidr` network isolation, optional window-following capture with shadow/corner exclusion, on-demand idle hibernation and XDamage-gated encoding, plus hardened `systemd` and Windows Firewall deployment scripts under [`deploy/`](deploy/).

## Quick Start

Ask your agent to install it:

```text
Read https://tailremote.com/SKILL.md and install TailRemote on this machine.
```

Or, if you prefer the traditional way:

| Platform | Requirements | Direct Download |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0.50 MB) · [R2 Mirror](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0.47 MB) · [Portable .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [R2 Mirror](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **Install the host** on the machine you want to control - on macOS, drag **TailRemote.app** to `/Applications` and grant **Screen Recording** & **Accessibility**; on Windows, run the single-file installer (see [windows/README.md](windows/README.md)).
2. **Enable HTTPS Certificates** in your [Tailscale Admin Console](https://login.tailscale.com/admin/dns) - or switch TailRemote to **LAN / VPN** mode for local networks, Headscale, NetBird, ZeroTier, or custom WireGuard.
3. **Connect** by opening `https://<your-machine>.ts.net:7443` in any browser or scanning the QR code in TailRemote - no TailRemote viewer app needed (in Tailscale mode, your viewing device needs tailnet access; in LAN / VPN mode, open directly).

> **Restrictive Tailscale grants / firewalls:** the web UI uses `tcp:7443`, while WebRTC media uses ephemeral peer-to-peer UDP (`udp:*`). Allow both from viewer to host so ICE does not stall at `checking`.

<br />

## How It Compares

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Browser viewer (no viewer app)** | **Yes (any browser)** | Web (account / cloud) | Web (Pro / preview) | No | No |
| **Host package size** | **0.50 MB** macOS / **0.47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **No vendor cloud & no paywall** | **Yes** (AGPL-3.0, Tailscale / LAN) | No (paid / popups) | Self-host or relay | Account / Warp paid | **Yes** (LAN / VPN) |
| **Hardware HEVC up to 120fps** | **Yes** | No (office FPS) | Partial | **Yes** | **Yes** |
| **Virtual display + Match screen** | **Yes** (native / 1-click VDD) | Limited / paid | Manual setup | Paid (Warp) | Manual setup |
| **Remote unlock (Lock / UAC)** | **Yes** (native helper) | **Yes** | **Yes** | Limited | **Yes** |
| **Agent-ready CLI + `SKILL.md`** | **Yes** | No | No | No | No |
| **Ad-hoc support for non-tech users** | No (needs Tailscale or LAN/VPN) | **Yes** | **Yes** | Account | No (LAN / VPN) |
| **Linux host** | Planned | **Yes** | **Yes** | Client only | **Yes** |
| **HDR / 4:4:4 / Gamepad streaming** | No (4:2:0 SDR desktop focus) | No | No | **Yes** (4:4:4 paid) | **Yes** |

<br />

## Under the Hood

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/arch-light.svg" />
  <img src="docs/assets/arch-dark.svg" width="900" alt="TailRemote zero-relay P2P architecture: any browser connects directly to the macOS or Windows host via WebRTC DTLS/SRTP over Tailscale WireGuard or LAN with no cloud server" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/stack-light.svg" />
  <img src="docs/assets/stack-dark.svg" width="900" alt="TailRemote zero-framework native stack: ScreenCaptureKit and DXGI capture, VideoToolbox and NVENC/AMF/QSV HEVC encoding, and custom TailRTC without Electron or Qt" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="https://tailremote.com/api/size-history.svg?theme=dark" />
  <source media="(prefers-color-scheme: light)" srcset="https://tailremote.com/api/size-history.svg?theme=light" />
  <img src="https://tailremote.com/api/size-history.svg?theme=dark" width="900" alt="TailRemote release binary size history chart: signed macOS .dmg and Windows setup.exe installers tracked against the 500 KB ceiling from v1.0.0 to v1.2.0" />
</picture>
</div>

<br />

- **Custom pure-C WebRTC engine (`TailRTC`)** - Replaces Google's multi-megabyte `libwebrtc` with a small C11 stack ([`tailrtc/`](tailrtc/README.md)) supporting hardware HEVC/H.264 video (`VideoToolbox`, NVENC, AMF, QuickSync), Opus audio (Apple `AudioToolbox` on macOS, in-tree `TailOpus` on Windows), congestion control, and data channels. Brings the signed macOS `.dmg` down to **`0.50 MB`**.
- **Zero-framework native hosts** - Written directly against OS APIs: pure AppKit and `Network.framework` on macOS, and pure Win32/Direct2D and Winsock2 on Windows. No WebView, no FFmpeg, and no bundled runtime DLLs (`0.47 MB` Windows installer).
- **Built for desktop and touch** - Opens as a frameless desktop app window on macOS and Windows; on phones and tablets, adds a smooth local cursor, floating touch controls, OS-aware modifier keys (`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`), and drag-and-drop file transfer (**Downloads**, **Desktop**, **Clipboard**).
- **Virtual displays & remote unlock** - Creates native HiDPI virtual displays on headless Macs, offers a 1-click signed virtual display driver on Windows, and includes an optional local background helper so you can unlock the Lock Screen and answer UAC prompts remotely.

### `TailRTC` vs. `WebRTC M158` Benchmark

Measured on Apple M3 Pro (`macOS 27.2`, `swift test -c release`, commit `ed1e234`) on a high-entropy modern designer desktop workload (`1440p60` and `4K60 HEVC`), driving both Google `libwebrtc M158` and `TailRTC` into the same black-box `libwebrtc M158` receiver through a seeded UDP network-impairment proxy (full details in [tailrtc/README.md](tailrtc/README.md)):

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/bench-tailrtc-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/bench-tailrtc-light.svg" />
  <img src="docs/assets/bench-tailrtc-dark.svg" width="900" alt="TailRTC vs. Google libwebrtc M158 Release benchmark on Apple M3 Pro: -85% 1440p60 HEVC full p99 latency, -73% 4K60 HEVC full p99, -50% 4K60 CPU, -90% congestion step p95 latency, -75% drops, and -96% binary footprint" />
</picture>
</div>

### `TailHTTP` Benchmark (`Network.framework` & Pure Winsock2)

Both hosts replace third-party HTTP libraries (`FlyingFox` on macOS, `cpp-httplib` on Windows) with purpose-built RFC 9112 HTTP/1.1 servers (`TailHTTP`, ~520 LOC per platform) verified against black-box contract tests:

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/assets/bench-tailhttp-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="docs/assets/bench-tailhttp-light.svg" />
  <img src="docs/assets/bench-tailhttp-dark.svg" width="900" alt="TailHTTP loopback benchmark on macOS (vs. FlyingFox 0.27.1: 4.25x faster chunked upload, -97% peak RAM, -35% binary) and Windows (vs. cpp-httplib 0.20.1: 6.46x faster concurrent API, -89% peak RAM)" />
</picture>
</div>

<br />

## CLI & AI Agents

Both macOS and Windows ship a clean `tailremote` CLI with plain-text output for humans and AI agents (see [SKILL.md](SKILL.md)):

```sh
tailremote start                                           # Start host silently & print URL
tailremote status                                          # URL, displays, permissions, active sessions & peers
tailremote display add --width 1920 --height 1080 --hidpi  # Create a 2x HiDPI virtual display (macOS)
tailremote stop
```

<details>
<summary><b>Build from source &amp; development</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64

# Linux X11/Xvfb host (CMake 3.16+, OpenSSL 3, libx264, X11/XFixes/XDamage/Xtst, ALSA, Opus)
bash linux/build.sh
./linux/build/trlinux start --foreground --bind 127.0.0.1 --port 7444 --display :97 --web-root ./web
```

### Linux Host & Private Overlay Gateway Notes

- **Crypto backend**: Linux builds link against the system OpenSSL 3 library (`TAILRTC_CRYPTO_BACKEND=openssl`) without bundling architecture-specific static archives, enabling native and cross-compiled `aarch64`/`armhf`/`x86_64` builds.
- **Network isolation**: Non-wildcard `--bind` addresses and `--allow-cidr` lists scope both HTTP signaling and TailRTC UDP/ICE sockets.
- **Session security**: Managed `Xvfb` displays use a per-session `0600` `MIT-MAGIC-COOKIE-1` `Xauthority` file (`-auth`), `O_CLOEXEC`/`SOCK_CLOEXEC` file descriptors, and a dedicated input worker thread decoupled from TailRTC I/O.
- **Overlay gateway**: `deploy/proxy/tailremote-gateway.service` provisions private `0700` `StateDirectory` and `RuntimeDirectory` paths (for spool, overrides, and SSH `ControlMaster` sockets), and enforces protected-path guards across all file hub write, upload, chmod, mkdir, paste, rename, and delete routes.

See **[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)** for Apple notarization (`macos/release.sh`), benchmark harness, and E2E test instructions.

</details>

<br />

## Philosophy

Linux host (Wayland PipeWire + X11, headless virtual display, `uinput`) is next.

TailRemote is an **opinionated, open-source** (not open-contribution) project maintained clean-room, so external pull requests and suggested code patches or implementations are not needed or accepted (PRs are closed automatically). What genuinely helps is opening an [Issue](https://github.com/LewisOrton/tailremote/issues) with clear bug reports and reproduction steps, test cases, real-world diagnostics (including `tailremote status`), or feature and design directions.

<br />

## Star History

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="https://tailremote.com/api/stars.svg?theme=dark" />
  <source media="(prefers-color-scheme: light)" srcset="https://tailremote.com/api/stars.svg?theme=light" />
  <img src="https://tailremote.com/api/stars.svg?theme=dark" width="900" alt="TailRemote GitHub Star History chart" />
</picture>
</div>

<br />

## Support

If TailRemote replaced a paid remote desktop subscription or saved you a headache, consider supporting ongoing development:

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
Licensed under <a href="LICENSE">AGPL-3.0</a> · <a href="SECURITY.md">Security</a> · <a href="THIRD_PARTY_LICENSES.md">Third-Party Licenses</a><br />
Built by <a href="https://lewiso.com/about">Lewis Orton</a> (<a href="https://x.com/mumblinglewis">@mumblinglewis</a>) · <a href="https://buymeacoffee.com/lewisorton">Support</a>
</sub>

</div>
