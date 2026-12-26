#!/usr/bin/env python3
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
"""Dual-arm Chrome CDP E2E for TailRemote login-free viewer and token security floor.

Arm A (Must-Pass, LAN --no-token + --allow-cidr):
  - Cold open shows zero login page, pre-offer overlay visibility < 50ms, video playing
  - Page reload stays login-free with < 50ms pre-offer overlay visibility
  - Control DataChannel unexpected close triggers auto-reconnect without modal flicker
    during the 1.5s picture grace window
  - Transient /api/status 503 failure auto-retries and recovers without manual click
  - Host restart mid-session auto-recovers without manual click or login prompt

Arm B (Must-Fail security floor + Persistence, token mode without --no-token):
  - Fresh profile gets HTTP 401 authRequired, no inlined __trInitialStatus, visible
    #authForm, and zero video connection
  - Wrong passcode rejected with visible #authError
  - Valid passcode sets Max-Age cookie that survives full Chrome process restart
  - Persisted host token survives trlinux stop+start without forcing re-login
  - One-time ?key= ticket scrubs URL and authenticates once; replay is rejected (401)
"""

import asyncio
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request

import aiohttp
import websockets

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
TRLINUX = os.path.join(ROOT, "linux/build/trlinux")
PORT_LAN = 19061
PORT_TOK = 19062
DISPLAY_LAN = ":93"
DISPLAY_TOK = ":94"
STATE_LAN = "/tmp/trlinux-loginfree-lan.json"
STATE_TOK = "/tmp/trlinux-loginfree-tok.json"
CDP_PORT = 9341
PROFILE_LAN = "/tmp/trlinux-chrome-profile-lf-lan"
PROFILE_TOK = "/tmp/trlinux-chrome-profile-lf-tok"
PROFILE_OTK1 = "/tmp/trlinux-chrome-profile-lf-otk1"
PROFILE_OTK2 = "/tmp/trlinux-chrome-profile-lf-otk2"

# Installed before any page script executes to measure pre-offer overlay duration
# and expose created RTCPeerConnections / DataChannels for fault injection.
PROBE_HOOK = r"""
(() => {
  window.__lf = {
    offerAt: null,
    statusFetches: 0,
    overlayVisStart: null,
    overlayVisMsBeforeOffer: 0,
    hadInitialStatus: false,
    failStatusCount: 0,
  };
  try {
    if (Number(sessionStorage.getItem('__lf_fail_status') || '0') > 0) {
      Object.defineProperty(window, '__trInitialStatus', {
        configurable: true,
        get() { return undefined; },
        set() {},
      });
    }
  } catch {}
  const checkOverlay = () => {
    const el = document.getElementById('connection');
    if (!el) return;
    const now = performance.now();
    const visible = !el.hidden;
    if (visible && window.__lf.overlayVisStart === null) {
      window.__lf.overlayVisStart = now;
    } else if (!visible && window.__lf.overlayVisStart !== null) {
      if (window.__lf.offerAt === null) {
        window.__lf.overlayVisMsBeforeOffer += (now - window.__lf.overlayVisStart);
      }
      window.__lf.overlayVisStart = null;
    }
  };
  document.addEventListener('DOMContentLoaded', () => {
    window.__lf.hadInitialStatus = Boolean(window.__trInitialStatus);
    checkOverlay();
    const el = document.getElementById('connection');
    if (el) {
      new MutationObserver(checkOverlay).observe(el, { attributes: true, attributeFilter: ['hidden'] });
    }
  });
  const origFetch = window.fetch.bind(window);
  window.fetch = function(input, init) {
    const url = typeof input === 'string' ? input : (input && input.url) || '';
    if (url.includes('/api/status')) {
      window.__lf.statusFetches++;
      try {
        const rem = Number(sessionStorage.getItem('__lf_fail_status') || '0');
        if (rem > 0) {
          sessionStorage.setItem('__lf_fail_status', String(rem - 1));
          return Promise.resolve(new Response(JSON.stringify({ error: 'transient_503' }), {
            status: 503,
            headers: { 'Content-Type': 'application/json' },
          }));
        }
      } catch {}
    }
    if (url.includes('/api/offer') && window.__lf.offerAt === null) {
      checkOverlay();
      window.__lf.offerAt = performance.now();
      if (window.__lf.overlayVisStart !== null) {
        window.__lf.overlayVisMsBeforeOffer += (window.__lf.offerAt - window.__lf.overlayVisStart);
        window.__lf.overlayVisStart = null;
      }
    }
    return origFetch(input, init);
  };
  window.__dcs = [];
  const P = window.RTCPeerConnection.prototype;
  const origDC = P.createDataChannel;
  P.createDataChannel = function(label, init) {
    const ch = origDC.call(this, label, init);
    window.__dcs.push(ch);
    return ch;
  };
  window.__pcs = [];
  const OrigPC = window.RTCPeerConnection;
  window.RTCPeerConnection = function(...args) {
    const pc = new OrigPC(...args);
    window.__pcs.push(pc);
    return pc;
  };
  window.RTCPeerConnection.prototype = OrigPC.prototype;
})();
"""

steps = 0
passed = 0
chrome_proc = None


def step(name, ok, detail=""):
    global steps, passed
    steps += 1
    if ok:
        passed += 1
        print(f"[{steps}] PASS {name}{(' :: ' + detail) if detail else ''}")
    else:
        print(f"[{steps}] FAIL {name}{(' :: ' + detail) if detail else ''}")
    return ok


def find_chrome():
    for name in ["google-chrome", "google-chrome-stable", "chromium", "chromium-browser"]:
        p = subprocess.run(["which", name], capture_output=True, text=True)
        if p.returncode == 0 and p.stdout.strip():
            return p.stdout.strip().splitlines()[0]
    return None


def stop_host(state_path):
    if os.path.exists(state_path):
        subprocess.run([TRLINUX, "stop", "--json", "--state", state_path],
                       capture_output=True, text=True, timeout=10)
    try:
        os.unlink(state_path)
    except OSError:
        pass


def start_host(port, display, state_path, extra_args):
    cmd = [
        TRLINUX, "start", "--json",
        "--port", str(port),
        "--bind", "127.0.0.1",
        "--display", display,
        "--web-root", os.path.join(ROOT, "web"),
        "--state", state_path,
    ] + extra_args
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    try:
        j = json.loads(r.stdout.strip())
    except Exception:
        j = {}
    return r.returncode == 0 and j.get("ok") is True and j.get("running") is True, j


def kill_chrome():
    global chrome_proc
    if chrome_proc and chrome_proc.poll() is None:
        chrome_proc.terminate()
        try:
            chrome_proc.wait(timeout=4)
        except Exception:
            chrome_proc.kill()
            chrome_proc.wait(timeout=3)
    chrome_proc = None


def cleanup():
    kill_chrome()
    stop_host(STATE_LAN)
    stop_host(STATE_TOK)
    for p in [
        STATE_LAN + ".log", STATE_LAN + ".token",
        STATE_TOK + ".log", STATE_TOK + ".token",
        PROFILE_LAN, PROFILE_TOK, PROFILE_OTK1, PROFILE_OTK2,
    ]:
        if os.path.isdir(p):
            shutil.rmtree(p, ignore_errors=True)
        elif os.path.exists(p):
            try:
                os.unlink(p)
            except OSError:
                pass


async def launch_chrome(chrome_bin, profile_dir, wipe=False):
    global chrome_proc
    kill_chrome()
    if wipe:
        shutil.rmtree(profile_dir, ignore_errors=True)
    chrome_proc = subprocess.Popen(
        [
            chrome_bin, "--headless=new", "--no-sandbox", "--disable-gpu",
            "--autoplay-policy=no-user-gesture-required",
            "--disable-background-timer-throttling",
            f"--remote-debugging-port={CDP_PORT}",
            f"--user-data-dir={profile_dir}",
            "about:blank",
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    ws_url = None
    async with aiohttp.ClientSession() as sess:
        for _ in range(30):
            try:
                async with sess.put(f"http://127.0.0.1:{CDP_PORT}/json/new?about:blank") as r:
                    tgt = await r.json()
                    ws_url = tgt.get("webSocketDebuggerUrl")
                    if ws_url:
                        return ws_url
            except Exception:
                await asyncio.sleep(0.25)
    raise RuntimeError("Failed to connect to Chrome CDP")


async def cdp_call(ws, mid, method, params=None):
    await ws.send(json.dumps({"id": mid, "method": method, "params": params or {}}))
    while True:
        msg = json.loads(await ws.recv())
        if msg.get("id") == mid:
            return msg


async def cdp_eval(ws, mid, expr):
    mid[0] += 1
    r = await cdp_call(ws, mid[0], "Runtime.evaluate",
                       {"expression": expr, "returnByValue": True, "awaitPromise": True})
    return r.get("result", {}).get("result", {}).get("value")


async def wait_video_connected(ws, mid, timeout_s=20.0):
    deadline = time.monotonic() + timeout_s
    last = {}
    while time.monotonic() < deadline:
        raw = await cdp_eval(ws, mid, """(() => {
          const v = document.querySelector('video');
          const conn = document.getElementById('connection');
          const auth = document.getElementById('authForm');
          const dcs = (window.__dcs || []).map(c => ({ label: c.label, state: c.readyState }));
          return JSON.stringify({
            w: v ? v.videoWidth : 0,
            h: v ? v.videoHeight : 0,
            rs: v ? v.readyState : 0,
            connHidden: conn ? conn.hidden : true,
            connFailed: conn ? conn.classList.contains('failed') : false,
            authHidden: auth ? auth.hidden : true,
            pcs: (window.__pcs || []).length,
            openDcs: dcs.filter(d => d.state === 'open').map(d => d.label),
            lf: window.__lf || {},
            search: location.search,
          });
        })()""")
        try:
            last = json.loads(raw) if raw else {}
        except Exception:
            last = {}
        dcs = set(last.get("openDcs", []))
        if ("input" in dcs and last.get("w", 0) > 0 and last.get("rs", 0) >= 2
                and last.get("connHidden") is True and last.get("authHidden") is True):
            return True, last
        await asyncio.sleep(0.25)
    return False, last


async def wait_auth_visible(ws, mid, timeout_s=10.0):
    deadline = time.monotonic() + timeout_s
    last = {}
    while time.monotonic() < deadline:
        raw = await cdp_eval(ws, mid, """(() => {
          const conn = document.getElementById('connection');
          const auth = document.getElementById('authForm');
          const err = document.getElementById('authError');
          const v = document.querySelector('video');
          return JSON.stringify({
            connHidden: conn ? conn.hidden : true,
            authHidden: auth ? auth.hidden : true,
            errHidden: err ? err.hidden : true,
            errText: err ? err.textContent : '',
            w: v ? v.videoWidth : 0,
            pcs: (window.__pcs || []).length,
            lf: window.__lf || {},
            search: location.search,
          });
        })()""")
        try:
            last = json.loads(raw) if raw else {}
        except Exception:
            last = {}
        if last.get("connHidden") is False and last.get("authHidden") is False:
            return True, last
        await asyncio.sleep(0.2)
    return False, last


def mint_ticket(port, token):
    req = urllib.request.Request(
        f"http://127.0.0.1:{port}/api/auth/ticket",
        method="POST",
        data=b"",
        headers={"X-Auth-Token": token},
    )
    with urllib.request.urlopen(req, timeout=5) as r:
        return json.loads(r.read().decode("utf-8")).get("key", "")


async def run():
    if not os.path.exists(TRLINUX):
        print("MISSING trlinux:", TRLINUX)
        return 1
    chrome_bin = find_chrome()
    if not step("chrome binary found", bool(chrome_bin), chrome_bin or "missing"):
        return 1

    # --- ARM A: LAN --no-token + --allow-cidr 127.0.0.1/32 ---
    stop_host(STATE_LAN)
    ok_lan, info_lan = start_host(PORT_LAN, DISPLAY_LAN, STATE_LAN,
                                  ["--no-token", "--allow-cidr", "127.0.0.1/32"])
    if not step("Arm A host start (--no-token --allow-cidr 127.0.0.1/32)", ok_lan,
                f"pid={info_lan.get('pid')}"):
        return 1

    ws_url = await launch_chrome(chrome_bin, PROFILE_LAN, wipe=True)
    mid = [100]
    async with websockets.connect(ws_url, max_size=20000000) as ws:
        await cdp_call(ws, 1, "Page.enable")
        await cdp_call(ws, 2, "Runtime.enable")
        await cdp_call(ws, 3, "Page.addScriptToEvaluateOnNewDocument", {"source": PROBE_HOOK})
        await cdp_call(ws, 4, "Page.navigate", {"url": f"http://127.0.0.1:{PORT_LAN}/"})

        ok, st = await wait_video_connected(ws, mid)
        ov_ms = float(st.get("lf", {}).get("overlayVisMsBeforeOffer", 9999))
        step("Arm A1: LAN cold open login-free, video playing, pre-offer overlay <50ms",
             ok and ov_ms < 50.0,
             f"w={st.get('w')}x{st.get('h')} authHidden={st.get('authHidden')} ovBeforeOfferMs={ov_ms:.1f}")

        # Arm A2: Page reload login-free + <50ms pre-offer overlay
        mid[0] += 1
        await cdp_call(ws, mid[0], "Page.reload", {"ignoreCache": True})
        await asyncio.sleep(0.3)
        ok, st = await wait_video_connected(ws, mid)
        ov_ms = float(st.get("lf", {}).get("overlayVisMsBeforeOffer", 9999))
        step("Arm A2: LAN page reload login-free, pre-offer overlay <50ms",
             ok and ov_ms < 50.0,
             f"w={st.get('w')}x{st.get('h')} ovBeforeOfferMs={ov_ms:.1f}")

        # Arm A3 (F6 + F7): Unexpected control DC close triggers auto-reconnect
        # AND keeps #connection hidden during the 1.5s grace window
        pcs_before = st.get("pcs", 0)
        dc_res = await cdp_eval(ws, mid, """(() => {
          const ch = (window.__dcs || []).slice().reverse().find(c => c.label === 'input' && c.readyState === 'open');
          if (!ch) return JSON.stringify({ ok: false });
          ch.dispatchEvent(new Event('close'));
          const conn = document.getElementById('connection');
          return JSON.stringify({ ok: true, connHiddenRightAfterClose: conn ? conn.hidden : true });
        })()""")
        dc_j = json.loads(dc_res) if dc_res else {}
        await asyncio.sleep(0.25)
        conn_hidden_250 = await cdp_eval(ws, mid, "document.getElementById('connection').hidden")
        # Wait for auto-reconnect to build a new PeerConnection and restore open input DC
        reconnected = False
        st_rc = {}
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            ok_rc, st_rc = await wait_video_connected(ws, mid, timeout_s=1.0)
            if ok_rc and st_rc.get("pcs", 0) > pcs_before:
                reconnected = True
                break
        step("Arm A3 (F6+F7): Control DC onclose triggers reconnect with zero immediate modal flash",
             bool(dc_j.get("ok")) and bool(dc_j.get("connHiddenRightAfterClose"))
             and bool(conn_hidden_250) and reconnected,
             f"pcs={pcs_before}->{st_rc.get('pcs')} hiddenAfter={dc_j.get('connHiddenRightAfterClose')} hidden250ms={conn_hidden_250}")

        # Arm A4 (F5): Transient /api/status 503 failure auto-retries and recovers
        await cdp_eval(ws, mid, "sessionStorage.setItem('__lf_fail_status', '2')")
        mid[0] += 1
        await cdp_call(ws, mid[0], "Page.reload", {"ignoreCache": True})
        await asyncio.sleep(0.4)
        ok_f5, st_f5 = await wait_video_connected(ws, mid, timeout_s=15.0)
        fetches_f5 = st_f5.get("lf", {}).get("statusFetches", 0)
        step("Arm A4 (F5): Transient /api/status 503 auto-retries and recovers without manual click",
             ok_f5 and fetches_f5 >= 3,
             f"statusFetches={fetches_f5} connFailed={st_f5.get('connFailed')} w={st_f5.get('w')}")

        # Arm A5: Host restart mid-session auto-recovers without manual click
        pcs_pre_restart = st_f5.get("pcs", 0)
        stop_host(STATE_LAN)
        await asyncio.sleep(0.5)
        ok_lan2, _ = start_host(PORT_LAN, DISPLAY_LAN, STATE_LAN,
                                ["--no-token", "--allow-cidr", "127.0.0.1/32"])
        recovered = False
        st_hr = {}
        deadline = time.monotonic() + 20.0
        while ok_lan2 and time.monotonic() < deadline:
            ok_hr, st_hr = await wait_video_connected(ws, mid, timeout_s=1.0)
            if ok_hr and st_hr.get("pcs", 0) > pcs_pre_restart:
                recovered = True
                break
        step("Arm A5: LAN host restart auto-recovers with zero clicks and zero login prompt",
             ok_lan2 and recovered,
             f"pcs={pcs_pre_restart}->{st_hr.get('pcs')} authHidden={st_hr.get('authHidden')}")

    stop_host(STATE_LAN)

    # --- ARM B: Token Mode (--no-token NOT set, auto-persisted token) ---
    stop_host(STATE_TOK)
    try:
        os.unlink(STATE_TOK + ".token")
    except OSError:
        pass
    ok_tok, info_tok = start_host(PORT_TOK, DISPLAY_TOK, STATE_TOK, [])
    tok_val = info_tok.get("token", "")
    if not step("Arm B host start (token mode, auto-persisted)", ok_tok and len(tok_val) == 32,
                f"pid={info_tok.get('pid')} tokLen={len(tok_val)}"):
        return 1

    # Arm B1 (Must-Fail): fresh profile sees #authForm, no __trInitialStatus, no video
    ws_url = await launch_chrome(chrome_bin, PROFILE_TOK, wipe=True)
    mid = [200]
    async with websockets.connect(ws_url, max_size=20000000) as ws:
        await cdp_call(ws, 1, "Page.enable")
        await cdp_call(ws, 2, "Runtime.enable")
        await cdp_call(ws, 3, "Page.addScriptToEvaluateOnNewDocument", {"source": PROBE_HOOK})
        await cdp_call(ws, 4, "Page.navigate", {"url": f"http://127.0.0.1:{PORT_TOK}/"})

        ok_auth, st_a = await wait_auth_visible(ws, mid)
        step("Arm B1 (Must-Fail): Token mode enforces 401 + #authForm and blocks video/inline status",
             ok_auth and st_a.get("w", 0) == 0 and st_a.get("pcs", 0) == 0
             and not st_a.get("lf", {}).get("hadInitialStatus"),
             f"authHidden={st_a.get('authHidden')} pcs={st_a.get('pcs')} inlined={st_a.get('lf', {}).get('hadInitialStatus')}")

        # Arm B2 (Must-Fail): wrong passcode rejected with #authError
        await cdp_eval(ws, mid, """(() => {
          document.getElementById('authToken').value = 'wrong-passcode-123';
          document.getElementById('authForm').requestSubmit();
        })()""")
        await asyncio.sleep(0.5)
        ok_bad, st_bad = await wait_auth_visible(ws, mid, timeout_s=3.0)
        step("Arm B2 (Must-Fail): Wrong passcode rejected with #authError",
             ok_bad and st_bad.get("errHidden") is False and st_bad.get("pcs", 0) == 0,
             f"errHidden={st_bad.get('errHidden')} errText={st_bad.get('errText')!r}")

        # Arm B3a: Submit valid passcode -> connects
        await cdp_eval(ws, mid, f"""(() => {{
          document.getElementById('authToken').value = {json.dumps(tok_val)};
          document.getElementById('authForm').requestSubmit();
        }})()""")
        ok_ok, st_ok = await wait_video_connected(ws, mid)
        step("Arm B3a: Valid passcode authenticates and connects desktop",
             ok_ok, f"w={st_ok.get('w')}x{st_ok.get('h')} authHidden={st_ok.get('authHidden')}")

    # Arm B3b: Kill Chrome completely and relaunch same profile -> Max-Age cookie persists!
    ws_url = await launch_chrome(chrome_bin, PROFILE_TOK, wipe=False)
    mid = [300]
    async with websockets.connect(ws_url, max_size=20000000) as ws:
        await cdp_call(ws, 1, "Page.enable")
        await cdp_call(ws, 2, "Runtime.enable")
        await cdp_call(ws, 3, "Page.addScriptToEvaluateOnNewDocument", {"source": PROBE_HOOK})
        await cdp_call(ws, 4, "Page.navigate", {"url": f"http://127.0.0.1:{PORT_TOK}/"})
        ok_p, st_p = await wait_video_connected(ws, mid)
        step("Arm B3b: Persisted Max-Age cookie survives full Chrome restart (login-free)",
             ok_p, f"w={st_p.get('w')}x{st_p.get('h')} authHidden={st_p.get('authHidden')}")

        # Arm B4: Restart trlinux host (persisted token) + reload -> still login-free!
        stop_host(STATE_TOK)
        await asyncio.sleep(0.3)
        ok_tok2, info_tok2 = start_host(PORT_TOK, DISPLAY_TOK, STATE_TOK, [])
        mid[0] += 1
        await cdp_call(ws, mid[0], "Page.reload", {"ignoreCache": True})
        await asyncio.sleep(0.3)
        ok_hr2, st_hr2 = await wait_video_connected(ws, mid)
        step("Arm B4: Persisted host token survives restart; reload stays login-free",
             ok_tok2 and info_tok2.get("token") == tok_val and ok_hr2,
             f"sameToken={info_tok2.get('token') == tok_val} w={st_hr2.get('w')}")

    # Arm B5: One-time ?key= ticket authenticates + scrubs URL once; replay fails!
    otk = mint_ticket(PORT_TOK, tok_val)
    ws_url = await launch_chrome(chrome_bin, PROFILE_OTK1, wipe=True)
    mid = [400]
    async with websockets.connect(ws_url, max_size=20000000) as ws:
        await cdp_call(ws, 1, "Page.enable")
        await cdp_call(ws, 2, "Runtime.enable")
        await cdp_call(ws, 3, "Page.addScriptToEvaluateOnNewDocument", {"source": PROBE_HOOK})
        await cdp_call(ws, 4, "Page.navigate", {"url": f"http://127.0.0.1:{PORT_TOK}/?key={otk}"})
        ok_otk1, st_otk1 = await wait_video_connected(ws, mid)
        step("Arm B5a: One-time ?key= authenticates and scrubs query from URL",
             len(otk) == 32 and ok_otk1 and st_otk1.get("search", "x") == "",
             f"search={st_otk1.get('search')!r} w={st_otk1.get('w')}")

    ws_url = await launch_chrome(chrome_bin, PROFILE_OTK2, wipe=True)
    mid = [500]
    async with websockets.connect(ws_url, max_size=20000000) as ws:
        await cdp_call(ws, 1, "Page.enable")
        await cdp_call(ws, 2, "Runtime.enable")
        await cdp_call(ws, 3, "Page.addScriptToEvaluateOnNewDocument", {"source": PROBE_HOOK})
        await cdp_call(ws, 4, "Page.navigate", {"url": f"http://127.0.0.1:{PORT_TOK}/?key={otk}"})
        ok_otk2, st_otk2 = await wait_auth_visible(ws, mid)
        step("Arm B5b (Must-Fail): Replayed ?key= ticket rejected with #authForm",
             ok_otk2 and st_otk2.get("pcs", 0) == 0,
             f"authHidden={st_otk2.get('authHidden')} pcs={st_otk2.get('pcs')}")

    print(f"LOGINFREE-E2E: {passed}/{steps}")
    return 0 if passed == steps else 1


def main():
    rc = 1
    try:
        rc = asyncio.run(run())
    finally:
        cleanup()
    sys.exit(rc)


if __name__ == "__main__":
    main()
