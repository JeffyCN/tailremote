<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**基于 Tailscale 的约 0.5 MB 远程桌面。**

**[官方网站](https://tailremote.com/zh)** &nbsp;·&nbsp; **[文档](https://tailremote.com/zh/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[赞助支持](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<b>简体中文</b> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<a href="README.ja.md">日本語</a> ·
<a href="README.ko.md">한국어</a> ·
<a href="README.de.md">Deutsch</a> ·
<a href="README.fr.md">Français</a> ·
<a href="README.es.md">Español</a> ·
<a href="README.pt.md">Português</a>
</sub>

<br /><br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/hero-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/hero-light.svg" />
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: 约 0.5 MB 原生宿主端通过 P2P WebRTC 直连任意浏览器" />
</picture>

</div>

<br />

> 现代浏览器早已原生支持 WebRTC 硬件 HEVC 解码，你的设备之间也早已有了加密的 WireGuard 隧道。但远程桌面软件依然要求你安装上百 MB 的 Electron 客户端、注册云端账号、经过第三方中转服务器。
>
> **TailRemote 就是那块缺失的约 0.5 MB 原生宿主端。** 在 macOS 或 Windows 上安装后，用任意电脑、iPad 或手机浏览器打开链接或扫码即可直连 - 最高 120fps，端到端 P2P。

<br />

## 快速开始

让你的 Agent 自动安装：

```text
请阅读 https://tailremote.com/SKILL.zh.md 并在这台电脑上安装 TailRemote。
```

或者，如果你更习惯传统方式：

| 平台 | 系统要求 | 直接下载 |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0.50 MB) · [R2 镜像](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0.47 MB) · [便携版 .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [R2 镜像](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **安装宿主端** - macOS 将 **TailRemote.app** 拖入 `/Applications` 并授予**屏幕录制**与**辅助功能**权限；Windows 运行单文件安装程序（详见 [windows/README.md](../../windows/README.md)）。
2. **开启 HTTPS Certificates** - 在 [Tailscale 控制台](https://login.tailscale.com/admin/dns) 开启 HTTPS 证书；或切换为**局域网 / VPN** 模式，兼容本地局域网、Headscale、NetBird、ZeroTier 或自建 WireGuard。
3. **打开即连** - 在任意浏览器访问 `https://<你的主机名>.ts.net:7443`，或直接扫描 TailRemote 窗口中的二维码；无需安装 TailRemote 观看端（Tailscale 模式需观看设备已接入 tailnet，局域网 / VPN 模式直接打开）。

<br />

## 对比

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **免装观看端（浏览器远控）** | **支持（任意浏览器）** | 网页端（需账号 / 云端） | 网页端（Pro / 预览） | 不支持 | 不支持 |
| **宿主端安装包体积** | **0.50 MB** macOS / **0.47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **无厂商中转、无付费墙** | **支持**（AGPL-3.0，Tailscale / 局域网） | 不支持（弹窗 / 付费） | 自建或公共中转 | 需账号 / Warp 付费 | **支持**（局域网 / VPN） |
| **最高 120fps 硬件 HEVC** | **支持** | 不支持（偏办公帧率） | 部分支持 | **支持** | **支持** |
| **虚拟显示器 + 匹配分辨率** | **支持**（原生 / 一键 VDD） | 受限 / 付费 | 需手动配置 | 付费（Warp） | 需手动配置 |
| **远程解锁（锁屏 / UAC）** | **支持**（原生守护服务） | **支持** | **支持** | 受限 | **支持** |
| **Agent 友好 CLI + `SKILL.md`** | **支持** | 不支持 | 不支持 | 不支持 | 不支持 |
| **零门槛协助非技术用户** | 不支持（需 Tailscale 或局域网/VPN） | **支持** | **支持** | 需账号 | 不支持（局域网 / VPN） |
| **Linux 宿主端** | 计划中 | **支持** | **支持** | 仅客户端 | **支持** |
| **HDR / 4:4:4 / 手柄串流** | 不支持（专注 4:2:0 SDR 桌面） | 不支持 | 不支持 | **支持**（4:4:4 付费） | **支持** |

<br />

## 技术架构

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="TailRemote 零中转 P2P 架构：任意浏览器通过 Tailscale WireGuard 或局域网以 WebRTC DTLS/SRTP 直连 macOS 与 Windows 宿主端，无需云端中转服务器" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="TailRemote 无框架原生软件架构：采用 ScreenCaptureKit 与 DXGI 抓屏、VideoToolbox 与 NVENC/AMF/QSV 硬件 HEVC 编码及自研 TailRTC，不依赖 Electron 或 Qt" />
</picture>
</div>

<br />

- **自研纯 C WebRTC 引擎（`TailRTC`）** - 彻底替代庞大的 Google `libwebrtc`，内置双栈 IPv6 ICE/STUN、精简 Mbed TLS 3.6.4 DTLS-SRTP、RFC 7798 HEVC/H.264、NACK/RTX、TWCC/GCC 拥塞控制、SCTP/DCEP 数据通道，配合硬件编码（`VideoToolbox`、NVENC、AMF、QuickSync）与 Opus 音频，将签名后的 macOS `.dmg` 压到 **`0.50 MB`**。
- **零框架原生宿主端** - macOS 采用 100% 纯 AppKit + 原生 `Network.framework` HTTP/1.1（零 `SwiftUI`、零 `Combine`、零第三方动态库）；Windows 采用纯 Win32/Direct2D + 纯 Winsock2 HTTP/1.1 与 LUID 匹配的原生 Windows Media Foundation（零 Electron、零 WebView、零 FFmpeg、零第三方 DLL），Windows 单文件安装器仅 **`0.47 MB`**。
- **为桌面与触控而生** - Chromium 桌面端自动以无边框独立应用窗口打开；手机与平板端渲染零延迟 GPU 本地 SVG 光标、拱形鼠顶栏、随系统自适应的修饰键（`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`）与三区拖拽文件传输（**下载**、**桌面**、**剪贴板**）。
- **虚拟显示器与远程解锁** - 无头 Mac 原生创建 HiDPI Retina 虚拟屏，Windows 一键安装开源虚拟显示器驱动（带 SHA-256 校验），并通过极简仅本地监听的 `SMAppService` LaunchDaemon / Windows Service 支持锁屏与 UAC 远程输入。

<br />

## CLI 与 AI Agent 自动化

macOS 和 Windows 均内置纯文本输出的 `tailremote` CLI，方便人与 AI Agent 直接读取（完整 Agent 指引见 [SKILL.md](../../SKILL.md)）：

```sh
tailremote start                                           # 静默启动宿主端并输出访问链接
tailremote status                                          # 查询链接、显示器、权限、会话与在线节点
tailremote display add --width 1920 --height 1080 --hidpi  # 创建 2x HiDPI 虚拟显示器 (macOS)
tailremote stop
```

<details>
<summary><b>从源码构建与开发</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Apple 公证（`macos/release.sh`）、基准测试与端到端测试指南见 **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)**。

</details>

<br />

## 理念与路线

下一步将推出 **Linux 宿主端**（Wayland PipeWire + X11、无头虚拟显示器、`uinput`）。

TailRemote 是一个**有主见的开源（非开放贡献）项目**，代码库采用洁净室方式维护，因此不需要也不接受外部 Pull Request 以及代码补丁或实现建议（外部 PR 会自动关闭）。真正有帮助的参与方式是提交 [Issue](https://github.com/LewisOrton/tailremote/issues)，提供清晰的 Bug 报告与复现步骤、测试用例、真实环境诊断信息（如 `tailremote status`）或功能与设计方向建议。

<br />

## 赞助支持

如果 TailRemote 帮你省下了远控会员费或解决了痛点，欢迎请作者喝杯咖啡，支持后续开发：

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
基于 <a href="../../LICENSE">AGPL-3.0</a> 协议开源 · <a href="../../SECURITY.md">安全策略</a> · <a href="../../THIRD_PARTY_LICENSES.md">第三方许可</a><br />
由 <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">赞助支持</a> 构建
</sub>

</div>
