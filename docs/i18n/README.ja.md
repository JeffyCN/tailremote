<div align="center">

<br />

<img src="../assets/logo.png" width="88" height="88" alt="TailRemote" />

# TailRemote

**Tailscale で構築された、約 0.5 MB のリモートデスクトップ。**

**[ウェブサイト](https://tailremote.com/ja)** &nbsp;·&nbsp; **[ドキュメント](https://tailremote.com/ja/docs)** &nbsp;·&nbsp; **[SKILL.md](../../SKILL.md)** &nbsp;·&nbsp; **[サポート](https://buymeacoffee.com/lewisorton)**

<sub>
<a href="../../README.md">English</a> ·
<a href="README.zh-CN.md">简体中文</a> ·
<a href="README.zh-TW.md">繁體中文</a> ·
<b>日本語</b> ·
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
  <img src="../assets/hero-dark.svg" width="900" alt="TailRemote: 約 0.5 MB のネイティブホストから P2P WebRTC で任意のブラウザへ配信" />
</picture>

</div>

<br />

> 現代のブラウザはすでに WebRTC 上でハードウェア HEVC デコードに対応し、端末間には暗号化された WireGuard トンネルがあります。それでも従来のリモートデスクトップは、100 MB の Electron クライアントやクラウドアカウント、第三者リレーを要求します。
>
> **TailRemote は、そこに欠けていた約 0.5 MB のネイティブホストです。** macOS または Windows に導入し、PC・iPad・スマートフォンのブラウザでリンクを開くか QR コードを読み取るだけで、最大 120fps の P2P 接続が始まります。

<br />

## クイックスタート

Agent にインストールを任せる：

```text
https://tailremote.com/SKILL.md を読んで、このマシンに TailRemote をインストールしてください。
```

従来の手順で手動インストールする場合：

| プラットフォーム | 要件 | 直接ダウンロード |
| :--- | :--- | :--- |
| **macOS** | macOS 13.0+ (Apple Silicon) | [TailRemote-arm64.dmg](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-arm64.dmg) (0.50 MB) · [R2 ミラー](https://dl.tailremote.com/releases/latest/TailRemote-arm64.dmg) |
| **Windows** | Windows 10 / 11 (x64) | [TailRemote-windows-x64-setup.exe](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64-setup.exe) (0.47 MB) · [ポータブル .zip](https://github.com/LewisOrton/tailremote/releases/latest/download/TailRemote-windows-x64.zip) · [R2 ミラー](https://dl.tailremote.com/releases/latest/TailRemote-windows-x64-setup.exe) |

1. **ホストを導入** - macOS では **TailRemote.app** を `/Applications` にドラッグして**画面収録**と**アクセシビリティ**を許可します。Windows では単一ファイルインストーラを実行します（詳細は [windows/README.md](../../windows/README.md)）。
2. **HTTPS Certificates を有効化** - [Tailscale 管理コンソール](https://login.tailscale.com/admin/dns) で HTTPS 証明書を有効にするか、TailRemote を **LAN / VPN** モードへ切り替えます（ローカル LAN、Headscale、NetBird、ZeroTier、カスタム WireGuard 対応）。
3. **接続** - 任意のブラウザで `https://<your-machine>.ts.net:7443` を開くか、TailRemote ウィンドウの QR コードを読み取ります。TailRemote ビューアアプリは不要です（Tailscale モードでは閲覧端末が tailnet に接続済みである必要があり、LAN / VPN モードではそのまま開けます）。

<br />

## 比較

| | **TailRemote** | TeamViewer / AnyDesk | RustDesk | Parsec | Moonlight + Sunshine |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **ブラウザ操作（クライアント不要）** | **対応（任意ブラウザ）** | Web（アカウント / クラウド必須） | Web（Pro / プレビュー） | 非対応 | 非対応 |
| **ホスト容量** | **0.50 MB** macOS / **0.47 MB** Win | ~100-200 MB+ | ~20-40 MB | ~25-70 MB | ~40-100+ MB |
| **ベンダー中継・課金壁なし** | **対応**（AGPL-3.0 / Tailscale・LAN） | 非対応（商用制限・有料） | 自前構築または中継 | アカウント / Warp 有料 | **対応**（LAN / VPN） |
| **最大 120fps ハードウェア HEVC** | **対応** | 非対応（オフィス向け） | 一部対応 | **対応** | **対応** |
| **仮想ディスプレイ + 解像度一致** | **対応**（ネイティブ / 1クリック VDD） | 制限あり / 有料 | 手動設定 | 有料（Warp） | 手動設定 |
| **ロック画面 / UAC リモート解除** | **対応**（ネイティブサービス） | **対応** | **対応** | 制限あり | **対応** |
| **Agent 対応 CLI + `SKILL.md`** | **対応** | 非対応 | 非対応 | 非対応 | 非対応 |
| **非技術者向けアドホック支援** | 非対応（Tailscale または LAN/VPN 必須） | **対応** | **対応** | アカウント必須 | 非対応（LAN / VPN） |
| **Linux ホスト** | 予定 | **対応** | **対応** | クライアントのみ | **対応** |
| **HDR / 4:4:4 / ゲームパッド** | 非対応（4:2:0 SDR デスクトップ向け） | 非対応 | 非対応 | **対応**（4:4:4 有料） | **対応** |

<br />

## 技術アーキテクチャ

<div align="center">
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/arch-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/arch-light.svg" />
  <img src="../assets/arch-dark.svg" width="900" alt="TailRemote ゼロリレー P2P アーキテクチャ：任意のブラウザから Tailscale WireGuard または LAN 経由で macOS / Windows ホストへ WebRTC DTLS/SRTP で直接接続" />
</picture>
<br /><br />
<picture>
  <source media="(prefers-color-scheme: dark)" srcset="../assets/stack-dark.svg" />
  <source media="(prefers-color-scheme: light)" srcset="../assets/stack-light.svg" />
  <img src="../assets/stack-dark.svg" width="900" alt="TailRemote ゼロフレームワーク・ネイティブ構成：ScreenCaptureKit / DXGI キャプチャ、VideoToolbox / NVENC / AMF / QSV ハードウェア HEVC、独自 TailRTC を採用（Electron / Qt 不使用）" />
</picture>
</div>

<br />

- **独自の純 C WebRTC エンジン（`TailRTC`）** - 巨大な Google `libwebrtc` を置き換え、デュアルスタック IPv6 ICE/STUN、最小構成の Mbed TLS 3.6.4 DTLS-SRTP、RFC 7798 HEVC/H.264、NACK/RTX、TWCC/GCC 輻輳制御、SCTP/DCEP データチャネル、ハードウェアエンコード（`VideoToolbox`、NVENC、AMF、QuickSync）および Opus 音声を搭載。署名済み macOS `.dmg` はわずか **`0.50 MB`** です。
- **フレームワーク非依存のネイティブホスト** - macOS は 100% 純 AppKit + `Network.framework` HTTP/1.1（`SwiftUI` / `Combine` / 外部フレームワーク不使用）、Windows は純 Win32/Direct2D + 純 Winsock2 HTTP/1.1、LUID 一致の Windows Media Foundation で構成（Electron、WebView、FFmpeg、外部 DLL なし）。Windows 単一インストーラも **`0.47 MB`** です。
- **デスクトップとタッチの両方に最適化** - Chromium デスクトップではフレームレスな独立アプリウィンドウで開き、スマートフォン・タブレットではゼロ遅延 GPU ローカル SVG カーソル、アーチ型マウストップドック、OS 連動修飾キー（`⌘ ⌃ ⌥ ⇧` / `Ctrl Win Alt`）、3 ゾーンのドラッグ＆ドロップ転送（**ダウンロード**、**デスクトップ**、**クリップボード**）を提供します。
- **仮想ディスプレイとリモートロック解除** - ヘッドレス Mac でネイティブ HiDPI Retina 仮想ディスプレイを生成し、Windows では SHA-256 検証付きでオープンソース VDD を 1 クリック導入。ロック画面・UAC 入力はローカル専用の極小 `SMAppService` LaunchDaemon / Windows サービスで安全に処理します。

<br />

## CLI と AI Agent 自動化

macOS・Windows ともに人間にも AI エージェントにも読みやすいプレーンテキスト出力の `tailremote` CLI を同梱しています（詳細は [SKILL.md](../../SKILL.md)）：

```sh
tailremote start                                           # ホストをサイレント起動して URL を表示
tailremote status                                          # URL・ディスプレイ・権限・セッション・ピア一覧を表示
tailremote display add --width 1920 --height 1080 --hidpi  # 2x HiDPI 仮想ディスプレイを作成 (macOS)
tailremote stop
```

<details>
<summary><b>ソースからのビルドと開発</b></summary>

<br />

```sh
# macOS (Swift 5.10+ / Xcode Command Line Tools)
./macos/install.sh
open ~/Applications/TailRemote.app

# Windows (CMake 3.24+ / Visual Studio 2022 Build Tools)
.\windows\build.ps1 -Architecture x64
```

Apple 公証（`macos/release.sh`）、ベンチマーク、E2E テスト手順は **[docs/DEVELOPMENT.md](../DEVELOPMENT.md)** を参照してください。

</details>

<br />

## 設計思想とロードマップ

次は **Linux ホスト**（Wayland PipeWire + X11、ヘッドレス仮想ディスプレイ、`uinput`）を予定しています。

TailRemote はクリーンルーム方式で開発している **opinionated なオープンソース（オープンコントリビューションではない）プロジェクト**のため、外部からの Pull Request やコードパッチ・実装案は不要かつ受け付けていません（外部 PR は自動でクローズされます）。再現手順付きの明確なバグ報告、テストケース、`tailremote status` を含む実環境での診断情報、機能や設計の方向性に関する提案を [Issue](https://github.com/LewisOrton/tailremote/issues) でお寄せいただけると大きな助けになります。

<br />

## サポート

TailRemote が有料リモートデスクトップの代わりになったり日々の作業に役立ったら、今後の開発を応援していただけると嬉しいです：

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-Support%20TailRemote-FFDD00?style=for-the-badge&logo=buy-me-a-coffee&logoColor=000000)](https://buymeacoffee.com/lewisorton)

---

<div align="center">

<sub>
<a href="../../LICENSE">AGPL-3.0</a> ライセンス · <a href="../../SECURITY.md">セキュリティ</a> · <a href="../../THIRD_PARTY_LICENSES.md">サードパーティライセンス</a><br />
Built by <a href="https://x.com/mumblinglewis">@mumblinglewis</a> · <a href="https://buymeacoffee.com/lewisorton">サポート</a>
</sub>

</div>
