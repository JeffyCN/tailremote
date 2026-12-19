<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**Un bureau à distance d'environ 0,5 Mo, basé sur Tailscale.**

**[Site web](https://tailremote.com/fr)** &nbsp;·&nbsp; **[Docs](https://tailremote.com/fr/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[Soutenir](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<a href="README.ja.md">日本語</a> ·
<a href="README.ko.md">한국어</a> ·
<a href="README.de.md">Deutsch</a> ·
<b>Français</b> ·
<a href="README.es.md">Español</a> ·
<a href="README.pt.md">Português</a>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/hero-light.svg" />
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote : hôte natif d'environ 0,5 Mo diffusant en WebRTC P2P vers tout navigateur" />
</picture>

</div>

<br />

> Chaque navigateur moderne décode déjà le HEVC matériel via WebRTC. Vos appareils partagent déjà un tunnel WireGuard chiffré. Pourtant, les logiciels de bureau à distance exigent encore des clients Electron de 100 Mo, des comptes cloud et des relais tiers.
>
> **TailRemote est l'hôte natif d'environ 0,5 Mo qui manquait.** Installez-le sur macOS ou Windows, ouvrez un lien ou scannez un QR code depuis un ordinateur, un iPad ou un téléphone, et votre écran est là - jusqu'à 120fps, en pair-à-pair.

<br />

## Démarrage rapide

Demandez à votre agent de l'installer :

```text
Lis https://tailremote.com/SKILL.md et installe TailRemote sur cette machine.
```

Ou, si vous préférez la méthode traditionnelle :

| Plateforme | Prérequis | Téléchargement direct |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0,50 Mo) · [Miroir R2](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0,47 Mo) · [Portable .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [Miroir R2](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **Installez l'hôte** sur la machine à contrôler - sur macOS, glissez **TailRemote.app** dans `/Applications` et accordez **Enregistrement de l'écran** et **Accessibilité** ; sur Windows, lancez l'installeur autonome (voir [windows/README.md](../../windows/README.md)).
2. **Activez HTTPS Certificates** dans votre [console Tailscale](https://login.tailscale.com/admin/dns) - ou basculez TailRemote en mode **LAN / VPN** pour les réseaux locaux, Headscale, NetBird, ZeroTier ou un WireGuard personnalisé.
3. **Connectez-vous** en ouvrant `https://<your-machine>.ts.net:7443` dans n'importe quel navigateur ou en scannant le QR code affiché par TailRemote - sans installer de client TailRemote (en mode Tailscale, l'appareil doit être connecté au tailnet ; en mode LAN / VPN, ouvrez directement).

<br />

## Comparatif

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Visionneuse navigateur (sans app)** | **Oui (tout navigateur)** | Web (compte / cloud) | Web (Pro / aperçu) | Non | Non |
| **Taille du paquet hôte** | **0,50 Mo** macOS / **0,47 Mo** Win | ~100-200 Mo+ | ~20-40 Mo | ~25-70 Mo | ~40-100+ Mo |
| **Sans relais tiers ni paywall** | **Oui** (AGPL-3.0, Tailscale / LAN) | Non (payant / popups) | Auto-hébergé ou relais | Compte / Warp payant | **Oui** (LAN / VPN) |
| **HEVC matériel jusqu'à 120fps** | **Oui** | Non (FPS bureautique) | Partiel | **Oui** | **Oui** |
| **Écran virtuel + adaptation résolution** | **Oui** (natif / VDD 1 clic) | Limité / payant | Manuel | Payant (Warp) | Manuel |
| **Déverrouillage distant (verrou / UAC)** | **Oui** (service natif) | **Oui** | **Oui** | Limité | **Oui** |
| **CLI prête pour agents + `SKILL.md`** | **Oui** | Non | Non | Non | Non |
| **Assistance ponctuelle grand public** | Non (Tailscale ou LAN/VPN requis) | **Oui** | **Oui** | Compte requis | Non (LAN / VPN) |
| **Hôte Linux** | Prévu | **Oui** | **Oui** | Client seul | **Oui** |
| **HDR / 4:4:4 / manettes de jeu** | Non (bureau SDR 4:2:0) | Non | Non | **Oui** (4:4:4 payant) | **Oui** |

<br />

## Sous le capot

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="Architecture P2P sans relais de TailRemote : tout navigateur se connecte directement à l'hôte macOS ou Windows en WebRTC DTLS/SRTP via Tailscale WireGuard ou LAN sans serveur cloud" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="Pile logicielle native sans framework de TailRemote : capture ScreenCaptureKit et DXGI, encodage matériel HEVC VideoToolbox et NVENC/AMF/QSV, et TailRTC maison sans Electron ni Qt" />
</picture>
</div>

<br />

- **Moteur WebRTC maison en C pur (`TailRTC`)** - Remplace le lourd `libwebrtc` de Google par une pile C dédiée : ICE/STUN IPv6 double pile, Mbed TLS 3.6.4 minimal DTLS-SRTP, HEVC/H.264 RFC 7798, NACK/RTX, contrôle de congestion TWCC/GCC, canaux SCTP/DCEP, encodage matériel (`VideoToolbox`, NVENC, AMF, QuickSync) et audio Opus. Réduit le `.dmg` macOS signé à **`0,50 Mo`**.
- **Hôtes natifs sans framework** - 100 % AppKit pur + `Network.framework` HTTP/1.1 sur macOS (sans `SwiftUI`, `Combine` ni framework tiers) ; Win32/Direct2D pur + Winsock2 HTTP/1.1 et Windows Media Foundation natif sur Windows (sans Electron, WebView, FFmpeg ni DLL tierce). L'installeur Windows unique ne pèse que **`0,47 Mo`**.
- **Pensé pour le bureau et le tactile** - Ouvre une fenêtre d'application sans bordure sur Chromium desktop ; sur mobile et tablette, affiche un curseur SVG local GPU à latence zéro, un dock souris arqué, des touches modificatrices adaptées à l'OS (`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`) et le glisser-déposer 3 zones (**Téléchargements**, **Bureau**, **Presse-papiers**).
- **Écrans virtuels et déverrouillage distant** - Écrans virtuels Retina HiDPI natifs sur Mac headless, pilote VDD open source en 1 clic avec vérification SHA-256 sur Windows, et minuscule service local `SMAppService` LaunchDaemon / Windows Service pour l'écran de verrouillage et l'UAC.

<br />

## CLI et agents IA

macOS et Windows embarquent une CLI `tailremote` en texte clair pour humains et agents IA (voir [SKILL.md](../../SKILL.md)) :

```sh
tailremote start                                           # Démarrer l'hôte en silence et afficher l'URL
tailremote status                                          # URL, écrans, permissions, sessions et pairs en ligne
tailremote display add --width 1920 --height 1080 --hidpi  # Créer un écran virtuel 2x HiDPI (macOS)
tailremote stop
```

<details>
<summary><b>Compiler depuis les sources et développement</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Consultez **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)** pour la notarisation Apple (`macos/release.sh`), les benchmarks et les tests E2E.

</details>

<br />

## Philosophie

La suite : l'**hôte Linux** (Wayland PipeWire + X11, écran virtuel headless, `uinput`).

TailRemote est un projet **open-source assumé** (non ouvert aux contributions externes) maintenu en salle blanche : les Pull Requests externes ainsi que les correctifs ou propositions d'implémentation de code ne sont ni nécessaires ni acceptés (les PR externes sont fermées automatiquement). Ce qui aide vraiment, c'est d'ouvrir une [Issue](https://github.com/LewisOrton/tailremote/issues) avec des rapports de bugs clairs et leurs étapes de reproduction, des cas de test, des diagnostics réels (y compris `tailremote status`) ou des orientations fonctionnelles et de conception.

<br />

## Soutenir

Si TailRemote a remplacé un abonnement payant ou vous a fait gagner du temps, vous pouvez soutenir le développement :

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
Sous licence <a href="../../LICENSE">AGPL-3.0</a> · <a href="../../SECURITY.md">Sécurité</a> · <a href="../../THIRD_PARTY_LICENSES.md">Licences tierces</a><br />
Créé par <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">Soutenir</a>
</sub>

</div>
