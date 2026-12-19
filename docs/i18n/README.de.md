<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**Ein 0,5 MB Remote-Desktop auf Basis von Tailscale.**

**[Website](https://tailremote.com/de)** &nbsp;·&nbsp; **[Docs](https://tailremote.com/de/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[Unterstützen](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<a href="README.ja.md">日本語</a> ·
<a href="README.ko.md">한국어</a> ·
<b>Deutsch</b> ·
<a href="README.fr.md">Français</a> ·
<a href="README.es.md">Español</a> ·
<a href="README.pt.md">Português</a>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/hero-light.svg" />
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: 0,5 MB nativer Host streamt per P2P WebRTC in jeden Browser" />
</picture>

</div>

<br />

> Jeder moderne Browser dekodiert bereits Hardware-HEVC über WebRTC. Deine Geräte teilen sich bereits einen verschlüsselten WireGuard-Tunnel. Dennoch verlangen Remote-Desktop-Tools immer noch 100 MB Electron-Clients, Cloud-Konten und Drittanbieter-Relays.
>
> **TailRemote ist der fehlende 0,5 MB native Host.** Installiere ihn auf macOS oder Windows, öffne einen Link oder scanne den QR-Code auf Desktop, iPad oder Smartphone, und dein Bildschirm ist sofort da - mit bis zu 120fps, Peer-to-Peer.

<br />

## Schnellstart

Lass deinen Agent es installieren:

```text
Lies https://tailremote.com/SKILL.md und installiere TailRemote auf diesem Rechner.
```

Oder auf dem traditionellen Weg:

| Plattform | Voraussetzungen | Direkter Download |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0,50 MB) · [R2-Mirror](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0,47 MB) · [Portable .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [R2-Mirror](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **Host installieren** - auf macOS **TailRemote.app** in `/Applications` ziehen und **Bildschirmaufnahme** sowie **Bedienungshilfen** erlauben; auf Windows den Single-File-Installer ausführen (siehe [windows/README.md](../../windows/README.md)).
2. **HTTPS Certificates aktivieren** in deiner [Tailscale Admin Console](https://login.tailscale.com/admin/dns) - oder TailRemote in den **LAN / VPN**-Modus für lokale Netze, Headscale, NetBird, ZeroTier oder eigenes WireGuard schalten.
3. **Verbinden** durch Öffnen von `https://<your-machine>.ts.net:7443` im Browser oder Scannen des QR-Codes in TailRemote – ohne TailRemote-Viewer-App (im Tailscale-Modus muss das Gerät im Tailnet sein; im LAN-/VPN-Modus direkt öffnen).

<br />

## Vergleich

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Browser-Viewer (keine Client-App)** | **Ja (jeder Browser)** | Web (Konto / Cloud) | Web (Pro / Vorschau) | Nein | Nein |
| **Host-Paketgröße** | **0,50 MB** macOS / **0,47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **Kein Cloud-Relay & keine Paywall** | **Ja** (AGPL-3.0, Tailscale / LAN) | Nein (Abo / Popups) | Self-Host oder Relay | Konto / Warp bezahlt | **Ja** (LAN / VPN) |
| **Hardware-HEVC bis 120fps** | **Ja** | Nein (Office-FPS) | Teilweise | **Ja** | **Ja** |
| **Virtuelles Display + Match Screen** | **Ja** (nativ / 1-Klick-VDD) | Begrenzt / bezahlt | Manuell | Bezahlt (Warp) | Manuell |
| **Remote-Entsperrung (Sperrbildschirm / UAC)** | **Ja** (nativer Dienst) | **Ja** | **Ja** | Eingeschränkt | **Ja** |
| **Agent-taugliche CLI + `SKILL.md`** | **Ja** | Nein | Nein | Nein | Nein |
| **Ad-hoc-Support für Laien** | Nein (Tailscale oder LAN/VPN nötig) | **Ja** | **Ja** | Konto nötig | Nein (LAN / VPN) |
| **Linux-Host** | Geplant | **Ja** | **Ja** | Nur Client | **Ja** |
| **HDR / 4:4:4 / Gamepad-Streaming** | Nein (4:2:0-SDR-Desktop-Fokus) | Nein | Nein | **Ja** (4:4:4 bezahlt) | **Ja** |

<br />

## Unter der Haube

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="TailRemote Zero-Relay-P2P-Architektur: Jeder Browser verbindet sich direkt per WebRTC DTLS/SRTP über Tailscale WireGuard oder LAN mit dem macOS- oder Windows-Host ohne Cloud-Server" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="TailRemote nativer Stack ohne Framework: ScreenCaptureKit und DXGI, VideoToolbox und NVENC/AMF/QSV Hardware-HEVC sowie eigenes TailRTC ohne Electron oder Qt" />
</picture>
</div>

<br />

- **Eigene reine C-WebRTC-Engine (`TailRTC`)** - Ersetzt Googles mehrere MB großes `libwebrtc` durch einen schlanken C-Stack: Dual-Stack-IPv6-ICE/STUN, minimales Mbed TLS 3.6.4 DTLS-SRTP, RFC 7798 HEVC/H.264, NACK/RTX, TWCC/GCC-Staukontrolle, SCTP/DCEP-Datenkanäle sowie Hardware-Encoding (`VideoToolbox`, NVENC, AMF, QuickSync) und Opus-Audio. Verkleinert die signierte macOS `.dmg` auf **`0,50 MB`**.
- **Native Hosts ohne Frameworks** - 100 % reines AppKit + `Network.framework` HTTP/1.1 auf macOS (kein `SwiftUI`, kein `Combine`, keine Drittanbieter-Frameworks); reines Win32/Direct2D + Winsock2 HTTP/1.1 und LUID-abgeglichene Windows Media Foundation auf Windows (kein Electron, kein WebView, kein FFmpeg, keine externen DLLs). Der Windows-Installer ist nur **`0,47 MB`** groß.
- **Für Desktop und Touch gebaut** - Öffnet auf Chromium-Desktops rahmenlose Standalone-App-Fenster; auf Smartphones und Tablets rendert TailRemote einen verzögerungsfreien lokalen GPU-SVG-Cursor, ein gebogenes Mouse-Top-Dock, OS-abhängige Modifikatortasten (`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`) und 3-Zonen-Drag-and-Drop (**Downloads**, **Desktop**, **Zwischenablage**).
- **Virtuelle Displays & Remote-Entsperrung** - Native HiDPI-Retina-Displays auf Headless-Macs, 1-Klick-Installation des Open-Source-VDD auf Windows mit SHA-256-Prüfung sowie ein winziger lokaler `SMAppService`-LaunchDaemon / Windows-Dienst für Sperrbildschirm- und UAC-Eingaben.

<br />

## CLI & AI-Agents

macOS und Windows liefern eine `tailremote`-CLI mit klarer Klartext-Ausgabe für Menschen und KI-Agenten mit (Details in [SKILL.md](../../SKILL.md)):

```sh
tailremote start                                           # Host lautlos starten & URL ausgeben
tailremote status                                          # URL, Displays, Berechtigungen, Sitzungen & Peers
tailremote display add --width 1920 --height 1080 --hidpi  # 2x HiDPI virtuelles Display anlegen (macOS)
tailremote stop
```

<details>
<summary><b>Aus dem Quellcode bauen &amp; Entwicklung</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Anleitungen für Apple-Notarisierung (`macos/release.sh`), Benchmarks und E2E-Tests findest du in **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)**.

</details>

<br />

## Philosophie

Als Nächstes kommt der **Linux-Host** (Wayland PipeWire + X11, Headless-Virtual-Display, `uinput`).

TailRemote ist ein **opinionated Open-Source-Projekt** (kein Open-Contribution-Projekt), das im Clean-Room-Ansatz gepflegt wird; externe Pull Requests sowie vorgeschlagene Code-Patches oder Implementierungen werden weder benötigt noch angenommen (externe PRs werden automatisch geschlossen). Wirklich hilfreich ist ein [Issue](https://github.com/LewisOrton/tailremote/issues) mit klaren Fehlerberichten samt Reproduktionsschritten, Testfällen, Diagnosedaten aus der Praxis (einschließlich `tailremote status`) oder Feature- und Design-Ideen.

<br />

## Unterstützen

Wenn TailRemote dir ein kostenpflichtiges Remote-Desktop-Abo erspart hat, unterstütze gerne die Weiterentwicklung:

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
Lizenziert unter <a href="../../LICENSE">AGPL-3.0</a> · <a href="../../SECURITY.md">Sicherheit</a> · <a href="../../THIRD_PARTY_LICENSES.md">Drittanbieter-Lizenzen</a><br />
Entwickelt von <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">Unterstützen</a>
</sub>

</div>
