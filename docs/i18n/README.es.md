<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**Un escritorio remoto de 0,5 MB basado en Tailscale.**

**[Sitio web](https://tailremote.com/es)** &nbsp;·&nbsp; **[Docs](https://tailremote.com/es/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[Apoyar](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<a href="README.ja.md">日本語</a> ·
<a href="README.ko.md">한국어</a> ·
<a href="README.de.md">Deutsch</a> ·
<a href="README.fr.md">Français</a> ·
<b>Español</b> ·
<a href="README.pt.md">Português</a>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/hero-light.svg" />
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: host nativo de 0,5 MB transmitiendo por WebRTC P2P a cualquier navegador" />
</picture>

</div>

<br />

> Todos los navegadores modernos ya decodifican HEVC por hardware sobre WebRTC. Tus dispositivos ya comparten un túnel cifrado de WireGuard. Sin embargo, el software de escritorio remoto sigue pidiendo clientes Electron de 100 MB, cuentas en la nube y servidores de retransmisión de terceros.
>
> **TailRemote es el host nativo de 0,5 MB que faltaba.** Instálalo en macOS o Windows, abre un enlace o escanea un código QR en cualquier ordenador, iPad o móvil, y tendrás tu pantalla al instante - hasta 120fps, punto a punto.

<br />

## Inicio rápido

Pídele a tu agente que lo instale:

```text
Lee https://tailremote.com/SKILL.md e instala TailRemote en este equipo.
```

O, si prefieres el método tradicional:

| Plataforma | Requisitos | Descarga directa |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0,50 MB) · [Espejo R2](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0,47 MB) · [Portable .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [Espejo R2](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **Instala el host** en el equipo que quieres controlar - en macOS, arrastra **TailRemote.app** a `/Applications` y concede permisos de **Grabación de pantalla** y **Accesibilidad**; en Windows, ejecuta el instalador de archivo único (ver [windows/README.md](../../windows/README.md)).
2. **Activa HTTPS Certificates** en tu [Consola de Tailscale](https://login.tailscale.com/admin/dns) - o cambia TailRemote al modo **LAN / VPN** para redes locales, Headscale, NetBird, ZeroTier o WireGuard propio.
3. **Conéctate** abriendo `https://<your-machine>.ts.net:7443` en cualquier navegador o escaneando el código QR en TailRemote - sin instalar visor de TailRemote (en modo Tailscale, el dispositivo debe estar en tu tailnet; en modo LAN / VPN, abre el enlace directamente).

<br />

## Comparativa

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Visor en navegador (sin instalar app)** | **Sí (cualquier navegador)** | Web (cuenta / nube) | Web (Pro / vista previa) | No | No |
| **Tamaño del paquete host** | **0,50 MB** macOS / **0,47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **Sin relay ni paywall** | **Sí** (AGPL-3.0, Tailscale / LAN) | No (de pago / avisos) | Propio o relay | Cuenta / Warp de pago | **Sí** (LAN / VPN) |
| **HEVC por hardware hasta 120fps** | **Sí** | No (FPS de oficina) | Parcial | **Sí** | **Sí** |
| **Pantalla virtual + ajuste de pantalla** | **Sí** (nativo / VDD en 1 clic) | Limitado / de pago | Manual | De pago (Warp) | Manual |
| **Desbloqueo remoto (bloqueo / UAC)** | **Sí** (servicio nativo) | **Sí** | **Sí** | Limitado | **Sí** |
| **CLI para agentes + `SKILL.md`** | **Sí** | No | No | No | No |
| **Soporte ad-hoc a usuarios no técnicos** | No (requiere Tailscale o LAN/VPN) | **Sí** | **Sí** | Requiere cuenta | No (LAN / VPN) |
| **Host Linux** | Planificado | **Sí** | **Sí** | Solo cliente | **Sí** |
| **HDR / 4:4:4 / mando de juego** | No (enfoque escritorio 4:2:0 SDR) | No | No | **Sí** (4:4:4 de pago) | **Sí** |

<br />

## Bajo el capó

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="Arquitectura P2P sin servidores intermedios de TailRemote: cualquier navegador se conecta directamente al host macOS o Windows por WebRTC DTLS/SRTP sobre Tailscale WireGuard o LAN" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="Arquitectura nativa sin frameworks de TailRemote: captura con ScreenCaptureKit y DXGI, HEVC por hardware con VideoToolbox y NVENC/AMF/QSV, y TailRTC propio sin Electron ni Qt" />
</picture>
</div>

<br />

- **Motor WebRTC propio en C puro (`TailRTC`)** - Sustituye el pesado `libwebrtc` de Google por una pila C hecha a medida: ICE/STUN IPv6 dual-stack, Mbed TLS 3.6.4 mínimo DTLS-SRTP, HEVC/H.264 RFC 7798, NACK/RTX, control de congestión TWCC/GCC, canales SCTP/DCEP, codificación por hardware (`VideoToolbox`, NVENC, AMF, QuickSync) y audio Opus. Reduce el `.dmg` firmado de macOS a **`0,50 MB`**.
- **Hosts nativos sin frameworks** - 100 % AppKit puro + `Network.framework` HTTP/1.1 en macOS (sin `SwiftUI`, `Combine` ni frameworks externos); Win32/Direct2D puro + Winsock2 HTTP/1.1 y Windows Media Foundation nativo en Windows (sin Electron, WebView, FFmpeg ni DLLs externas). El instalador único de Windows pesa solo **`0,47 MB`**.
- **Diseñado para escritorio y táctil** - Abre ventanas independientes sin bordes en Chromium de escritorio; en móviles y tablets ofrece cursor SVG local por GPU con latencia cero, barra superior curva de ratón, modificadores según SO (`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`) y transferencia de archivos en 3 zonas (**Descargas**, **Escritorio**, **Portapapeles**).
- **Pantallas virtuales y desbloqueo remoto** - Pantallas virtuales Retina HiDPI nativas en Mac headless, controlador VDD open source en 1 clic con verificación SHA-256 en Windows y un diminuto servicio local `SMAppService` LaunchDaemon / Windows Service para pantalla de bloqueo y UAC.

<br />

## CLI y agentes de IA

Tanto macOS como Windows incluyen una CLI `tailremote` con salida en texto plano para personas y agentes de IA (ver [SKILL.md](../../SKILL.md)):

```sh
tailremote start                                           # Inicia el host en silencio e imprime la URL
tailremote status                                          # URL, pantallas, permisos, sesiones y nodos en línea
tailremote display add --width 1920 --height 1080 --hidpi  # Crea una pantalla virtual 2x HiDPI (macOS)
tailremote stop
```

<details>
<summary><b>Compilar desde el código fuente y desarrollo</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Consulta **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)** para notarización de Apple (`macos/release.sh`), benchmarks y pruebas E2E.

</details>

<br />

## Filosofía

Lo próximo: **host para Linux** (Wayland PipeWire + X11, pantalla virtual headless, `uinput`).

TailRemote es un proyecto **open-source con criterio propio** (no abierto a contribuciones externas) mantenido bajo un enfoque clean-room, por lo que no se necesitan ni se aceptan Pull Requests externos ni parches o propuestas de implementación de código (los PR externos se cierran automáticamente). Lo que realmente ayuda es abrir un [Issue](https://github.com/LewisOrton/tailremote/issues) con reportes de errores claros y pasos para reproducirlos, casos de prueba, diagnósticos reales (incluido `tailremote status`) u orientaciones de funciones y diseño.

<br />

## Apoyar

Si TailRemote reemplazó una suscripción de escritorio remoto de pago o te ahorró problemas, puedes apoyar su desarrollo:

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
Licenciado bajo <a href="../../LICENSE">AGPL-3.0</a> · <a href="../../SECURITY.md">Seguridad</a> · <a href="../../THIRD_PARTY_LICENSES.md">Licencias de terceros</a><br />
Creado por <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">Apoyar</a>
</sub>

</div>
