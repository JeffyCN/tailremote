<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**Tailscale 기반의 약 0.5 MB 원격 데스크톱.**

**[웹사이트](https://tailremote.com/ko)** &nbsp;·&nbsp; **[문서](https://tailremote.com/ko/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[후원하기](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<a href="README.ja.md">日本語</a> ·
<b>한국어</b> ·
<a href="README.de.md">Deutsch</a> ·
<a href="README.fr.md">Français</a> ·
<a href="README.es.md">Español</a> ·
<a href="README.pt.md">Português</a>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/hero-light.svg" />
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: 약 0.5 MB 네이티브 호스트에서 P2P WebRTC로 모든 브라우저에 스트리밍" />
</picture>

</div>

<br />

> 최신 브라우저는 이미 WebRTC 위에서 하드웨어 HEVC 디코딩을 지원하고, 기기 간에는 암호화된 WireGuard 터널이 있습니다. 그럼에도 원격 데스크톱 소프트웨어는 여전히 100 MB짜리 Electron 클라이언트, 클라우드 계정, 제3자 릴레이를 요구합니다.
>
> **TailRemote는 그 빈자리를 채우는 약 0.5 MB 네이티브 호스트입니다.** macOS 또는 Windows에 설치하고 PC, iPad, 스마트폰 브라우저에서 링크를 열거나 QR 코드를 스캔하면 최대 120fps P2P로 바로 연결됩니다.

<br />

## 빠른 시작

Agent에게 설치를 맡겨 보세요:

```text
https://tailremote.com/SKILL.md 를 읽고 이 컴퓨터에 TailRemote를 설치해 주세요.
```

또는 기존 방식대로 직접 설치하려면:

| 플랫폼 | 요구 사항 | 직접 다운로드 |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0.50 MB) · [R2 미러](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0.47 MB) · [포터블 .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [R2 미러](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **호스트 설치** - macOS는 **TailRemote.app**을 `/Applications`로 옮긴 뒤 **화면 기록** 및 **손쉬운 사용** 권한을 허용하고, Windows는 단일 설치 파일을 실행합니다([windows/README.md](../../windows/README.md) 참고).
2. **HTTPS Certificates 활성화** - [Tailscale 관리 콘솔](https://login.tailscale.com/admin/dns)에서 HTTPS 인증서를 켜거나, 로컬 LAN, Headscale, NetBird, ZeroTier, 자체 WireGuard용 **LAN / VPN** 모드로 전환하세요.
3. **연결** - 아무 브라우저에서 `https://<your-machine>.ts.net:7443`을 열거나 TailRemote 창의 QR 코드를 스캔하세요. TailRemote 뷰어 앱은 필요 없습니다(Tailscale 모드에서는 기기가 tailnet에 연결되어 있어야 하며 LAN / VPN 모드에서는 바로 열 수 있습니다).

<br />

## 비교

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **브라우저 뷰어 (클라이언트 설치 불필요)** | **지원 (모든 브라우저)** | 웹 (계정 / 클라우드 필요) | 웹 (Pro / 프리뷰) | 미지원 | 미지원 |
| **호스트 설치 크기** | **0.50 MB** macOS / **0.47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **벤더 릴레이·유료 장벽 없음** | **지원** (AGPL-3.0, Tailscale / LAN) | 미지원 (팝업 / 유료) | 자체 호스팅 또는 릴레이 | 계정 / Warp 유료 | **지원** (LAN / VPN) |
| **최대 120fps 하드웨어 HEVC** | **지원** | 미지원 (오피스 FPS) | 일부 지원 | **지원** | **지원** |
| **가상 디스플레이 + 화면 맞춤** | **지원** (네이티브 / 원클릭 VDD) | 제한적 / 유료 | 수동 설정 | 유료 (Warp) | 수동 설정 |
| **원격 잠금 해제 (잠금화면 / UAC)** | **지원** (네이티브 서비스) | **지원** | **지원** | 제한적 | **지원** |
| **에이전트용 CLI + `SKILL.md`** | **지원** | 미지원 | 미지원 | 미지원 | 미지원 |
| **비전문가 대상 즉석 원격 지원** | 미지원 (Tailscale 또는 LAN/VPN 필요) | **지원** | **지원** | 계정 필요 | 미지원 (LAN / VPN) |
| **Linux 호스트** | 예정 | **지원** | **지원** | 클라이언트만 | **지원** |
| **HDR / 4:4:4 / 게임패드 스트리밍** | 미지원 (4:2:0 SDR 데스크톱 중심) | 미지원 | 미지원 | **지원** (4:4:4 유료) | **지원** |

<br />

## 아키텍처 및 내부 구조

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="TailRemote 제로 릴레이 P2P 아키텍처: 별도 클라우드 서버 없이 모든 브라우저가 Tailscale WireGuard 또는 LAN을 통해 macOS·Windows 호스트에 WebRTC DTLS/SRTP로 직접 연결" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="TailRemote 제로 프레임워크 네이티브 스택: ScreenCaptureKit·DXGI 캡처, VideoToolbox·NVENC·AMF·QSV 하드웨어 HEVC 인코딩, 자체 TailRTC로 Electron·Qt 없이 동작" />
</picture>
</div>

<br />

- **자체 순수 C WebRTC 엔진(`TailRTC`)** - 거대한 Google `libwebrtc`를 대체하여 듀얼 스택 IPv6 ICE/STUN, 경량 Mbed TLS 3.6.4 DTLS-SRTP, RFC 7798 HEVC/H.264, NACK/RTX, TWCC/GCC 혼잡 제어, SCTP/DCEP 데이터 채널과 하드웨어 인코딩(`VideoToolbox`, NVENC, AMF, QuickSync) 및 Opus 오디오를 제공합니다. 서명된 macOS `.dmg`는 단 **`0.50 MB`**입니다.
- **제로 프레임워크 네이티브 호스트** - macOS는 100% 순수 AppKit + `Network.framework` HTTP/1.1(`SwiftUI` / `Combine` / 외부 프레임워크 없음), Windows는 순수 Win32/Direct2D + 순수 Winsock2 HTTP/1.1, LUID 매칭 Windows Media Foundation으로 구현했습니다(Electron, WebView, FFmpeg, 외부 DLL 없음). Windows 단일 설치 파일도 **`0.47 MB`**입니다.
- **데스크톱과 터치 모두에 최적화** - Chromium 데스크톱에서는 프레임 없는 독립 앱 창으로 열리며, 모바일·태블릿에서는 제로 레이턴시 GPU 로컬 SVG 커서, 아치형 마우스 상단 독, OS 맞춤 보조키(`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`), 3영역 드래그 앤 드롭 파일 전송(**다운로드**, **바탕화면**, **클립보드**)을 제공합니다.
- **가상 디스플레이 및 원격 잠금 해제** - 헤드리스 Mac에서 네이티브 HiDPI Retina 가상 디스플레이를 생성하고, Windows에서는 SHA-256 검증이 포함된 오픈소스 VDD를 원클릭 설치합니다. 잠금 화면과 UAC 입력은 로컬 전용 초소형 `SMAppService` LaunchDaemon / Windows 서비스로 안전하게 처리합니다.

<br />

## CLI 및 AI Agent 자동화

macOS와 Windows 모두 사람과 AI 에이전트가 바로 읽을 수 있는 일반 텍스트 출력의 `tailremote` CLI를 제공합니다(자세한 내용은 [SKILL.md](../../SKILL.md)):

```sh
tailremote start                                           # 호스트를 조용히 시작하고 URL 출력
tailremote status                                          # URL, 디스플레이, 권한, 세션 및 온라인 피어 조회
tailremote display add --width 1920 --height 1080 --hidpi  # 2x HiDPI 가상 디스플레이 생성 (macOS)
tailremote stop
```

<details>
<summary><b>소스에서 빌드 및 개발</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Apple 공증(`macos/release.sh`), 벤치마크, E2E 테스트 방법은 **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)**를 참고하세요.

</details>

<br />

## 철학 및 로드맵

다음 목표는 **Linux 호스트**(Wayland PipeWire + X11, 헤드리스 가상 디스플레이, `uinput`)입니다.

TailRemote는 클린룸 방식으로 유지되는 **명확한 방향성을 가진 오픈소스(오픈 컨트리뷰션이 아닌) 프로젝트**이므로, 외부 Pull Request와 코드 패치 또는 구현 제안은 필요하지 않으며 받지 않습니다(외부 PR은 자동으로 닫힙니다). 재현 단계가 포함된 명확한 버그 리포트, 테스트 케이스, `tailremote status`를 포함한 실제 환경 진단 정보, 기능 및 설계 방향 제안을 [Issue](https://github.com/LewisOrton/tailremote/issues)로 남겨 주시면 큰 도움이 됩니다.

<br />

## 후원하기

TailRemote가 유료 원격 데스크톱 구독을 대체하거나 도움이 되셨다면 앞으로의 개발을 응원해 주세요:

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
<a href="../../LICENSE">AGPL-3.0</a> 라이선스 · <a href="../../SECURITY.md">보안</a> · <a href="../../THIRD_PARTY_LICENSES.md">서드파티 라이선스</a><br />
Built by <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">후원하기</a>
</sub>

</div>
