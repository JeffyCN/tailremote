#!/usr/bin/env python3
"""Cross-platform pre-release E2E smoke gate for TailRemote.

Verifies release-blocking invariants against a running TailRemote host
using Headless Chrome over CDP (zero third-party Python dependencies):

  1. Page & Assets  - 0 JS console.error / pageerror and 0 HTTP >= 400 responses
  2. Video WebRTC   - inbound-rtp video framesDecoded >= 15 and
                      frameWidth >= min(1280, expected_pixel_width)
  3. Audio 440Hz    - inbound-rtp audio delta packets >= 20, bytes >= 1000,
                      energy > 0.001 (or audioLevel > 0.01), and Web Audio
                      AnalyserNode FFT peak within 440 Hz +/- 35 Hz
  4. Binary Input   - DataChannel opens and sends a 10-byte 0x01 mouse-move frame
                      cleanly without DataChannel error or session drop
  5. CLI 0-JSON     - `tailremote status` exits 0 with human-readable output
                      (local host or `--cli <path>`)

Usage:
  python3 tests/e2e/release_smoke.py --url http://127.0.0.1:17581
  python3 tests/e2e/release_smoke.py --url https://<host>.ts.net:7443 --skip-audio-tone
  python3 tests/e2e/release_smoke.py --url https://<host>.ts.net:7443 --tone-cmd "ssh host ..."
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import math
import os
import platform
import queue
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request
import wave
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable


# ---------------------------------------------------------------------------
# Minimal RFC 6455 WebSocket + Chrome DevTools Protocol (CDP) client (stdlib)
# ---------------------------------------------------------------------------

class WebSocketError(RuntimeError):
    pass


class SimpleWebSocket:
    """Minimal blocking RFC 6455 client over a plain TCP socket (127.0.0.1 CDP)."""

    def __init__(self, url: str, timeout: float = 15.0) -> None:
        parsed = urllib.parse.urlparse(url)
        if parsed.scheme != "ws":
            raise WebSocketError(f"Unsupported WebSocket scheme: {parsed.scheme}")
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or 80
        path = parsed.path or "/"
        if parsed.query:
            path += "?" + parsed.query

        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.settimeout(None)
        self._send_lock = threading.Lock()
        self._closed = False
        self._buf = bytearray()

        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n"
            f"\r\n"
        ).encode("ascii")
        self._sock.sendall(req)

        # Read HTTP upgrade response headers
        while b"\r\n\r\n" not in self._buf:
            chunk = self._sock.recv(4096)
            if not chunk:
                raise WebSocketError("Connection closed during WebSocket handshake")
            self._buf.extend(chunk)

        header_end = self._buf.index(b"\r\n\r\n")
        header_bytes = bytes(self._buf[:header_end])
        del self._buf[: header_end + 4]

        lines = header_bytes.decode("iso-8859-1").split("\r\n")
        if not lines or "101" not in lines[0]:
            raise WebSocketError(f"WebSocket handshake failed: {lines[0] if lines else 'empty'}")

        expected = base64.b64encode(
            hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode("ascii")).digest()
        ).decode("ascii")
        headers = {}
        for line in lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                headers[k.strip().lower()] = v.strip()
        if headers.get("sec-websocket-accept") != expected:
            raise WebSocketError("Invalid Sec-WebSocket-Accept in WebSocket handshake")

    def _recv_exact(self, n: int) -> bytes:
        while len(self._buf) < n:
            chunk = self._sock.recv(max(4096, n - len(self._buf)))
            if not chunk:
                raise EOFError("WebSocket closed")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        mask = os.urandom(4)
        length = len(payload)
        header = bytearray([0x80 | (opcode & 0x0F)])
        if length < 126:
            header.append(0x80 | length)
        elif length < 65536:
            header.append(0x80 | 126)
            header.extend(struct.pack("!H", length))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack("!Q", length))
        header.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        with self._send_lock:
            if self._closed:
                raise WebSocketError("WebSocket is closed")
            self._sock.sendall(bytes(header) + masked)

    def send_text(self, text: str) -> None:
        self._send_frame(0x1, text.encode("utf-8"))

    def recv_text(self) -> str:
        fragments: list[bytes] = []
        while True:
            b1, b2 = self._recv_exact(2)
            fin = (b1 & 0x80) != 0
            opcode = b1 & 0x0F
            masked = (b2 & 0x80) != 0
            length = b2 & 0x7F
            if length == 126:
                (length,) = struct.unpack("!H", self._recv_exact(2))
            elif length == 127:
                (length,) = struct.unpack("!Q", self._recv_exact(8))
            mask = self._recv_exact(4) if masked else b""
            payload = self._recv_exact(length)
            if masked:
                payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))

            if opcode == 0x8:  # Close
                raise EOFError("WebSocket close frame received")
            if opcode == 0x9:  # Ping
                try:
                    self._send_frame(0xA, payload)
                except Exception:
                    pass
                continue
            if opcode == 0xA:  # Pong
                continue
            if opcode in (0x0, 0x1, 0x2):
                fragments.append(payload)
                if fin:
                    return b"".join(fragments).decode("utf-8")

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            self._sock.shutdown(socket.SHUT_RDWR)
        except Exception:
            pass
        try:
            self._sock.close()
        except Exception:
            pass


class CDPClient:
    """Thread-safe Chrome DevTools Protocol client with event subscription."""

    def __init__(self, ws_url: str) -> None:
        self._ws = SimpleWebSocket(ws_url)
        self._lock = threading.Lock()
        self._next_id = 0
        self._pending: dict[int, queue.Queue[dict[str, Any]]] = {}
        self._listeners: list[Callable[[str, dict[str, Any]], None]] = []
        self._closed = False
        self._reader = threading.Thread(target=self._read_loop, daemon=True)
        self._reader.start()

    def on_event(self, callback: Callable[[str, dict[str, Any]], None]) -> None:
        with self._lock:
            self._listeners.append(callback)

    def _read_loop(self) -> None:
        try:
            while not self._closed:
                raw = self._ws.recv_text()
                msg = json.loads(raw)
                if "id" in msg:
                    req_id = msg["id"]
                    with self._lock:
                        q = self._pending.pop(req_id, None)
                    if q is not None:
                        q.put(msg)
                elif "method" in msg:
                    method = msg["method"]
                    params = msg.get("params") or {}
                    with self._lock:
                        listeners = list(self._listeners)
                    for cb in listeners:
                        try:
                            cb(method, params)
                        except Exception:
                            pass
        except Exception:
            pass
        finally:
            self._closed = True
            with self._lock:
                pending = list(self._pending.values())
                self._pending.clear()
            for q in pending:
                q.put({"error": {"message": "CDP connection closed"}})

    def call(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        session_id: str | None = None,
        timeout: float = 20.0,
    ) -> dict[str, Any]:
        with self._lock:
            if self._closed:
                raise RuntimeError("CDP connection closed")
            self._next_id += 1
            req_id = self._next_id
            q: queue.Queue[dict[str, Any]] = queue.Queue(maxsize=1)
            self._pending[req_id] = q

        payload: dict[str, Any] = {"id": req_id, "method": method, "params": params or {}}
        if session_id:
            payload["sessionId"] = session_id
        self._ws.send_text(json.dumps(payload))

        try:
            resp = q.get(timeout=timeout)
        except queue.Empty as exc:
            with self._lock:
                self._pending.pop(req_id, None)
            raise TimeoutError(f"CDP call timed out: {method}") from exc

        if "error" in resp:
            raise RuntimeError(f"CDP {method} failed: {resp['error'].get('message', resp['error'])}")
        return resp.get("result") or {}

    def evaluate(
        self,
        expression: str,
        session_id: str,
        *,
        await_promise: bool = True,
        user_gesture: bool = False,
        timeout: float = 20.0,
    ) -> Any:
        res = self.call(
            "Runtime.evaluate",
            {
                "expression": expression,
                "returnByValue": True,
                "awaitPromise": await_promise,
                "userGesture": user_gesture,
            },
            session_id=session_id,
            timeout=timeout,
        )
        if "exceptionDetails" in res:
            details = res["exceptionDetails"]
            desc = (details.get("exception") or {}).get("description") or details.get("text") or str(details)
            raise RuntimeError(f"JS evaluation error: {desc}")
        return (res.get("result") or {}).get("value")

    def close(self) -> None:
        self._closed = True
        self._ws.close()


# ---------------------------------------------------------------------------
# Cross-platform Chrome discovery & 440Hz tone generation/playback
# ---------------------------------------------------------------------------

def find_chrome(explicit: str | None = None) -> str:
    candidates: list[str] = []
    if explicit:
        candidates.append(explicit)
    env_chrome = os.environ.get("CHROME")
    if env_chrome:
        candidates.append(env_chrome)

    system = platform.system()
    if system == "Darwin":
        candidates.extend([
            "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
            "/Applications/Google Chrome Canary.app/Contents/MacOS/Google Chrome Canary",
            "/Applications/Chromium.app/Contents/MacOS/Chromium",
            "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
        ])
    elif system == "Windows":
        for root in (
            os.environ.get("PROGRAMFILES", r"C:\Program Files"),
            os.environ.get("PROGRAMFILES(X86)", r"C:\Program Files (x86)"),
            os.environ.get("LOCALAPPDATA", ""),
        ):
            if not root:
                continue
            candidates.append(os.path.join(root, "Google", "Chrome", "Application", "chrome.exe"))
            candidates.append(os.path.join(root, "Microsoft", "Edge", "Application", "msedge.exe"))
    else:
        for name in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser"):
            found = shutil.which(name)
            if found:
                candidates.append(found)

    for path in candidates:
        if path and os.path.isfile(path):
            return path
    raise FileNotFoundError(
        "Could not locate Chrome/Chromium executable. Set CHROME env var or pass --chrome."
    )


def generate_sine_wav(
    path: Path,
    *,
    freq_hz: float = 440.0,
    duration_s: float = 1.5,
    sample_rate: int = 48000,
    dbfs: float = -12.0,
) -> Path:
    """Generate a stereo 16-bit PCM WAV sine tone using Python stdlib wave+math."""
    amp = 32767.0 * (10.0 ** (dbfs / 20.0))
    total_frames = int(sample_rate * duration_s)
    fade_frames = min(int(sample_rate * 0.015), total_frames // 4)
    two_pi_f = 2.0 * math.pi * freq_hz / sample_rate

    samples = bytearray(total_frames * 4)  # stereo 16-bit LE
    pack_into = struct.pack_into
    for i in range(total_frames):
        env = 1.0
        if i < fade_frames:
            env = i / fade_frames
        elif i >= total_frames - fade_frames:
            env = (total_frames - 1 - i) / fade_frames
        val = int(round(amp * env * math.sin(two_pi_f * i)))
        pack_into("<hh", samples, i * 4, val, val)

    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(sample_rate)
        wf.writeframes(bytes(samples))
    return path


def play_local_wav(wav_path: Path) -> None:
    """Play a WAV file synchronously on macOS, Windows, or Linux."""
    system = platform.system()
    if system == "Darwin":
        subprocess.run(["afplay", str(wav_path)], check=True)
    elif system == "Windows":
        escaped = str(wav_path).replace("'", "''")
        ps = f"(New-Object System.Media.SoundPlayer '{escaped}').PlaySync()"
        subprocess.run(
            ["powershell", "-NoProfile", "-NonInteractive", "-Command", ps],
            check=True,
        )
    else:
        for cmd in (["paplay", str(wav_path)], ["aplay", "-q", str(wav_path)]):
            if shutil.which(cmd[0]):
                subprocess.run(cmd, check=True)
                return
        raise RuntimeError("No local audio player found (tried paplay, aplay); pass --tone-cmd or --skip-audio-tone.")


def is_loopback_url(url: str) -> bool:
    host = (urllib.parse.urlparse(url).hostname or "").lower()
    return host in ("127.0.0.1", "localhost", "::1")


def _http_json(url: str, *, method: str = "GET", body: dict[str, Any] | None = None, origin: str | None = None) -> dict[str, Any]:
    headers = {"Accept": "application/json"}
    data = None
    if origin:
        headers["Origin"] = origin
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode("utf-8")
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=8.0) as resp:
        return json.loads(resp.read().decode("utf-8"))


def resolve_viewer_target(url: str) -> tuple[str, Callable[[], None]]:
    """Resolve the target viewer URL.

    When pointed at a local host's loopback settings endpoint (e.g.
    http://127.0.0.1:17581), the Tailscale endpoint intentionally rejects
    same-device WebRTC offers (HTTP 409). In that case, temporarily enable
    Direct Network via POST /api/direct, test against the host's Direct
    Network share URL, and restore Direct Network to its prior state on exit.
    """
    noop: Callable[[], None] = lambda: None
    if not is_loopback_url(url):
        return url, noop

    parsed = urllib.parse.urlparse(url)
    origin = f"{parsed.scheme}://{parsed.netloc}"
    try:
        status = _http_json(f"{origin}/api/status")
    except Exception:
        return url, noop

    if not (status.get("sameDevice") and status.get("localSettings")):
        return url, noop

    direct = status.get("direct") or {}
    was_enabled = bool(direct.get("enabled"))

    def restore() -> None:
        if not was_enabled:
            try:
                _http_json(
                    f"{origin}/api/direct",
                    method="POST",
                    body={"enabled": False},
                    origin=origin,
                )
            except Exception:
                pass

    mutated = False
    try:
        if not was_enabled or not direct.get("listening"):
            mutated = True
            direct = _http_json(
                f"{origin}/api/direct",
                method="POST",
                body={"enabled": True},
                origin=origin,
            )

        urls = direct.get("urls") or []
        if not urls and direct.get("port") and direct.get("token"):
            urls = [f"http://127.0.0.1:{direct['port']}/?token={direct['token']}"]
        if not urls:
            raise RuntimeError(
                "Local host has sameDevice=true and no Direct Network URLs available after enabling /api/direct."
            )
    except Exception:
        if mutated:
            restore()
        raise

    return str(urls[0]), restore


# ---------------------------------------------------------------------------
# Preload instrumentation injected before page scripts run
# ---------------------------------------------------------------------------

PRELOAD_SCRIPT = r"""
(() => {
  window.__smoke = {
    peer: null,
    channels: {},
    channelErrors: [],
    channelCloses: [],
  };

  const BasePC = window.RTCPeerConnection;
  window.RTCPeerConnection = class SmokeRTCPeerConnection extends BasePC {
    constructor(...args) {
      super(...args);
      window.__smoke.peer = this;
    }
    createDataChannel(label, options) {
      const ch = super.createDataChannel(label, options);
      window.__smoke.channels[label] = ch;
      ch.addEventListener('error', (ev) => {
        window.__smoke.channelErrors.push({ label, message: ev?.error?.message || String(ev?.message || ev) });
      });
      ch.addEventListener('close', () => {
        window.__smoke.channelCloses.push(label);
      });
      return ch;
    }
  };
})();
"""


# ---------------------------------------------------------------------------
# Check result model & formatting
# ---------------------------------------------------------------------------

@dataclass
class CheckResult:
    name: str
    passed: bool
    detail: str
    skipped: bool = False
    status_label: str | None = None


@dataclass
class PageDiagnostics:
    console_errors: list[str] = field(default_factory=list)
    page_errors: list[str] = field(default_factory=list)
    http_errors: list[str] = field(default_factory=list)
    lock: threading.Lock = field(default_factory=threading.Lock)

    def handle_event(self, method: str, params: dict[str, Any]) -> None:
        if method == "Runtime.exceptionThrown":
            details = params.get("exceptionDetails") or {}
            text = (details.get("exception") or {}).get("description") or details.get("text") or "Uncaught exception"
            with self.lock:
                self.page_errors.append(str(text).splitlines()[0][:200])
        elif method == "Runtime.consoleAPICalled":
            if params.get("type") == "error":
                args = params.get("args") or []
                parts = []
                for a in args:
                    if "value" in a:
                        parts.append(str(a["value"]))
                    elif "description" in a:
                        parts.append(str(a["description"]))
                msg = " ".join(parts) or "console.error"
                with self.lock:
                    self.console_errors.append(msg.splitlines()[0][:200])
        elif method == "Network.responseReceived":
            resp = params.get("response") or {}
            status = int(resp.get("status") or 0)
            url = str(resp.get("url") or "")
            if status >= 400:
                with self.lock:
                    self.http_errors.append(f"HTTP {status} {url}")


# ---------------------------------------------------------------------------
# Main smoke runner
# ---------------------------------------------------------------------------

def launch_chrome(chrome_path: str, profile_dir: Path, headed: bool) -> tuple[subprocess.Popen[bytes], str]:
    flags = [
        chrome_path,
        *([] if headed else ["--headless=new"]),
        "--remote-debugging-port=0",
        f"--user-data-dir={profile_dir}",
        "--autoplay-policy=no-user-gesture-required",
        "--no-first-run",
        "--no-default-browser-check",
        "--ignore-certificate-errors",
        "--disable-background-timer-throttling",
        "--window-size=1280,900",
        "about:blank",
    ]
    proc = subprocess.Popen(
        flags,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    port_file = profile_dir / "DevToolsActivePort"
    deadline = time.monotonic() + 15.0
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"Chrome exited unexpectedly with code {proc.returncode}")
        if port_file.is_file():
            try:
                lines = port_file.read_text(encoding="utf-8").strip().splitlines()
                if len(lines) >= 2 and lines[0].isdigit():
                    return proc, f"ws://127.0.0.1:{lines[0]}{lines[1]}"
            except OSError:
                pass
        time.sleep(0.08)
    if proc.poll() is None:
        try:
            proc.terminate()
            proc.wait(timeout=5.0)
        except Exception:
            try:
                proc.kill()
                proc.wait(timeout=3.0)
            except Exception:
                pass
    raise TimeoutError("Timed out waiting for Chrome DevToolsActivePort")


def run_smoke(args: argparse.Namespace) -> list[CheckResult]:
    chrome_path = find_chrome(args.chrome)
    profile_dir = Path(tempfile.mkdtemp(prefix="tailremote-smoke-"))
    temp_wav: Path | None = None
    chrome_proc: subprocess.Popen[bytes] | None = None
    cdp: CDPClient | None = None
    restore_direct: Callable[[], None] = lambda: None
    results: list[CheckResult] = []

    try:
        target_url, restore_direct = resolve_viewer_target(args.url)
        chrome_proc, ws_url = launch_chrome(chrome_path, profile_dir, headed=args.headed)
        cdp = CDPClient(ws_url)

        targets = cdp.call("Target.getTargets").get("targetInfos") or []
        page_target = next((t for t in targets if t.get("type") == "page"), None)
        if not page_target:
            raise RuntimeError("No page target found in Chrome")
        session_id = cdp.call(
            "Target.attachToTarget",
            {"targetId": page_target["targetId"], "flatten": True},
        )["sessionId"]

        diag = PageDiagnostics()
        cdp.on_event(diag.handle_event)

        cdp.call("Page.enable", session_id=session_id)
        cdp.call("Runtime.enable", session_id=session_id)
        cdp.call("Network.enable", session_id=session_id)
        cdp.call("Page.addScriptToEvaluateOnNewDocument", {"source": PRELOAD_SCRIPT}, session_id=session_id)

        load_event = threading.Event()

        def on_load(method: str, _params: dict[str, Any]) -> None:
            if method == "Page.loadEventFired":
                load_event.set()

        cdp.on_event(on_load)
        cdp.call("Page.navigate", {"url": target_url}, session_id=session_id)
        load_event.wait(timeout=args.timeout)

        # ------------------------------------------------------------------
        # Check 2 first runs connection wait so Check 1 also catches any
        # runtime/network errors during startup & WebRTC negotiation.
        # ------------------------------------------------------------------
        deadline = time.monotonic() + args.timeout
        video_stats: dict[str, Any] = {}
        while time.monotonic() < deadline:
            video_stats = cdp.evaluate(
                """(async () => {
                  const pc = window.__smoke?.peer;
                  if (!pc) return { state: 'no-peer' };
                  const stats = await pc.getStats();
                  let v = null;
                  for (const s of stats.values()) {
                    if (s.type === 'inbound-rtp' && s.kind === 'video') { v = s; break; }
                  }
                  const codec = v?.codecId ? stats.get(v.codecId)?.mimeType : null;
                  const el = document.querySelector('video');
                  return {
                    state: pc.connectionState,
                    iceState: pc.iceConnectionState,
                    framesDecoded: v?.framesDecoded || 0,
                    frameWidth: v?.frameWidth || el?.videoWidth || 0,
                    frameHeight: v?.frameHeight || el?.videoHeight || 0,
                    codec: codec || 'unknown',
                  };
                })()""",
                session_id,
            ) or {}
            if (
                video_stats.get("state") == "connected"
                and (video_stats.get("framesDecoded") or 0) >= 15
                and (video_stats.get("frameWidth") or 0) > 0
            ):
                break
            time.sleep(0.25)

        # Small settle window for any late asset or console errors
        time.sleep(0.3)

        # ---- Check 1: Page & Assets ----
        with diag.lock:
            n_console = len(diag.console_errors)
            n_page = len(diag.page_errors)
            n_http = len(diag.http_errors)
            sample_errs = (diag.http_errors + diag.page_errors + diag.console_errors)[:3]
        c1_ok = (n_console == 0 and n_page == 0 and n_http == 0)
        c1_detail = f"console.error={n_console}, pageerror={n_page}, http>=400={n_http}"
        if sample_errs:
            c1_detail += f" ({'; '.join(sample_errs)})"
        results.append(CheckResult("1. Page & Assets", c1_ok, c1_detail))

        # ---- Check 2: Video WebRTC ----
        expected_pixel_width = 1280
        try:
            display_info = cdp.evaluate(
                """(async () => {
                  const resp = await fetch('/api/status', { cache: 'no-store' });
                  if (!resp.ok) return null;
                  const data = await resp.json();
                  const displays = Array.isArray(data?.displays) ? data.displays : [];
                  const parts = location.pathname.split('/');
                  const routeId = parts[1] === 'display' ? decodeURIComponent(parts[2] || '') : null;
                  const active = (routeId && displays.find(d => d.id === routeId))
                    || displays.find(d => d.primary)
                    || displays[0];
                  return active ? { pixelWidth: active.pixelWidth || active.width || 0 } : null;
                })()""",
                session_id,
            ) or {}
            pw = int(display_info.get("pixelWidth") or 0)
            if pw > 0:
                expected_pixel_width = pw
        except Exception:
            pass

        min_width = min(1280, expected_pixel_width)
        frames_decoded = int(video_stats.get("framesDecoded") or 0)
        frame_w = int(video_stats.get("frameWidth") or 0)
        frame_h = int(video_stats.get("frameHeight") or 0)
        conn_state = str(video_stats.get("state") or "unknown")
        codec = str(video_stats.get("codec") or "unknown")
        c2_ok = conn_state == "connected" and frames_decoded >= 15 and frame_w >= min_width
        c2_detail = (
            f"state={conn_state}, framesDecoded={frames_decoded}, "
            f"resolution={frame_w}x{frame_h} (minWidth>={min_width}), codec={codec}"
        )
        results.append(CheckResult("2. Video WebRTC", c2_ok, c2_detail))

        # ---- Check 3: Audio 440Hz E2E ----
        # Ensure audio is unmuted / enabled in the viewer
        cdp.evaluate(
            """(async () => {
              const video = document.querySelector('video');
              const btn = document.getElementById('sound');
              if (video && video.muted && btn && btn.getAttribute('aria-pressed') !== 'true') {
                btn.click();
              } else if (video) {
                video.muted = false;
                try { await Promise.race([video.play(), new Promise(r => setTimeout(r, 1500))]); } catch (_) {}
              }
            })()""",
            session_id,
            user_gesture=True,
        )

        # Wait briefly for audio track to appear on peer connection
        audio_ready_deadline = time.monotonic() + 8.0
        has_audio_track = False
        while time.monotonic() < audio_ready_deadline:
            has_audio_track = bool(
                cdp.evaluate(
                    """(() => {
                      const pc = window.__smoke?.peer;
                      if (!pc) return false;
                      return pc.getReceivers().some(r => r.track && r.track.kind === 'audio');
                    })()""",
                    session_id,
                )
            )
            if has_audio_track:
                break
            time.sleep(0.2)

        should_play_tone = not args.skip_audio_tone and (bool(args.tone_cmd) or is_loopback_url(args.url))

        if not should_play_tone:
            # Wait briefly for audio RTP packets even without tone playback
            time.sleep(1.0)
            audio_stats = cdp.evaluate(
                """(async () => {
                  const pc = window.__smoke?.peer;
                  if (!pc) return {};
                  const stats = await pc.getStats();
                  let a = null;
                  for (const s of stats.values()) {
                    if (s.type === 'inbound-rtp' && s.kind === 'audio') { a = s; break; }
                  }
                  return {
                    packetsReceived: a?.packetsReceived || 0,
                    bytesReceived: a?.bytesReceived || 0,
                    totalAudioEnergy: a?.totalAudioEnergy || 0,
                    audioLevel: a?.audioLevel || 0,
                  };
                })()""",
                session_id,
            ) or {}
            pkts = int(audio_stats.get("packetsReceived") or 0)
            nbytes = int(audio_stats.get("bytesReceived") or 0)
            reason = "--skip-audio-tone" if args.skip_audio_tone else "remote host without --tone-cmd"
            # Opus silence/DTX frames are ~3 bytes each, so only require packets >= 20 when tone is skipped.
            c3_ok = has_audio_track and pkts >= 20 and nbytes > 0
            results.append(
                CheckResult(
                    "3. Audio 440Hz E2E",
                    c3_ok,
                    f"tone skipped ({reason}); packets={pkts}, bytes={nbytes}",
                    skipped=True,
                )
            )
        else:
            if not args.tone_cmd:
                temp_wav = profile_dir / "tone_440hz.wav"
                generate_sine_wav(temp_wav, freq_hz=440.0, duration_s=1.5, sample_rate=48000, dbfs=-12.0)

            # Start in-page Web Audio FFT + RTP energy sampler concurrently with tone playback
            fft_holder: dict[str, Any] = {}
            fft_err: list[Exception] = []

            def run_in_page_sampler() -> None:
                try:
                    fft_holder["data"] = cdp.evaluate(
                        """(async () => {
                          const pc = window.__smoke?.peer;
                          if (!pc) return { error: 'no-peer' };
                          const recv = pc.getReceivers().find(r => r.track && r.track.kind === 'audio');
                          const track = recv?.track;
                          if (!track) return { error: 'no-audio-track' };

                          const getAudioRtp = async () => {
                            const stats = await pc.getStats();
                            for (const s of stats.values()) {
                              if (s.type === 'inbound-rtp' && s.kind === 'audio') {
                                return {
                                  packetsReceived: s.packetsReceived || 0,
                                  bytesReceived: s.bytesReceived || 0,
                                  totalAudioEnergy: s.totalAudioEnergy || 0,
                                  audioLevel: s.audioLevel || 0,
                                };
                              }
                            }
                            return { packetsReceived: 0, bytesReceived: 0, totalAudioEnergy: 0, audioLevel: 0 };
                          };

                          const before = await getAudioRtp();

                          const AudioCtx = window.AudioContext || window.webkitAudioContext;
                          const ctx = new AudioCtx();
                          try { await ctx.resume(); } catch (_) {}
                          const ctxState = ctx.state;
                          const sampleRate = ctx.sampleRate;

                          let bestPeakHz = null;
                          let bestPeakDb = -Infinity;
                          let maxAudioLevel = 0;

                          if (ctxState === 'running') {
                            const stream = new MediaStream([track]);
                            const src = ctx.createMediaStreamSource(stream);
                            const analyser = ctx.createAnalyser();
                            analyser.fftSize = 8192;
                            analyser.smoothingTimeConstant = 0.0;
                            const silentGain = ctx.createGain();
                            silentGain.gain.value = 0.0;
                            src.connect(analyser);
                            analyser.connect(silentGain);
                            silentGain.connect(ctx.destination);

                            const bins = new Float32Array(analyser.frequencyBinCount);
                            const binHz = sampleRate / analyser.fftSize;
                            const minBin = Math.max(1, Math.floor(80 / binHz));
                            const maxBin = Math.min(bins.length - 1, Math.ceil(4000 / binHz));

                            const endAt = performance.now() + 2600;
                            while (performance.now() < endAt) {
                              analyser.getFloatFrequencyData(bins);
                              let localMaxDb = -Infinity;
                              let localMaxIdx = -1;
                              for (let i = minBin; i <= maxBin; i++) {
                                if (bins[i] > localMaxDb) {
                                  localMaxDb = bins[i];
                                  localMaxIdx = i;
                                }
                              }
                              if (localMaxIdx > 0 && localMaxDb > bestPeakDb) {
                                bestPeakDb = localMaxDb;
                                // Parabolic interpolation for sub-bin accuracy
                                const y0 = bins[localMaxIdx - 1];
                                const y1 = bins[localMaxIdx];
                                const y2 = bins[localMaxIdx + 1];
                                const denom = (y0 - 2 * y1 + y2);
                                const delta = (Number.isFinite(denom) && denom !== 0) ? 0.5 * (y0 - y2) / denom : 0;
                                bestPeakHz = (localMaxIdx + Math.max(-0.5, Math.min(0.5, delta))) * binHz;
                              }
                              const cur = await getAudioRtp();
                              if (cur.audioLevel > maxAudioLevel) maxAudioLevel = cur.audioLevel;
                              await new Promise(r => setTimeout(r, 60));
                            }
                            src.disconnect();
                            analyser.disconnect();
                            silentGain.disconnect();
                          } else {
                            await new Promise(r => setTimeout(r, 2200));
                          }

                          try { await ctx.close(); } catch (_) {}
                          const after = await getAudioRtp();
                          return {
                            ctxState,
                            sampleRate,
                            packetsReceived: after.packetsReceived,
                            bytesReceived: after.bytesReceived,
                            totalAudioEnergy: after.totalAudioEnergy,
                            deltaPackets: Math.max(0, after.packetsReceived - before.packetsReceived),
                            deltaBytes: Math.max(0, after.bytesReceived - before.bytesReceived),
                            deltaAudioEnergy: Math.max(0, after.totalAudioEnergy - before.totalAudioEnergy),
                            maxAudioLevel: Math.max(maxAudioLevel, after.audioLevel),
                            peakHz: bestPeakHz,
                            peakDb: Number.isFinite(bestPeakDb) ? bestPeakDb : null,
                          };
                        })()""",
                        session_id,
                        timeout=25.0,
                    )
                except Exception as exc:
                    fft_err.append(exc)

            sampler_thread = threading.Thread(target=run_in_page_sampler, daemon=True)
            sampler_thread.start()
            time.sleep(0.25)

            tone_play_error: str | None = None
            try:
                if args.tone_cmd:
                    subprocess.run(args.tone_cmd, shell=True, check=True)
                elif temp_wav is not None:
                    play_local_wav(temp_wav)
            except Exception as exc:
                tone_play_error = str(exc)

            sampler_thread.join(timeout=20.0)
            if fft_err:
                raise fft_err[0]
            adata = fft_holder.get("data") or {}

            delta_pkts = int(adata.get("deltaPackets") or 0)
            delta_bytes = int(adata.get("deltaBytes") or 0)
            delta_energy = float(adata.get("deltaAudioEnergy") or 0.0)
            level = float(adata.get("maxAudioLevel") or 0.0)
            peak_hz = adata.get("peakHz")
            peak_db = adata.get("peakDb")
            ctx_state = str(adata.get("ctxState") or "unknown")

            rtp_ok = delta_pkts >= 20 and delta_bytes >= 1000 and (delta_energy > 0.001 or level > 0.01)
            fft_ok = False
            fft_note = ""
            if ctx_state != "running":
                fft_ok = False
                fft_note = f"FFT failed (AudioContext={ctx_state})"
            elif peak_hz is not None and 405.0 <= float(peak_hz) <= 475.0:
                fft_ok = True
                fft_note = f"peak={float(peak_hz):.1f}Hz ({float(peak_db):.1f}dB)"
            else:
                fft_note = f"peak={peak_hz if peak_hz is None else f'{float(peak_hz):.1f}Hz'} (expected 440+/-35Hz)"

            c3_ok = (tone_play_error is None) and rtp_ok and fft_ok
            c3_detail = (
                f"delta packets={delta_pkts}, delta bytes={delta_bytes}, delta energy={delta_energy:.4f}, "
                f"level={level:.3f}, {fft_note}"
            )
            if tone_play_error:
                c3_detail += f", tone_err={tone_play_error}"
            results.append(CheckResult("3. Audio 440Hz E2E", c3_ok, c3_detail))

        # ---- Check 4: Binary Input ----
        dc_deadline = time.monotonic() + 8.0
        dc_state: dict[str, Any] = {}
        while time.monotonic() < dc_deadline:
            dc_state = cdp.evaluate(
                """(() => {
                  const s = window.__smoke;
                  return {
                    input: s?.channels?.input?.readyState || 'missing',
                    mouse: s?.channels?.mouse?.readyState || 'missing',
                    conn: s?.peer?.connectionState || 'missing',
                  };
                })()""",
                session_id,
            ) or {}
            if dc_state.get("input") == "open":
                break
            time.sleep(0.15)

        input_res = cdp.evaluate(
            """(async () => {
              const s = window.__smoke;
              const ch = s?.channels?.input;
              if (!ch || ch.readyState !== 'open') {
                return { ok: false, reason: 'input DataChannel not open: ' + (ch?.readyState || 'missing') };
              }
              const errBefore = s.channelErrors.length;
              const closeBefore = s.channelCloses.length;
              // 10-byte binary mouse-move frame (0x01): type(u8), mods(u8), x(u16LE), y(u16LE), seq(u32LE)
              const buf = new ArrayBuffer(10);
              const view = new DataView(buf);
              view.setUint8(0, 0x01);
              view.setUint8(1, 0x00);
              view.setUint16(2, 32768, true);
              view.setUint16(4, 32768, true);
              view.setUint32(6, 1, true);
              try {
                ch.send(buf);
              } catch (e) {
                return { ok: false, reason: 'send threw: ' + (e?.message || String(e)) };
              }
              await new Promise(r => setTimeout(r, 350));
              const newErrors = s.channelErrors.slice(errBefore);
              const newCloses = s.channelCloses.slice(closeBefore);
              const connAfter = s.peer?.connectionState || 'missing';
              const readyAfter = ch.readyState;
              return {
                ok: readyAfter === 'open' && connAfter === 'connected' && newErrors.length === 0 && newCloses.length === 0,
                bytesSent: buf.byteLength,
                opcode: '0x01',
                channelState: readyAfter,
                connState: connAfter,
                errors: newErrors.length,
                closes: newCloses.length,
              };
            })()""",
            session_id,
        ) or {}

        c4_ok = bool(input_res.get("ok"))
        if "reason" in input_res:
            c4_detail = str(input_res["reason"])
        else:
            c4_detail = (
                f"channel=input ({input_res.get('channelState')}), "
                f"frame={input_res.get('bytesSent')}B ({input_res.get('opcode')}), "
                f"errors={input_res.get('errors')}, conn={input_res.get('connState')}"
            )
        results.append(CheckResult("4. Binary Input", c4_ok, c4_detail))

        # ---- Check 5: CLI 0-JSON ----
        results.append(run_cli_smoke(args))

        return results
    finally:
        if cdp is not None:
            try:
                cdp.call("Browser.close", timeout=3.0)
            except Exception:
                pass
            cdp.close()
        if chrome_proc is not None and chrome_proc.poll() is None:
            try:
                chrome_proc.terminate()
                chrome_proc.wait(timeout=5.0)
            except Exception:
                try:
                    chrome_proc.kill()
                    chrome_proc.wait(timeout=3.0)
                except Exception:
                    pass
        if temp_wav is not None:
            try:
                temp_wav.unlink(missing_ok=True)
            except OSError:
                pass
        restore_direct()
        shutil.rmtree(profile_dir, ignore_errors=True)


def run_cli_smoke(args: argparse.Namespace) -> CheckResult:
    """Verify `tailremote status` outputs human-readable text (never raw JSON)."""
    if not args.cli and not is_loopback_url(args.url):
        return CheckResult(
            "5. CLI 0-JSON",
            True,
            "remote URL without --cli",
            skipped=True,
            status_label="SKIP",
        )

    cli_path = args.cli or shutil.which("tailremote")
    if not cli_path:
        return CheckResult("5. CLI 0-JSON", False, "tailremote binary not found on PATH (pass --cli)")

    try:
        proc = subprocess.run(
            [cli_path, "status"],
            capture_output=True,
            text=True,
            timeout=10.0,
        )
    except Exception as exc:
        return CheckResult("5. CLI 0-JSON", False, f"failed to run {cli_path} status: {exc}")

    stdout = proc.stdout or ""
    stripped = stdout.lstrip()
    required = ("Status:", "Displays:", "Sessions:", "Peers:")
    missing = [token for token in required if token not in stdout]
    is_json = stripped.startswith("{")
    ok = proc.returncode == 0 and not is_json and not missing

    if ok:
        detail = f"exit=0, human-readable ({'/'.join(t.rstrip(':') for t in required)})"
    else:
        reasons = []
        if proc.returncode != 0:
            err_line = (proc.stderr or stdout).strip().splitlines()[:1]
            reasons.append(f"exit={proc.returncode}" + (f" ({err_line[0][:120]})" if err_line else ""))
        if is_json:
            reasons.append("stdout starts with '{' (raw JSON)")
        if missing:
            reasons.append(f"missing {','.join(missing)}")
        detail = "; ".join(reasons)
    return CheckResult("5. CLI 0-JSON", ok, detail)


def print_summary(url: str, results: list[CheckResult], elapsed_s: float) -> None:
    print()
    print(f"TailRemote Pre-Release E2E Smoke Gate ({url}) [{elapsed_s:.2f}s]")
    print("-" * 92)
    print(f"{'CHECK':<22} {'STATUS':<8} DETAILS")
    print("-" * 92)
    for r in results:
        if r.status_label:
            status = r.status_label
        else:
            status = "PASS" if r.passed else "FAIL"
            if r.skipped and r.passed:
                status = "PASS*"
        print(f"{r.name:<22} {status:<8} {r.detail}")
    print("-" * 92)
    all_ok = all(r.passed for r in results) and len(results) == 5
    print(f"OVERALL: {'PASS' if all_ok else 'FAIL'} ({sum(1 for r in results if r.passed)}/{len(results)} passed)")
    print()


def main() -> int:
    parser = argparse.ArgumentParser(description="TailRemote pre-release E2E smoke gate")
    parser.add_argument("--url", required=True, help="Viewer URL (e.g. http://127.0.0.1:17581 or https://<host>.ts.net:7443)")
    parser.add_argument("--skip-audio-tone", action="store_true", help="Skip playing the 440Hz tone (e.g. remote host without audio playback)")
    parser.add_argument("--tone-cmd", default=None, help="Custom shell command to play a 440Hz tone on the host (e.g. over SSH)")
    parser.add_argument("--cli", default=None, help="Explicit path to tailremote CLI binary for Check 5")
    parser.add_argument("--chrome", default=None, help="Explicit path to Chrome/Chromium executable")
    parser.add_argument("--timeout", type=float, default=20.0, help="Connection/page timeout in seconds (default: 20)")
    parser.add_argument("--headed", action="store_true", help="Run Chrome with a visible window for debugging")
    args = parser.parse_args()

    start = time.monotonic()
    try:
        results = run_smoke(args)
    except Exception as exc:
        print(f"\nFATAL: Smoke runner aborted: {exc}\n", file=sys.stderr)
        return 1

    elapsed = time.monotonic() - start
    print_summary(args.url, results, elapsed)
    return 0 if (len(results) == 5 and all(r.passed for r in results)) else 1


if __name__ == "__main__":
    sys.exit(main())
