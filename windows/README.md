# Windows host

Install via the single-file `TailRemote-windows-x64-setup.exe` installer (or extract the portable `.zip` and run `TailRemote.exe` in the signed-in desktop session). Install Tailscale, connect it to the tailnet and enable HTTPS (or switch to LAN / VPN mode). The native Win32 panel uses the Windows system libraries. The tray menu opens the panel or quits the host. Use the HTTPS address shown in the panel on another tailnet device.

## Command-line build

Use PowerShell, CMake 3.24+, Visual Studio 2022 C++ Build Tools with the target architecture and a recent Windows 10/11 SDK. The IDE is optional. The build script verifies downloaded SDKs and headers and writes intermediate files under LocalAppData/TailRemoteBuild.

```powershell
.\windows\build.ps1 -Architecture x64
```

No MSYS2, MinGW, or FFmpeg toolchain is required - hardware encoding uses native Windows Media Foundation directly with zero third-party DLLs, and media transport uses the in-tree C TailRTC core.

The host advertises hardware H.265 (HEVC Main Level 5.2) alongside H.264 when a low-latency hardware HEVC encoder is verified at startup, and selects the requested or preferred codec at session startup. It samples encoders available on the capture adapter, tests other adapters when the local choices miss the frame deadline, and falls back to H.264 (with software Media Foundation as last resort) when hardware HEVC is unavailable. The browser can receive WASAPI loopback audio via TailOpus (in-tree RFC 6716 CELT encoder). Encoder availability depends on the GPU driver and installed media components. Windows N editions require the appropriate media components. Desktop Duplication provides the main capture path. The optional monitor/window capture fallback uses Windows Graphics Capture interop available from Windows 10 version 1903. In Display, choose a supported physical resolution or match the viewer's pixel dimensions. Windows keeps the current DPI scaling. Restore returns to the original mode, and closing the last viewer restores temporary changes after a three-second grace period. Virtual displays are supported via 1-click guided installation of the open-source Windows Virtual Display Driver (with Cloudflare R2 mirror and SHA-256 verification).

## Browser regression tests

Pass -Tests when building. From the Release directory start tailremote-fixture.exe for an isolated window capture test, then run the command below from the source checkout. The fixture accepts input only for its own test window. For audio, start tailremote-synthetic.exe separately and add --audio to the command. Both fixtures use the same loopback port and exit after 90 seconds. Set CHROME to the path of a local Chrome installation.

```powershell
node tests/e2e/viewer.mjs http://127.0.0.1:17582/display/fixture --fixture --expect-h264
```

Run tailremote-probe.exe locally to exercise capture and H.264 encoding on the attached displays.

The native panel regression runs against a temporary loopback fixture. Close the host first so the fixture can bind the local API port. Run `tests/e2e/windows-panel.py` with Python and the path to `TailRemote.exe` in an interactive Windows session.
