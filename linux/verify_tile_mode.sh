#!/usr/bin/env bash
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# End-to-end verification of TailRemote Linux compressed-frame (tiles) mode.
# Uses an ephemeral loopback port, private Xvfb display, and temporary state
# directory so live services are never touched.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
TRLINUX="${TRLINUX:-${SCRIPT_DIR}/build/trlinux}"
WEB_ROOT="${WEB_ROOT:-${ROOT_DIR}/web}"
DISPLAY_NUM="${VERIFY_DISPLAY:-:98}"
PORT="${VERIFY_PORT:-18998}"
CDP_PORT="${VERIFY_CDP_PORT:-19298}"
export PYTHONDONTWRITEBYTECODE=1

TMP_DIR="$(mktemp -d -t tr-tile-verify.XXXXXX)"
STATE_DIR="${TMP_DIR}/state"
mkdir -p "${STATE_DIR}"
export STATE_DIRECTORY="${STATE_DIR}"

TRLINUX_PID=""
CHROME_PID=""
XVFB_PID=""
PASS_CNT=0
FAIL_CNT=0

pass() {
  PASS_CNT=$((PASS_CNT + 1))
  echo "PASS: $*"
}

fail() {
  FAIL_CNT=$((FAIL_CNT + 1))
  echo "FAIL: $*" >&2
}

stop_chrome() {
  if [[ -n "${CHROME_PID}" ]]; then
    kill "${CHROME_PID}" 2>/dev/null || true
    wait "${CHROME_PID}" 2>/dev/null || true
    CHROME_PID=""
  fi
}

stop_trlinux() {
  if [[ -n "${TRLINUX_PID}" ]]; then
    kill "${TRLINUX_PID}" 2>/dev/null || true
    for _ in $(seq 1 30); do
      kill -0 "${TRLINUX_PID}" 2>/dev/null || break
      sleep 0.1
    done
    kill -9 "${TRLINUX_PID}" 2>/dev/null || true
    wait "${TRLINUX_PID}" 2>/dev/null || true
    TRLINUX_PID=""
  fi
  rm -f "${TMP_DIR}/trlinux.json"
}

cleanup() {
  stop_chrome
  stop_trlinux
  if [[ -n "${XVFB_PID}" ]]; then
    kill "${XVFB_PID}" 2>/dev/null || true
    wait "${XVFB_PID}" 2>/dev/null || true
    XVFB_PID=""
  fi
  rm -rf "${TMP_DIR}"
}
trap cleanup EXIT

if [[ ! -x "${TRLINUX}" ]]; then
  echo "ERROR: trlinux binary not found at ${TRLINUX}" >&2
  exit 1
fi

# Start isolated Xvfb :98 (1280x720x24 for fast deterministic verify)
Xvfb "${DISPLAY_NUM}" -screen 0 1280x720x24 -nolisten tcp -ac >"${TMP_DIR}/xvfb.log" 2>&1 &
XVFB_PID=$!
for _ in $(seq 1 50); do
  if [[ -S "/tmp/.X11-unix/X${DISPLAY_NUM#:}" ]]; then
    break
  fi
  sleep 0.1
done
if [[ ! -S "/tmp/.X11-unix/X${DISPLAY_NUM#:}" ]]; then
  echo "ERROR: Xvfb ${DISPLAY_NUM} failed to start" >&2
  exit 1
fi
pass "Isolated Xvfb ${DISPLAY_NUM} started (1280x720)"

wait_http_ready() {
  for _ in $(seq 1 60); do
    if curl -fsS "http://127.0.0.1:${PORT}/api/status" >/dev/null 2>&1; then
      return 0
    fi
    sleep 0.1
  done
  return 1
}

start_trlinux() {
  local extra_args=("$@")
  stop_trlinux
  "${TRLINUX}" start --foreground --no-token \
    --bind 127.0.0.1 --port "${PORT}" \
    --display "${DISPLAY_NUM}" \
    --web-root "${WEB_ROOT}" \
    --state "${TMP_DIR}/trlinux.json" \
    "${extra_args[@]}" >"${TMP_DIR}/trlinux.log" 2>&1 &
  TRLINUX_PID=$!
  if ! wait_http_ready; then
    echo "ERROR: trlinux failed to come up; log:" >&2
    cat "${TMP_DIR}/trlinux.log" >&2
    return 1
  fi
  return 0
}

measure_cpu_pct() {
  local pid="$1"
  local secs="$2"
  python3 - "$pid" "$secs" <<'PY'
import os, sys, time
pid = int(sys.argv[1])
secs = float(sys.argv[2])
clk = os.sysconf(os.sysconf_names["SC_CLK_TCK"])
def read_ticks():
    with open(f"/proc/{pid}/stat", "r") as f:
        parts = f.read().rsplit(")", 1)[1].split()
    return int(parts[11]) + int(parts[12])
t0 = time.monotonic()
c0 = read_ticks()
time.sleep(secs)
t1 = time.monotonic()
c1 = read_ticks()
pct = ((c1 - c0) / clk) / max(0.001, t1 - t0) * 100.0
print(f"{pct:.2f}")
PY
}

# --- 1. MF-02: Invalid --stream-mode & TRLINUX_STREAM_MODE rejected ---
if "${TRLINUX}" start --foreground --no-token --bind 127.0.0.1 --port "${PORT}" \
    --display "${DISPLAY_NUM}" --state "${TMP_DIR}/bad.json" \
    --stream-mode bogus >/dev/null 2>&1; then
  fail "MF-02 invalid --stream-mode bogus should have failed"
else
  pass "MF-02 invalid --stream-mode bogus rejected with non-zero exit"
fi

if TRLINUX_STREAM_MODE=invalid "${TRLINUX}" start --foreground --no-token --bind 127.0.0.1 --port "${PORT}" \
    --display "${DISPLAY_NUM}" --state "${TMP_DIR}/bad.json" >/dev/null 2>&1; then
  fail "MF-02 invalid TRLINUX_STREAM_MODE should have failed"
else
  pass "MF-02 invalid TRLINUX_STREAM_MODE rejected with non-zero exit"
fi

# --- 2. MP-01: Default mode (no flag) is h264 with tileStreamSupported=true ---
start_trlinux
STATUS_DEF="$(curl -fsS "http://127.0.0.1:${PORT}/api/status")"
python3 - "${STATUS_DEF}" <<'PY'
import json, sys
s = json.loads(sys.argv[1])
assert s["tileStreamSupported"] is True, s
assert s["defaultStreamMode"] == "h264", s
assert s["activeStreamMode"] == "h264", s
assert s["media_active"] is False, s
PY
pass "MP-01 default mode reports tileStreamSupported=true, defaultStreamMode=h264, media_active=false"

# --- 3. h264-only mode disables tiles ---
start_trlinux --stream-mode h264-only
STATUS_ONLY="$(curl -fsS "http://127.0.0.1:${PORT}/api/status")"
python3 - "${STATUS_ONLY}" <<'PY'
import json, sys
s = json.loads(sys.argv[1])
assert s["tileStreamSupported"] is False, s
assert s["defaultStreamMode"] == "h264", s
PY
pass "MP-01 h264-only reports tileStreamSupported=false, defaultStreamMode=h264"

# --- 4. Start trlinux in tiles mode & verify 0-viewer PAUSED_IDLE CPU ---
start_trlinux --stream-mode tiles
STATUS_TILES="$(curl -fsS "http://127.0.0.1:${PORT}/api/status")"
python3 - "${STATUS_TILES}" <<'PY'
import json, sys
s = json.loads(sys.argv[1])
assert s["tileStreamSupported"] is True, s
assert s["defaultStreamMode"] == "tiles", s
assert s["media_active"] is False, s
assert s["frames_captured"] == 0, s
PY
IDLE_CPU_BEFORE="$(measure_cpu_pct "${TRLINUX_PID}" 1.5)"
echo "INFO: 0-viewer PAUSED_IDLE CPU = ${IDLE_CPU_BEFORE}%"
python3 - "${IDLE_CPU_BEFORE}" <<'PY'
import sys
assert float(sys.argv[1]) < 2.0, f"idle CPU too high: {sys.argv[1]}%"
PY
pass "MP-05 0-viewer PAUSED_IDLE CPU=${IDLE_CPU_BEFORE}% (<2.0%), frames_captured=0"

# Paint initial known solid color on :98
xsetroot -display "${DISPLAY_NUM}" -solid '#123456'

# --- 5. Real Headless Google Chrome 159 E2E via CDP ---
CHROME_BIN="$(command -v google-chrome || command -v chromium || command -v chromium-browser || true)"
if [[ -z "${CHROME_BIN}" ]]; then
  fail "Chrome binary not found for E2E verification"
else
  CHROME_PROFILE="${TMP_DIR}/chrome-profile"
  mkdir -p "${CHROME_PROFILE}"
  "${CHROME_BIN}" --headless=new --no-sandbox --disable-gpu \
    --disable-dev-shm-usage --autoplay-policy=no-user-gesture-required \
    --window-size=1280,720 \
    --remote-debugging-port="${CDP_PORT}" \
    --user-data-dir="${CHROME_PROFILE}" \
    "http://127.0.0.1:${PORT}/" >"${TMP_DIR}/chrome.log" 2>&1 &
  CHROME_PID=$!

  python3 - "${PORT}" "${CDP_PORT}" "${DISPLAY_NUM}" "${TRLINUX_PID}" <<'PY'
import base64, hashlib, json, os, socket, struct, subprocess, sys, time, urllib.request

port = int(sys.argv[1])
cdp_port = int(sys.argv[2])
display = sys.argv[3]
tr_pid = int(sys.argv[4])

def http_get_json(url):
    with urllib.request.urlopen(url, timeout=5) as r:
        return json.loads(r.read().decode("utf-8"))

# Wait for CDP target
ws_url = None
for _ in range(80):
    try:
        targets = http_get_json(f"http://127.0.0.1:{cdp_port}/json")
        for t in targets:
            if t.get("type") == "page" and "webSocketDebuggerUrl" in t:
                ws_url = t["webSocketDebuggerUrl"]
                break
        if ws_url:
            break
    except Exception:
        pass
    time.sleep(0.1)
assert ws_url, "Chrome CDP target did not appear"

# Minimal RFC 6455 client over stdlib socket
class CdpClient:
    def __init__(self, url):
        assert url.startswith("ws://")
        rest = url[5:]
        host_port, path = rest.split("/", 1)
        path = "/" + path
        host, p = host_port.split(":")
        self.sock = socket.create_connection((host, int(p)), timeout=10)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host_port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("WS handshake closed")
            buf += chunk
        self.rx = buf.split(b"\r\n\r\n", 1)[1]
        self.seq = 0

    def _recv_exact(self, n):
        while len(self.rx) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise RuntimeError("WS closed")
            self.rx += chunk
        out = self.rx[:n]
        self.rx = self.rx[n:]
        return out

    def _send_text(self, text):
        data = text.encode("utf-8")
        mask = os.urandom(4)
        hdr = bytearray([0x81])
        n = len(data)
        if n < 126:
            hdr.append(0x80 | n)
        elif n < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", n))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", n))
        hdr.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(data))
        self.sock.sendall(bytes(hdr) + masked)

    def _recv_msg(self):
        while True:
            b1, b2 = self._recv_exact(2)
            op = b1 & 0x0F
            length = b2 & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._recv_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._recv_exact(8))[0]
            payload = self._recv_exact(length)
            if op == 0x8:
                raise RuntimeError("WS close frame")
            if op == 0x9:
                # pong
                self.sock.sendall(bytes([0x8A, 0x80]) + b"\x00\x00\x00\x00")
                continue
            if op in (0x1, 0x2):
                return payload.decode("utf-8")

    def call(self, method, params=None):
        self.seq += 1
        cid = self.seq
        self._send_text(json.dumps({"id": cid, "method": method, "params": params or {}}))
        while True:
            msg = json.loads(self._recv_msg())
            if msg.get("id") == cid:
                if "error" in msg:
                    raise RuntimeError(f"CDP error: {msg['error']}")
                return msg.get("result", {})

    def eval_js(self, expr):
        res = self.call("Runtime.evaluate", {
            "expression": expr,
            "awaitPromise": True,
            "returnByValue": True,
        })
        if "exceptionDetails" in res:
            raise RuntimeError(f"JS exception: {res['exceptionDetails']}")
        return res.get("result", {}).get("value")

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

cdp = CdpClient(ws_url)
try:
    # Wait up to 10s for tiles first frame and #connection hidden
    ready = None
    for _ in range(100):
        st = cdp.eval_js("""(() => {
            const c = document.getElementById('tileScreen');
            const stage = document.getElementById('stage');
            const conn = document.getElementById('connection');
            if (!c || !stage || !conn) return null;
            return {
                tilesActive: stage.classList.contains('tiles-active'),
                canvasHidden: c.hidden,
                connHidden: conn.hidden,
                w: c.width,
                h: c.height,
            };
        })()""")
        if st and st["tilesActive"] and not st["canvasHidden"] and st["connHidden"] and st["w"] == 1280 and st["h"] == 720:
            ready = st
            break
        time.sleep(0.1)
    assert ready, f"Tiles mode did not render first frame: {st}"
    print(f"PASS: MP-02 Chrome 159 auto-negotiated tiles mode ({ready['w']}x{ready['h']}, #connection hidden)")

    # Verify host status
    hst = http_get_json(f"http://127.0.0.1:{port}/api/status")
    assert hst["activeStreamMode"] == "tiles", hst
    assert hst["media_active"] is True, hst
    assert hst["tileFramesSent"] >= 1, hst
    assert hst["tileAckedSeq"] >= 1, hst
    assert hst["sessions"] and hst["sessions"][0]["encoder"] == "tiles", hst
    print(f"PASS: MP-02 host activeStreamMode=tiles encoder=tiles tileFramesSent={hst['tileFramesSent']} tileAckedSeq={hst['tileAckedSeq']}")

    # Verify initial pixel exactness (#123456) away from default center cursor (640,360)
    # and verify single-cursor cursor-embedded class is active in tiles mode
    px_res = cdp.eval_js("""(() => {
        const c = document.getElementById('tileScreen');
        const stage = document.getElementById('stage');
        return {
            px: Array.from(c.getContext('2d').getImageData(100, 100, 1, 1).data),
            cursorEmbedded: stage.classList.contains('cursor-embedded'),
        };
    })()""")
    px = px_res["px"]
    assert px == [0x12, 0x34, 0x56, 255], f"Expected [18,52,86,255], got {px}"
    assert px_res["cursorEmbedded"] is True, f"Expected cursor-embedded class in tiles mode: {px_res}"
    print(f"PASS: MP-02 initial pixel lossless exact match {px} (cursor-embedded=true)")

    # Measure 5 color flips end-to-end latency + pixel exactness
    colors = [
        ("#abcdef", [0xab, 0xcd, 0xef, 255]),
        ("#ef4444", [0xef, 0x44, 0x44, 255]),
        ("#22c55e", [0x22, 0xc5, 0x5e, 255]),
        ("#3b82f6", [0x3b, 0x82, 0xf6, 255]),
        ("#18181b", [0x18, 0x18, 0x1b, 255]),
    ]
    latencies = []
    for hex_c, exp_rgba in colors:
        t0 = time.monotonic()
        subprocess.run(["xsetroot", "-display", display, "-solid", hex_c], check=True)
        matched = False
        for _ in range(150):
            cur = cdp.eval_js("Array.from(document.getElementById('tileScreen').getContext('2d').getImageData(100,100,1,1).data)")
            if cur == exp_rgba:
                latencies.append((time.monotonic() - t0) * 1000.0)
                matched = True
                break
            time.sleep(0.01)
        assert matched, f"Color {hex_c} did not arrive losslessly (last={cur})"
    latencies.sort()
    p50 = latencies[len(latencies) // 2]
    p95 = latencies[-1]
    print(f"PASS: MP-03 5/5 lossless color flips exact (e2e p50={p50:.1f}ms, max={p95:.1f}ms)")

    # Verify non-solid textured zlib L2 -> DecompressionStream('deflate') -> Canvas 2D lossless path!
    before_bytes = http_get_json(f"http://127.0.0.1:{port}/api/status")["tileBytesSent"]
    subprocess.run(["xsetroot", "-display", display, "-mod", "16", "16", "-fg", "#ff2244", "-bg", "#1188ee"], check=True)
    saw_fg = False
    saw_bg = False
    for _ in range(150):
        res = cdp.eval_js("""(() => {
            const c = document.getElementById('tileScreen');
            const d = c.getContext('2d').getImageData(0, 0, 64, 64).data;
            let fg = 0, bg = 0, other = 0;
            for (let i = 0; i < d.length; i += 4) {
                if (d[i] === 0xff && d[i+1] === 0x22 && d[i+2] === 0x44) fg++;
                else if (d[i] === 0x11 && d[i+1] === 0x88 && d[i+2] === 0xee) bg++;
                else other++;
            }
            return { fg, bg, other };
        })()""")
        if res and res["fg"] > 0 and res["bg"] > 0 and res["other"] == 0:
            saw_fg = True
            saw_bg = True
            break
        time.sleep(0.01)
    assert saw_fg and saw_bg, f"Textured zlib pattern not lossless: {res}"
    after_bytes = http_get_json(f"http://127.0.0.1:{port}/api/status")["tileBytesSent"]
    assert after_bytes > before_bytes, (before_bytes, after_bytes)
    print(f"PASS: MP-02/MP-03 textured zlib L2 + DecompressionStream('deflate') lossless exact (fg={res['fg']} bg={res['bg']} other=0, wire={after_bytes - before_bytes}B)")

    # Verify static idle sends 0 frames over 1.2s
    s0 = http_get_json(f"http://127.0.0.1:{port}/api/status")
    time.sleep(1.2)
    s1 = http_get_json(f"http://127.0.0.1:{port}/api/status")
    delta_f = s1["tileFramesSent"] - s0["tileFramesSent"]
    assert delta_f == 0, f"Expected 0 static frames, got {delta_f}"
    print(f"PASS: MP-05 connected static idle emitted 0 frames over 1.2s (tileFramesSent={s1['tileFramesSent']})")

    # Verify zoom geometry alignment on #tileScreen
    rect_ok = cdp.eval_js("""(() => {
        const c = document.getElementById('tileScreen');
        const r = c.getBoundingClientRect();
        return { w: Math.round(r.width), h: Math.round(r.height) };
    })()""")
    assert rect_ok["w"] > 100 and rect_ok["h"] > 100, rect_ok
    print(f"PASS: MP-03 tileScreen layout rect aligned ({rect_ok['w']}x{rect_ok['h']})")

    # MF-01: Adversarial corrupt TRTF packets in Chrome DecompressionStream (0 crashes, self-heal)
    mf01 = cdp.eval_js("""(async () => {
        const { createTileRenderer } = await import('/tiles.js');
        const cv = document.createElement('canvas');
        let kfReqs = 0;
        const sent = [];
        const fakeCh = {
            readyState: 'open',
            binaryType: 'arraybuffer',
            addEventListener() {},
            removeEventListener() {},
            send(d) { sent.push(d); }
        };
        const r = createTileRenderer({
            canvas: cv,
            channel: fakeCh,
            onRequestKeyframe: () => { kfReqs++; },
        });
        // 1) Truncated 8-byte buffer
        await r.enqueue(new ArrayBuffer(8));
        // 2) Bad magic 24-byte header
        const badMagic = new ArrayBuffer(24);
        new DataView(badMagic).setUint32(0, 0xDEADBEEF, true);
        await r.enqueue(badMagic);
        // 3) Valid header with corrupt zlib payload
        const badZlib = new ArrayBuffer(24 + 12 + 4);
        const dv = new DataView(badZlib);
        dv.setUint32(0, 0x46545254, true); // TRTF
        dv.setUint8(4, 1); // version
        dv.setUint8(5, 3); // KEYFRAME | LAST_PKT
        dv.setUint16(6, 64, true); dv.setUint16(8, 64, true); // frame_w, frame_h
        dv.setUint16(10, 1, true); // tile_count
        dv.setUint32(12, 1, true); // frame_seq
        dv.setUint16(16, 0, true); dv.setUint16(18, 1, true); // pkt_idx, pkt_cnt
        dv.setUint32(20, 4, true); // zlib_len
        // tile 0: RAW 2x2
        dv.setUint16(24, 0, true); dv.setUint16(26, 0, true);
        dv.setUint16(28, 2, true); dv.setUint16(30, 2, true);
        dv.setUint8(32, 0); // TR_TILE_RAW
        dv.setUint32(36, 0x11223344, true); // bogus zlib
        await r.enqueue(badZlib);
        // 4) Valid solid-fill keyframe -> self-heals!
        const good = new ArrayBuffer(24 + 12);
        const gdv = new DataView(good);
        gdv.setUint32(0, 0x46545254, true);
        gdv.setUint8(4, 1); gdv.setUint8(5, 3);
        gdv.setUint16(6, 64, true); gdv.setUint16(8, 64, true);
        gdv.setUint16(10, 1, true);
        gdv.setUint32(12, 2, true);
        gdv.setUint16(16, 0, true); gdv.setUint16(18, 1, true);
        gdv.setUint32(20, 0, true);
        gdv.setUint16(24, 0, true); gdv.setUint16(26, 0, true);
        gdv.setUint16(28, 64, true); gdv.setUint16(30, 64, true);
        gdv.setUint8(32, 1); gdv.setUint8(33, 77); gdv.setUint8(34, 88); gdv.setUint8(35, 99);
        await r.enqueue(good);
        const px = Array.from(cv.getContext('2d').getImageData(10, 10, 1, 1).data);
        r.destroy();
        return { kfReqs, frames: r.framesRendered, tackCount: sent.length, px };
    })()""")
    assert mf01["kfReqs"] >= 1, mf01
    assert mf01["frames"] == 1, mf01
    assert mf01["tackCount"] == 1, mf01
    assert mf01["px"] == [77, 88, 99, 255], mf01
    print(f"PASS: MF-01 corrupt TRTF packets rejected without crash and self-healed ({mf01})")

    # MP-04 / MP-06: Switch to H.264 via localStorage preference and reload
    cdp.eval_js("localStorage.setItem('tr.streamMode', 'h264'); location.reload();")
    h264_ok = None
    for _ in range(100):
        try:
            st = cdp.eval_js("""(() => {
                const v = document.getElementById('screen');
                const c = document.getElementById('tileScreen');
                const stage = document.getElementById('stage');
                if (!v || !c || !stage) return null;
                return {
                    tilesActive: stage.classList.contains('tiles-active'),
                    canvasHidden: c.hidden,
                    vw: v.videoWidth,
                    vh: v.videoHeight,
                };
            })()""")
            if st and not st["tilesActive"] and st["canvasHidden"] and st["vw"] == 1280 and st["vh"] == 720:
                h264_ok = st
                break
        except Exception:
            pass
        time.sleep(0.1)
    assert h264_ok, f"H.264 fallback mode did not render video: {st}"
    hst2 = http_get_json(f"http://127.0.0.1:{port}/api/status")
    assert hst2["activeStreamMode"] == "h264", hst2
    assert hst2["sessions"] and hst2["sessions"][0]["encoder"] == "x264", hst2
    print(f"PASS: MP-04/MP-06 runtime switch to H.264 verified (video={h264_ok['vw']}x{h264_ok['vh']}, encoder=x264)")

    # MP-04: Legacy client POST /api/offer WITHOUT streamMode field MUST negotiate h264 even when host default is tiles
    legacy_mode = cdp.eval_js("""(async () => {
        const pc = new RTCPeerConnection({ iceServers: [] });
        pc.createDataChannel('input');
        pc.addTransceiver('video', { direction: 'recvonly' });
        const offer = await pc.createOffer();
        await pc.setLocalDescription(offer);
        const resp = await fetch('/api/offer', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ sdp: pc.localDescription.sdp, displayID: 'DISPLAY1', fps: 30, audio: false })
        });
        const ans = await resp.json();
        pc.close();
        if (ans.sessionID) {
            await fetch('/api/sessions/' + encodeURIComponent(ans.sessionID), { method: 'DELETE' });
        }
        return ans.streamMode;
    })()""")
    assert legacy_mode == "h264", f"Expected legacy offer without streamMode to get h264, got {legacy_mode}"
    print(f"PASS: MP-04 legacy offer without streamMode negotiated '{legacy_mode}' under --stream-mode tiles")

    # Cleanly navigate away so pagehide DELETEs any remaining session
    cdp.eval_js("location.href = 'about:blank'")
finally:
    cdp.close()
PY
  pass "Chrome 159 E2E tile + H.264 + MF-01 suite passed"
  stop_chrome

  # Wait for session teardown & PAUSED_IDLE hibernation after Chrome closes
  HIBERNATED=0
  for _ in $(seq 1 80); do
    ST_AFTER="$(curl -fsS "http://127.0.0.1:${PORT}/api/status")"
    if python3 - "${ST_AFTER}" <<'PY'
import json, sys
s = json.loads(sys.argv[1])
sys.exit(0 if s["media_active"] is False else 1)
PY
    then
      HIBERNATED=1
      break
    fi
    sleep 0.1
  done
  if [[ "${HIBERNATED}" -eq 1 ]]; then
    IDLE_CPU_AFTER="$(measure_cpu_pct "${TRLINUX_PID}" 1.5)"
    echo "INFO: post-disconnect PAUSED_IDLE CPU = ${IDLE_CPU_AFTER}%"
    python3 - "${IDLE_CPU_AFTER}" <<'PY'
import sys
assert float(sys.argv[1]) < 2.0, f"post-disconnect CPU too high: {sys.argv[1]}%"
PY
    pass "MP-05 post-disconnect hibernation verified (media_active=false, CPU=${IDLE_CPU_AFTER}%)"
  else
    fail "MP-05 trlinux did not return to PAUSED_IDLE within 8s after disconnect"
  fi
fi

echo "========================================"
echo "VERIFY_TILE_MODE: ${PASS_CNT} PASS, ${FAIL_CNT} FAIL"
echo "========================================"
[[ "${FAIL_CNT}" -eq 0 ]]
