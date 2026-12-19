<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**基於 Tailscale 的約 0.5 MB 遠端桌面。**

**[官方網站](https://tailremote.com/zh-tw)** &nbsp;·&nbsp; **[文件](https://tailremote.com/zh-tw/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[贊助支持](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<b>繁體中文</b> ·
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
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: 約 0.5 MB 原生主機端透過 P2P WebRTC 直連任意瀏覽器" />
</picture>

</div>

<br />

> 現代瀏覽器早已原生支援 WebRTC 硬體 HEVC 解碼，你的裝置之間也早有加密的 WireGuard 通道。但遠端桌面軟體仍然要求安裝上百 MB 的 Electron 客戶端、註冊雲端帳號與第三方中繼伺服器。
>
> **TailRemote 就是那塊缺失的約 0.5 MB 原生主機端。** 在 macOS 或 Windows 上安裝後，用任意電腦、iPad 或手機瀏覽器開啟連結或掃描 QR Code 即可直連 - 最高 120fps，點對點 P2P。

<br />

## 快速開始

請你的 Agent 自動安裝：

```text
請閱讀 https://tailremote.com/SKILL.md 並在這台電腦上安裝 TailRemote。
```

或者，如果你更習慣傳統方式：

| 平台 | 系統需求 | 直接下載 |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0.50 MB) · [R2 鏡像](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0.47 MB) · [可攜版 .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [R2 鏡像](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **安裝主機端** - macOS 將 **TailRemote.app** 拖入 `/Applications` 並授予**螢幕錄製**與**輔助使用**權限；Windows 執行單檔安裝程式（詳見 [windows/README.md](../../windows/README.md)）。
2. **啟用 HTTPS Certificates** - 在 [Tailscale 管理主控台](https://login.tailscale.com/admin/dns) 啟用 HTTPS 憑證；或切換為**區域網路 / VPN** 模式，相容本機區網、Headscale、NetBird、ZeroTier 或自建 WireGuard。
3. **開啟即連** - 在任意瀏覽器開啟 `https://<你的主機名稱>.ts.net:7443`，或掃描 TailRemote 視窗中的 QR Code；無需安裝 TailRemote 檢視端（Tailscale 模式需裝置已接入 tailnet，區域網路 / VPN 模式可直接開啟）。

<br />

## 比較

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **免裝觀看端（瀏覽器遠控）** | **支援（任意瀏覽器）** | 網頁版（需帳號 / 雲端） | 網頁版（Pro / 預覽） | 不支援 | 不支援 |
| **主機端安裝包體積** | **0.50 MB** macOS / **0.47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **無廠商中轉、無付費牆** | **支援**（AGPL-3.0，Tailscale / 區網） | 不支援（彈窗 / 付費） | 自建或公共中轉 | 需帳號 / Warp 付費 | **支援**（區網 / VPN） |
| **最高 120fps 硬體 HEVC** | **支援** | 不支援（偏辦公幀率） | 部分支援 | **支援** | **支援** |
| **虛擬顯示器 + 匹配解析度** | **支援**（原生 / 一鍵 VDD） | 受限 / 付費 | 需手動設定 | 付費（Warp） | 需手動設定 |
| **遠端解鎖（鎖定畫面 / UAC）** | **支援**（原生常駐服務） | **支援** | **支援** | 受限 | **支援** |
| **Agent 友善 CLI + `SKILL.md`** | **支援** | 不支援 | 不支援 | 不支援 | 不支援 |
| **零門檻協助非技術用戶** | 不支援（需 Tailscale 或區網/VPN） | **支援** | **支援** | 需帳號 | 不支援（區網 / VPN） |
| **Linux 主機端** | 規劃中 | **支援** | **支援** | 僅用戶端 | **支援** |
| **HDR / 4:4:4 / 手把串流** | 不支援（專注 4:2:0 SDR 桌面） | 不支援 | 不支援 | **支援**（4:4:4 付費） | **支援** |

<br />

## 技術架構

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="TailRemote 零中繼 P2P 架構：任意瀏覽器透過 Tailscale WireGuard 或區域網路以 WebRTC DTLS/SRTP 直連 macOS 與 Windows 主機端，無須雲端中繼伺服器" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="TailRemote 無框架原生軟體架構：採用 ScreenCaptureKit 與 DXGI 擷取畫面、VideoToolbox 與 NVENC/AMF/QSV 硬體 HEVC 編碼及自研 TailRTC，不依賴 Electron 或 Qt" />
</picture>
</div>

<br />

- **自研純 C WebRTC 引擎（`TailRTC`）** - 徹底取代龐大的 Google `libwebrtc`，內建雙堆疊 IPv6 ICE/STUN、精簡 Mbed TLS 3.6.4 DTLS-SRTP、RFC 7798 HEVC/H.264、NACK/RTX、TWCC/GCC 壅塞控制、SCTP/DCEP 資料通道，搭配硬體編碼（`VideoToolbox`、NVENC、AMF、QuickSync）與 Opus 音訊，將簽章後的 macOS `.dmg` 壓縮至 **`0.50 MB`**。
- **零框架原生主機端** - macOS 採用 100% 純 AppKit + 原生 `Network.framework` HTTP/1.1（零 `SwiftUI`、零 `Combine`、零第三方框架）；Windows 採用純 Win32/Direct2D + 純 Winsock2 HTTP/1.1 與 LUID 對應的原生 Windows Media Foundation（零 Electron、零 WebView、零 FFmpeg、零第三方 DLL），Windows 單檔安裝程式僅 **`0.47 MB`**。
- **專為桌面與觸控打造** - Chromium 桌面端自動以無邊框獨立應用程式視窗開啟；手機與平板端提供零延遲 GPU 本地 SVG 游標、拱形滑鼠頂欄、隨系統切換的修飾鍵（`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`）與三區拖曳檔案傳輸（**下載**、**桌面**、**剪貼簿**）。
- **虛擬顯示器與遠端解鎖** - 無螢幕 Mac 原生建立 HiDPI Retina 虛擬顯示器，Windows 一鍵安裝開源虛擬顯示器驅動（含 SHA-256 驗證），並透過極簡僅限本機的 `SMAppService` LaunchDaemon / Windows Service 支援鎖定畫面與 UAC 輸入。

<br />

## CLI 與 AI Agent 自動化

macOS 與 Windows 均內建純文字輸出的 `tailremote` CLI，方便人與 AI Agent 直接讀取（完整 Agent 說明見 [SKILL.md](../../SKILL.md)）：

```sh
tailremote start                                           # 背景啟動主機端並輸出網址
tailremote status                                          # 查詢網址、顯示器、權限、連線與線上節點
tailremote display add --width 1920 --height 1080 --hidpi  # 建立 2x HiDPI 虛擬顯示器 (macOS)
tailremote stop
```

<details>
<summary><b>從原始碼建置與開發</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Apple 公證（`macos/release.sh`）、基準測試與端對端測試指南請參閱 **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)**。

</details>

<br />

## 理念與路線

下一步將推出 **Linux 主機端**（Wayland PipeWire + X11、無頭虛擬顯示器、`uinput`）。

TailRemote 是一個**有主見的開源（非開放貢獻）專案**，程式碼以潔淨室方式維護，因此不需要也不接受外部 Pull Request 與程式碼修補或實作建議（外部 PR 會自動關閉）。真正有幫助的參與方式是建立 [Issue](https://github.com/LewisOrton/tailremote/issues)，提供清楚的 Bug 回報與重現步驟、測試案例、實際環境診斷資訊（如 `tailremote status`）或功能與設計方向建議。

<br />

## 贊助支持

如果 TailRemote 幫你省下了遠控訂閱費或解決了痛點，歡迎請作者喝杯咖啡，支持後續開發：

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
依 <a href="../../LICENSE">AGPL-3.0</a> 授權開源 · <a href="../../SECURITY.md">安全性</a> · <a href="../../THIRD_PARTY_LICENSES.md">第三方授權</a><br />
由 <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">贊助支持</a> 打造
</sub>

</div>
