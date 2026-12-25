#!/usr/bin/env python3
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
import asyncio
import json
import os
import signal
import subprocess
import sys
import time
import urllib.request

import aiohttp
import websockets

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "../.."))
TRLINUX = os.path.join(ROOT, "linux/build/trlinux")
XQPTR = os.path.join(ROOT, "linux/build/xqptr")
for _cand in [XQPTR, "/tmp/dcpeer-run/xqptr", os.path.join(ROOT, "build/xqptr")]:
    if os.path.exists(_cand) and os.access(_cand, os.X_OK):
        XQPTR = _cand
        break
PORT = 18996
DISPLAY = ":91"
TOKEN = "browsertoken1234567890abcdef1234"
STATE = "/tmp/trlinux-browser-e2e.json"
URL = f"http://127.0.0.1:{PORT}/?token={TOKEN}"
CDP_PORT = 9336
PROFILE = "/tmp/trlinux-chrome-profile-browser"

HOOK = r"""
(() => {
  window.__dcs = [];
  const P = window.RTCPeerConnection.prototype;
  const orig = P.createDataChannel;
  P.createDataChannel = function(label, init) {
    const ch = orig.call(this, label, init);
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
host_proc = None
chrome = None


def step(name, ok, detail=""):
    global steps, passed
    steps += 1
    if ok:
        passed += 1
        print(f"[{steps}] PASS {name}{(' :: ' + detail) if detail else ''}")
    else:
        print(f"[{steps}] FAIL {name}{(' :: ' + detail) if detail else ''}")
    return ok


def sh(cmd, timeout=10):
    r = subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=timeout)
    return r.returncode, r.stdout, r.stderr


def http_json(url, timeout=5):
    req = urllib.request.Request(url)
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode("utf-8"))


def cleanup():
    global host_proc, chrome
    try:
        if chrome and chrome.poll() is None:
            chrome.terminate()
            try:
                chrome.wait(timeout=3)
            except Exception:
                chrome.kill()
    except Exception:
        pass
    try:
        if os.path.exists(STATE):
            subprocess.run([TRLINUX, "stop", "--json", "--state", STATE],
                           capture_output=True, text=True, timeout=10)
    except Exception:
        pass
    try:
        if host_proc and host_proc.poll() is None:
            host_proc.terminate()
            try:
                host_proc.wait(timeout=3)
            except Exception:
                host_proc.kill()
    except Exception:
        pass
    # best-effort residue cleanup
    try:
        subprocess.run(["pkill", "-f", f"Xvfb {DISPLAY}"], capture_output=True, text=True, timeout=3)
    except Exception:
        pass


async def cdp_call(ws, mid, method, params=None):
    await ws.send(json.dumps({"id": mid, "method": method, "params": params or {}}))
    while True:
        msg = json.loads(await ws.recv())
        if msg.get("id") == mid:
            return msg


async def cdp_eval(ws, mid_holder, expr):
    mid_holder[0] += 1
    r = await cdp_call(ws, mid_holder[0], "Runtime.evaluate",
                       {"expression": expr, "returnByValue": True, "awaitPromise": True})
    return r.get("result", {}).get("result", {}).get("value")


async def run():
    global host_proc, chrome
    # preflight
    if not os.path.exists(TRLINUX):
        print("MISSING trlinux", TRLINUX)
        return 1
    if not os.path.exists(XQPTR):
        print("MISSING xqptr", XQPTR)
        return 1
    # clean stale
    if os.path.exists(STATE):
        subprocess.run([TRLINUX, "stop", "--json", "--state", STATE], capture_output=True, text=True, timeout=10)
        try:
            os.unlink(STATE)
        except Exception:
            pass
    # kill stale Xvfb/display conflicts best-effort
    subprocess.run(["pkill", "-f", f"Xvfb {DISPLAY}"], capture_output=True, text=True, timeout=3)
    time.sleep(0.2)

    # start host
    start_cmd = [TRLINUX, "start", "--json", "--port", str(PORT), "--bind", "127.0.0.1",
                 "--display", DISPLAY, "--web-root", os.path.join(ROOT, "web"),
                 "--state", STATE, "--token", TOKEN]
    host_proc = subprocess.run(start_cmd, capture_output=True, text=True, timeout=30)
    print("START_RC=" + str(host_proc.returncode))
    print("START_OUT=" + (host_proc.stdout.strip() or host_proc.stderr.strip())[:400])
    try:
        start_json = json.loads(host_proc.stdout.strip())
    except Exception:
        start_json = {}
    ok = start_json.get("ok") is True and start_json.get("running") is True
    if not step("host start", ok, f"pid={start_json.get('pid')} port={start_json.get('port')}"):
        return 1
    try:
        xauth = json.load(open(STATE)).get("xauthority", "")
        if xauth:
            os.environ["XAUTHORITY"] = xauth
    except Exception:
        pass

    # wait for status
    status = None
    for _ in range(30):
        try:
            status = http_json(f"http://127.0.0.1:{PORT}/api/status?token={TOKEN}")
            if status.get("ok"):
                break
        except Exception:
            time.sleep(0.2)
    ok = bool(status and status.get("ok") and status.get("screenRecording") is True and status.get("platform") == "linux")
    step("status web shape", ok, f"platform={status.get('platform') if status else None} screenRecording={status.get('screenRecording') if status else None} displays={len(status.get('displays',[])) if status else None}")

    # launch chromium
    chrome_bin = None
    for name in ["chromium", "chromium-browser", "google-chrome", "google-chrome-stable"]:
        p = subprocess.run(["which", name], capture_output=True, text=True)
        if p.returncode == 0 and p.stdout.strip():
            chrome_bin = p.stdout.strip().splitlines()[0]
            break
    if not chrome_bin:
        step("chromium found", False, "no chromium binary")
        return 1
    step("chromium found", True, chrome_bin)

    subprocess.run(["rm", "-rf", PROFILE], capture_output=True)
    chrome = subprocess.Popen(
        [chrome_bin, "--headless=new", "--no-sandbox", "--disable-gpu",
         "--autoplay-policy=no-user-gesture-required",
         "--disable-background-timer-throttling",
         f"--remote-debugging-port={CDP_PORT}",
         f"--user-data-dir={PROFILE}", "about:blank"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    await asyncio.sleep(3)
    # get page target ws url
    ws_url = None
    async with aiohttp.ClientSession() as s:
        for _ in range(20):
            try:
                async with s.put(f"http://127.0.0.1:{CDP_PORT}/json/new?about:blank") as r:
                    tgt = await r.json()
                    ws_url = tgt.get("webSocketDebuggerUrl")
                    if ws_url:
                        break
            except Exception:
                await asyncio.sleep(0.3)
        if not ws_url:
            # fallback to version endpoint
            try:
                async with s.get(f"http://127.0.0.1:{CDP_PORT}/json/version") as r:
                    v = await r.json()
                    ws_url = v.get("webSocketDebuggerUrl")
            except Exception:
                pass
    if not ws_url:
        step("cdp connect", False, "no websocket url")
        return 1

    mid = [0]
    async with websockets.connect(ws_url, max_size=50000000) as ws:
        await cdp_call(ws, 900001, "Page.enable")
        await cdp_call(ws, 900002, "Runtime.enable")
        mid[0] = 900002
        await cdp_call(ws, 900003, "Page.addScriptToEvaluateOnNewDocument", {"source": HOOK})
        await cdp_call(ws, 900004, "Page.navigate", {"url": URL})

        # wait for connection / video
        connected = False
        last_state = None
        for i in range(60):
            await asyncio.sleep(0.5)
            dcs = await cdp_eval(ws, mid, "JSON.stringify((window.__dcs||[]).map(c=>({label:c.label,state:c.readyState})))")
            v = await cdp_eval(ws, mid, """(()=>{const v=document.querySelector('video'); if(!v) return 'no-video'; return JSON.stringify({w:v.videoWidth,h:v.videoHeight,rs:v.readyState,paused:v.paused,ct:v.currentTime,muted:v.muted,src:!!v.srcObject});})()""")
            txt = await cdp_eval(ws, mid, "(()=>{const e=document.getElementById('connection'); const ov=e && !e.hidden; const t=document.getElementById('connectionTitle'); return JSON.stringify({overlay:ov,title:t?t.textContent:'',body:(document.body.innerText||'').slice(0,220)});})()")
            last_state = (dcs, v, txt)
            try:
                dc_list = json.loads(dcs) if dcs else []
            except Exception:
                dc_list = []
            labels_open = {d['label'] for d in dc_list if d.get('state') == 'open'}
            try:
                vj = json.loads(v) if v and v != 'no-video' else {}
            except Exception:
                vj = {}
            if ('input' in labels_open and 'mouse' in labels_open and vj.get('w') == 1920 and vj.get('h') == 1080 and vj.get('rs', 0) >= 2):
                connected = True
                break
        print("LAST_DCS=" + str(last_state[0]))
        print("LAST_VIDEO=" + str(last_state[1]))
        print("LAST_PAGE=" + str(last_state[2])[:500])

        try:
            page = json.loads(last_state[2]) if last_state and last_state[2] else {}
        except Exception:
            page = {}
        overlay = bool(page.get('overlay'))
        body = page.get('body', '')
        no_connect_error = (not overlay) and ("Couldn't connect" not in body) and ("couldn't connect" not in body.lower()[:200])
        has_ui = ('Display' in body) or ('Stream' in body) or ('display' in body.lower())
        step("page loaded no error overlay", no_connect_error and has_ui, f"overlay={overlay} has_ui={has_ui}")

        try:
            dc_list = json.loads(last_state[0]) if last_state and last_state[0] else []
        except Exception:
            dc_list = []
        labels_open = {d['label'] for d in dc_list if d.get('state') == 'open'}
        step("datachannels input+mouse open", ('input' in labels_open and 'mouse' in labels_open), f"dcs={last_state[0]}")

        try:
            vj = json.loads(last_state[1]) if last_state and last_state[1] and last_state[1] != 'no-video' else {}
        except Exception:
            vj = {}
        step("video 1920x1080 readyState>=2", (vj.get('w') == 1920 and vj.get('h') == 1080 and vj.get('rs', 0) >= 2), f"video={last_state[1]}")

        # status check framesEncoded increasing
        st1 = http_json(f"http://127.0.0.1:{PORT}/api/status?token={TOKEN}")
        sess1 = st1.get('sessions', [])
        s1 = sess1[0] if sess1 else {}
        fe1 = int(s1.get('framesEncoded', 0))
        conn1 = s1.get('connectionState')
        await asyncio.sleep(1.5)
        st2 = http_json(f"http://127.0.0.1:{PORT}/api/status?token={TOKEN}")
        sess2 = st2.get('sessions', [])
        s2 = sess2[0] if sess2 else {}
        fe2 = int(s2.get('framesEncoded', 0))
        conn2 = s2.get('connectionState')
        step("status session connected framesEncoded increasing", (bool(sess1) and conn2 in ('connected','connecting') and fe2 > fe1), f"conn1={conn1} conn2={conn2} fe1={fe1} fe2={fe2}")

        # dispatch pointer move through viewer input pipeline
        # Target 30%,40% of the actual video content area (object-fit contain)
        move_result = await cdp_eval(ws, mid, r"""
(()=>{ 
  const stage = document.getElementById('stage') || document.querySelector('.stage') || document.querySelector('main');
  const v = document.getElementById('screen') || document.querySelector('video');
  if(!stage || !v) return JSON.stringify({ok:false,reason:'no-stage-or-video'});
  const r = v.getBoundingClientRect();
  const vw = v.videoWidth || r.width;
  const vh = v.videoHeight || r.height;
  const sc = Math.min(r.width / vw, r.height / vh);
  const dw = vw * sc;
  const dh = vh * sc;
  const left = r.left + (r.width - dw) / 2;
  const top = r.top + (r.height - dh) / 2;
  const x = left + dw * 0.30;
  const y = top + dh * 0.40;
  const opts = {bubbles:true,cancelable:true,clientX:x,clientY:y,screenX:x,screenY:y,button:0,buttons:0,view:window};
  stage.dispatchEvent(new MouseEvent('mousemove', opts));
  window.dispatchEvent(new MouseEvent('mousemove', opts));
  try {
    const popts = {bubbles:true,cancelable:true,clientX:x,clientY:y,screenX:x,screenY:y,button:0,buttons:0,pointerId:1,pointerType:'mouse',isPrimary:true,view:window};
    stage.dispatchEvent(new PointerEvent('pointermove', popts));
  } catch(e) {}
  return JSON.stringify({ok:true,x:x,y:y,videoW:vw,videoH:vh,dispW:dw,dispH:dh,left:left,top:top});
})()
""")
        print("MOVE_DISPATCH=" + str(move_result))
        # give it a moment to flow
        await asyncio.sleep(0.8)
        # read back pointer from host Xvfb
        rc, out, err = sh(f"{XQPTR} {DISPLAY}", timeout=5)
        ptr = out.strip()
        print("XQPTR=" + ptr + (" ERR=" + err.strip() if err.strip() else ""))
        px = py = -999
        try:
            parts = ptr.split()
            px, py = int(parts[0]), int(parts[1])
        except Exception:
            pass
        # expected (576,432) +/-4
        ok = (abs(px - 576) <= 4 and abs(py - 432) <= 4)
        step("pointer move reaches (576,432)+/-4", ok, f"got=({px},{py}) expected=(576,432)")

        # also report any page errors
        page_err = await cdp_eval(ws, mid, "JSON.stringify((window.__pageErrors||[]).slice(0,5))")
        print("PAGE_ERRORS=" + str(page_err))

    # stop host
    stop = subprocess.run([TRLINUX, "stop", "--json", "--state", STATE], capture_output=True, text=True, timeout=15)
    print("STOP=" + stop.stdout.strip())
    time.sleep(0.5)
    # residue checks
    rc1 = subprocess.run(["pgrep", "-af", f"trlinux.*{PORT}"], capture_output=True, text=True)
    rc2 = subprocess.run(["pgrep", "-af", f"Xvfb {DISPLAY}"], capture_output=True, text=True)
    stale_state = os.path.exists(STATE)
    no_residue = (rc1.returncode != 0) and (rc2.returncode != 0) and (not stale_state)
    step("stop no residue", no_residue, f"trlinux_proc={rc1.returncode==0} xvfb={rc2.returncode==0} state_exists={stale_state}")

    print(f"BROWSER-E2E: {passed}/{steps}")
    return 0 if passed == steps else 1


if __name__ == "__main__":
    try:
        sys.exit(asyncio.run(run()))
    finally:
        cleanup()
