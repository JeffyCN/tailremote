<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**Um acesso remoto de 0,5 MB construído sobre Tailscale.**

**[Site](https://tailremote.com/pt)** &nbsp;·&nbsp; **[Docs](https://tailremote.com/pt/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[Apoiar](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<a href="README.ja.md">日本語</a> ·
<a href="README.ko.md">한국어</a> ·
<a href="README.de.md">Deutsch</a> ·
<a href="README.fr.md">Français</a> ·
<a href="README.es.md">Español</a> ·
<b>Português</b>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/hero-light.svg" />
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: host nativo de 0,5 MB transmitindo via WebRTC P2P para qualquer navegador" />
</picture>

</div>

<br />

> Todo navegador moderno já decodifica HEVC por hardware sobre WebRTC. Seus dispositivos já compartilham um túnel criptografado do WireGuard. Ainda assim, softwares de acesso remoto continuam exigindo clientes Electron de 100 MB, contas na nuvem e servidores de relay de terceiros.
>
> **TailRemote é o host nativo de 0,5 MB que faltava.** Instale no macOS ou Windows, abra um link ou escaneie o QR code em qualquer computador, iPad ou celular, e sua tela está ali - até 120fps, ponto a ponto.

<br />

## Início rápido

Peça ao seu agente para instalar:

```text
Leia https://tailremote.com/SKILL.md e instale o TailRemote nesta máquina.
```

Ou, se preferir o modo tradicional:

| Plataforma | Requisitos | Download direto |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0,50 MB) · [Espelho R2](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0,47 MB) · [Portátil .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [Espelho R2](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **Instale o host** na máquina que deseja controlar - no macOS, arraste **TailRemote.app** para `/Applications` e conceda **Gravação de Tela** e **Acessibilidade**; no Windows, execute o instalador de arquivo único (veja [windows/README.md](../../windows/README.md)).
2. **Ative HTTPS Certificates** no seu [Console Tailscale](https://login.tailscale.com/admin/dns) - ou alterne o TailRemote para o modo **LAN / VPN** para redes locais, Headscale, NetBird, ZeroTier ou WireGuard próprio.
3. **Conecte-se** abrindo `https://<your-machine>.ts.net:7443` em qualquer navegador ou escaneando o QR code no TailRemote - sem instalar visualizador TailRemote (no modo Tailscale, o dispositivo precisa estar na tailnet; no modo LAN / VPN, abra diretamente).

<br />

## Comparação

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Visualizador no navegador (sem app)** | **Sim (qualquer navegador)** | Web (conta / nuvem) | Web (Pro / prévia) | Não | Não |
| **Tamanho do pacote host** | **0,50 MB** macOS / **0,47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **Sem relay nem paywall** | **Sim** (AGPL-3.0, Tailscale / LAN) | Não (pago / popups) | Auto-hospedado ou relay | Conta / Warp pago | **Sim** (LAN / VPN) |
| **HEVC por hardware até 120fps** | **Sim** | Não (FPS de escritório) | Parcial | **Sim** | **Sim** |
| **Tela virtual + ajuste de resolução** | **Sim** (nativo / VDD 1 clique) | Limitado / pago | Manual | Pago (Warp) | Manual |
| **Desbloqueio remoto (bloqueio / UAC)** | **Sim** (serviço nativo) | **Sim** | **Sim** | Limitado | **Sim** |
| **CLI para agentes + `SKILL.md`** | **Sim** | Não | Não | Não | Não |
| **Suporte ad-hoc para usuários leigos** | Não (requer Tailscale ou LAN/VPN) | **Sim** | **Sim** | Requer conta | Não (LAN / VPN) |
| **Host Linux** | Planejado | **Sim** | **Sim** | Apenas cliente | **Sim** |
| **HDR / 4:4:4 / controle de jogos** | Não (foco desktop 4:2:0 SDR) | Não | Não | **Sim** (4:4:4 pago) | **Sim** |

<br />

## Por baixo dos panos

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="Arquitetura P2P sem relay do TailRemote: qualquer navegador conecta-se diretamente ao host macOS ou Windows via WebRTC DTLS/SRTP sobre Tailscale WireGuard ou LAN sem servidor na nuvem" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="Pilha nativa sem frameworks do TailRemote: captura via ScreenCaptureKit e DXGI, codificação HEVC por hardware com VideoToolbox e NVENC/AMF/QSV e TailRTC próprio sem Electron ou Qt" />
</picture>
</div>

<br />

- **Motor WebRTC próprio em C puro (`TailRTC`)** - Substitui o pesado `libwebrtc` do Google por uma pilha C sob medida: ICE/STUN IPv6 dual-stack, Mbed TLS 3.6.4 mínimo DTLS-SRTP, HEVC/H.264 RFC 7798, NACK/RTX, controle de congestionamento TWCC/GCC, canais SCTP/DCEP, codificação por hardware (`VideoToolbox`, NVENC, AMF, QuickSync) e áudio Opus. Reduz o `.dmg` assinado do macOS para **`0,50 MB`**.
- **Hosts nativos sem frameworks** - 100% AppKit puro + `Network.framework` HTTP/1.1 no macOS (sem `SwiftUI`, `Combine` nem frameworks de terceiros); Win32/Direct2D puro + Winsock2 HTTP/1.1 e Windows Media Foundation nativo no Windows (sem Electron, WebView, FFmpeg nem DLLs externas). O instalador único do Windows tem apenas **`0,47 MB`**.
- **Feito para desktop e toque** - Abre janelas independentes sem bordas no Chromium desktop; em celulares e tablets oferece cursor SVG local via GPU sem latência, dock superior arqueado de mouse, modificadores por sistema (`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`) e arrastar e soltar em 3 zonas (**Downloads**, **Área de Trabalho**, **Área de Transferência**).
- **Telas virtuais e desbloqueio remoto** - Telas virtuais Retina HiDPI nativas em Macs headless, driver VDD open source em 1 clique com verificação SHA-256 no Windows e um serviço local minúsculo `SMAppService` LaunchDaemon / Windows Service para tela de bloqueio e UAC.

<br />

## CLI e agentes de IA

Tanto o macOS quanto o Windows incluem a CLI `tailremote` com saída em texto simples para pessoas e agentes de IA (veja [SKILL.md](../../SKILL.md)):

```sh
tailremote start                                           # Inicia o host em silêncio e imprime a URL
tailremote status                                          # URL, telas, permissões, sessões e pares online
tailremote display add --width 1920 --height 1080 --hidpi  # Cria tela virtual 2x HiDPI (macOS)
tailremote stop
```

<details>
<summary><b>Compilar do código-fonte e desenvolvimento</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Veja **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)** para notarização Apple (`macos/release.sh`), benchmarks e testes E2E.

</details>

<br />

## Filosofia

Próximo passo: **host Linux** (Wayland PipeWire + X11, tela virtual headless, `uinput`).

TailRemote é um projeto **open-source opinativo** (não aberto a contribuições externas) mantido em modelo clean-room, portanto Pull Requests externos e sugestões de patches ou implementações de código não são necessários nem aceitos (PRs externos são fechados automaticamente). O que realmente ajuda é abrir uma [Issue](https://github.com/LewisOrton/tailremote/issues) com relatos claros de bugs e passos para reprodução, casos de teste, diagnósticos reais (incluindo `tailremote status`) ou direcionamentos de recursos e design.

<br />

## Apoiar

Se o TailRemote substituiu uma assinatura paga de acesso remoto ou facilitou seu dia, considere apoiar o desenvolvimento contínuo:

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
Licenciado sob <a href="../../LICENSE">AGPL-3.0</a> · <a href="../../SECURITY.md">Segurança</a> · <a href="../../THIRD_PARTY_LICENSES.md">Licenças de terceiros</a><br />
Criado por <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">Apoiar</a>
</sub>

</div>
