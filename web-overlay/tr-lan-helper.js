/*
 * tr-lan-helper.js - Non-invasive LAN enhancement overlay for TailRemote web viewer.
 *
 * Solves two real-world gaps on LAN (HTTP) & desktop/mobile browsers without
 * modifying upstream app.js / input.js:
 *   1. Desktop & Mobile Chinese IME bar: captures local IME composition and
 *      sends { type: "text", text } directly over the active WebRTC "input"
 *      DataChannel (works on both Windows and Linux hosts).
 *   2. Plain-HTTP Clipboard fallback drawer: when navigator.clipboard is
 *      unavailable (non-HTTPS overlay address), allows one-tap pull from
 *      GET /api/clipboard (with execCommand('copy') fallback) and push to
 *      POST /api/clipboard.
 *
 * Hotkey on desktop: Alt+I toggles the helper drawer.
 */
(() => {
  'use strict';

  // 1) Hook RTCPeerConnection.prototype.createDataChannel to observe the active "input" channel.
  let activeInputDC = null;
  const origCreateDC = window.RTCPeerConnection && window.RTCPeerConnection.prototype.createDataChannel;
  if (origCreateDC) {
    window.RTCPeerConnection.prototype.createDataChannel = function (label, options) {
      const dc = origCreateDC.call(this, label, options);
      if (label === 'input') {
        activeInputDC = dc;
        dc.addEventListener('close', () => {
          if (activeInputDC === dc) activeInputDC = null;
        });
      }
      return dc;
    };
  }

  function sendRemoteText(text) {
    if (!text) return false;
    if (!activeInputDC || activeInputDC.readyState !== 'open') return false;
    // Chunk at 512 chars to stay well within SCTP message limits for UTF-8 CJK.
    for (let i = 0; i < text.length; i += 512) {
      const chunk = text.slice(i, i + 512);
      activeInputDC.send(JSON.stringify({ type: 'text', text: chunk }));
    }
    return true;
  }

  // 2) Build a compact floating button + drawer (shadow DOM isolated from upstream CSS).
  function mountUI() {
    if (document.getElementById('tr-lan-helper-host')) return;
    const host = document.createElement('div');
    host.id = 'tr-lan-helper-host';
    host.style.cssText = 'position:fixed;right:12px;bottom:14px;z-index:2147483640;font-family:system-ui,-apple-system,sans-serif;';
    const shadow = host.attachShadow({ mode: 'open' });

    shadow.innerHTML = `
      <style>
        * { box-sizing: border-box; }
        .pill {
          background: rgba(18, 24, 38, 0.86);
          color: #f3f6fc;
          border: 1px solid rgba(255,255,255,0.22);
          border-radius: 999px;
          padding: 7px 13px;
          font-size: 13px;
          font-weight: 600;
          cursor: pointer;
          backdrop-filter: blur(8px);
          box-shadow: 0 4px 14px rgba(0,0,0,0.35);
          user-select: none;
        }
        .pill:hover { background: rgba(34, 46, 72, 0.95); }
        .drawer {
          display: none;
          width: min(360px, calc(100vw - 24px));
          margin-bottom: 8px;
          background: rgba(15, 20, 32, 0.95);
          color: #eef2ff;
          border: 1px solid rgba(255,255,255,0.18);
          border-radius: 12px;
          padding: 12px;
          box-shadow: 0 10px 30px rgba(0,0,0,0.48);
          backdrop-filter: blur(10px);
        }
        .drawer.open { display: block; }
        .hdr { display: flex; justify-content: space-between; align-items: center; margin-bottom: 8px; font-size: 13px; font-weight: 600; }
        .close { background: none; border: none; color: #9aa7c7; font-size: 18px; cursor: pointer; padding: 0 4px; }
        .tabs { display: flex; gap: 6px; margin-bottom: 8px; }
        .tab {
          flex: 1; padding: 6px 8px; border-radius: 8px; border: 1px solid rgba(255,255,255,0.14);
          background: rgba(255,255,255,0.06); color: #cbd5e1; font-size: 12px; cursor: pointer;
        }
        .tab.active { background: #2563eb; color: #fff; border-color: #3b82f6; }
        textarea {
          width: 100%; min-height: 76px; resize: vertical; border-radius: 8px;
          border: 1px solid rgba(255,255,255,0.2); background: rgba(0,0,0,0.35);
          color: #fff; padding: 8px; font-size: 14px; line-height: 1.4;
        }
        .row { display: flex; gap: 6px; margin-top: 8px; flex-wrap: wrap; }
        .btn {
          flex: 1; padding: 7px 10px; border-radius: 8px; border: none;
          background: #2563eb; color: #fff; font-size: 12px; font-weight: 600; cursor: pointer;
        }
        .btn.sec { background: rgba(255,255,255,0.12); color: #e2e8f0; }
        .btn:active { opacity: 0.85; }
        .msg { margin-top: 6px; font-size: 11px; color: #93c5fd; min-height: 15px; }
        .panel { display: none; }
        .panel.active { display: block; }
      </style>
      <div class="drawer" id="drawer">
        <div class="hdr">
          <span>IME &amp; Clipboard Helper (Alt+I)</span>
          <button class="close" id="closeBtn" title="Close">&times;</button>
        </div>
        <div class="tabs">
          <button class="tab active" data-tab="ime">IME Text</button>
          <button class="tab" data-tab="clip">Clipboard</button>
        </div>
        <div class="panel active" id="panel-ime">
          <textarea id="imeBox" placeholder="Type Chinese/English here; press Enter to send (Shift+Enter for newline)..."></textarea>
          <div class="row">
            <button class="btn" id="sendImeBtn">Send Text</button>
            <button class="btn sec" id="clearImeBtn">Clear</button>
          </div>
          <div class="msg" id="imeMsg"></div>
        </div>
        <div class="panel" id="panel-clip">
          <textarea id="clipBox" placeholder="Remote clipboard text (works over plain HTTP)..."></textarea>
          <div class="row">
            <button class="btn sec" id="pullClipBtn">Pull Remote</button>
            <button class="btn sec" id="copyLocalBtn">Copy Local</button>
            <button class="btn" id="pushClipBtn">Push Remote</button>
          </div>
          <div class="msg" id="clipMsg"></div>
        </div>
      </div>
      <div style="text-align:right;">
        <button class="pill" id="toggleBtn" title="Chinese IME & Clipboard (Alt+I)">IME / Clip</button>
      </div>
    `;

    document.body.appendChild(host);

    const drawer = shadow.getElementById('drawer');
    const toggleBtn = shadow.getElementById('toggleBtn');
    const closeBtn = shadow.getElementById('closeBtn');
    const imeBox = shadow.getElementById('imeBox');
    const imeMsg = shadow.getElementById('imeMsg');
    const clipBox = shadow.getElementById('clipBox');
    const clipMsg = shadow.getElementById('clipMsg');

    // Prevent remote desktop stage from stealing keystrokes while typing in helper.
    host.addEventListener('keydown', (e) => e.stopPropagation());
    host.addEventListener('keyup', (e) => e.stopPropagation());
    host.addEventListener('keypress', (e) => e.stopPropagation());

    let isComposing = false;
    imeBox.addEventListener('compositionstart', () => { isComposing = true; });
    imeBox.addEventListener('compositionend', () => { isComposing = false; });

    function setOpen(open) {
      drawer.classList.toggle('open', open);
      if (open) {
        const activeTab = shadow.querySelector('.tab.active')?.dataset.tab;
        setTimeout(() => (activeTab === 'clip' ? clipBox : imeBox).focus(), 20);
      } else {
        const stage = document.getElementById('stage');
        if (stage) stage.focus({ preventScroll: true });
      }
    }

    toggleBtn.addEventListener('click', () => setOpen(!drawer.classList.contains('open')));
    closeBtn.addEventListener('click', () => setOpen(false));

    window.addEventListener('keydown', (e) => {
      if (e.altKey && !e.ctrlKey && !e.metaKey && e.code === 'KeyI') {
        e.preventDefault();
        e.stopPropagation();
        setOpen(!drawer.classList.contains('open'));
      }
    }, true);

    shadow.querySelectorAll('.tab').forEach((btn) => {
      btn.addEventListener('click', () => {
        shadow.querySelectorAll('.tab').forEach((b) => b.classList.remove('active'));
        shadow.querySelectorAll('.panel').forEach((p) => p.classList.remove('active'));
        btn.classList.add('active');
        shadow.getElementById('panel-' + btn.dataset.tab).classList.add('active');
      });
    });

    function flushIme() {
      const val = imeBox.value;
      if (!val) return;
      if (sendRemoteText(val)) {
        imeMsg.textContent = 'Sent ' + val.length + ' chars.';
        imeBox.value = '';
      } else {
        imeMsg.textContent = 'DataChannel not connected yet.';
      }
    }

    shadow.getElementById('sendImeBtn').addEventListener('click', flushIme);
    shadow.getElementById('clearImeBtn').addEventListener('click', () => { imeBox.value = ''; imeMsg.textContent = ''; });
    imeBox.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' && !e.shiftKey && !isComposing && !e.isComposing && e.keyCode !== 229) {
        e.preventDefault();
        flushIme();
      }
    });

    shadow.getElementById('pullClipBtn').addEventListener('click', async () => {
      clipMsg.textContent = 'Reading remote clipboard...';
      try {
        const res = await fetch('/api/clipboard', { cache: 'no-store' });
        const data = await res.json();
        if (!res.ok) throw new Error(data.error || ('HTTP ' + res.status));
        clipBox.value = data.text || '';
        clipMsg.textContent = 'Pulled ' + (clipBox.value.length) + ' chars.';
      } catch (err) {
        clipMsg.textContent = 'Pull failed: ' + err.message;
      }
    });

    shadow.getElementById('copyLocalBtn').addEventListener('click', async () => {
      const text = clipBox.value;
      if (!text) { clipMsg.textContent = 'Nothing to copy.'; return; }
      try {
        if (navigator.clipboard && navigator.clipboard.writeText) {
          await navigator.clipboard.writeText(text);
          clipMsg.textContent = 'Copied via Clipboard API.';
          return;
        }
      } catch (_) {}
      // Plain-HTTP fallback: select + execCommand('copy')
      clipBox.focus();
      clipBox.select();
      const ok = document.execCommand && document.execCommand('copy');
      clipMsg.textContent = ok ? 'Copied (HTTP fallback).' : 'Select text and copy manually.';
    });

    shadow.getElementById('pushClipBtn').addEventListener('click', async () => {
      const text = clipBox.value;
      clipMsg.textContent = 'Pushing to remote clipboard...';
      try {
        const res = await fetch('/api/clipboard', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ text }),
        });
        const data = await res.json();
        if (!res.ok) throw new Error(data.error || ('HTTP ' + res.status));
        clipMsg.textContent = 'Pushed ' + text.length + ' chars to remote.';
      } catch (err) {
        clipMsg.textContent = 'Push failed: ' + err.message;
      }
    });
  }

  // The remote desktop has its own smaller pointer.  Hide the local client
  // cursor over the remote surface without changing any rendered remote
  // cursor.  This applies on every host platform, including Linux.
  const st = document.createElement('style');
  st.textContent = '#stage, #stage * { cursor: none !important; }';
  document.head.appendChild(st);

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', mountUI);
  } else {
    mountUI();
  }
})();
