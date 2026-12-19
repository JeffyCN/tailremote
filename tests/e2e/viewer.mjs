// Run on the viewer Mac using Node 22+ and Chrome:
// node viewer.mjs https://host.example/display/virtual --fixture
// Start the Swift fixture on the host's virtual display before using --fixture.
// Use --audio with a continuous host sound, or HEADED=1 to measure a visible window.
// Use HEADED=1 with --display-mode on /display/virtual to match the viewer's screen and restore it.
// Add --expect-h264 to verify automatic codec selection on a Mac with H.264 support.
import { measureMovie } from './movie-timeline.mjs';
import { createInterface } from 'node:readline';
import assert from 'node:assert/strict';
import { execFileSync, spawn } from 'node:child_process';
import { mkdtemp, rm } from 'node:fs/promises';
import { once } from 'node:events';
import os from 'node:os';
import path from 'node:path';
import { setTimeout as delay } from 'node:timers/promises';

const url = new URL(process.argv[2]);
const fixture = process.argv.includes('--fixture');
const audio = process.argv.includes('--audio');
const movie = process.argv.includes('--movie');
const hover = process.argv.includes('--hover');
const profile = await mkdtemp(path.join(os.tmpdir(), 'tailremote-test-'));
const launchedWindow = process.env.LAUNCH_SERVICES === '1';
const chromePath = process.env.CHROME || '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome';
const flags = [
  ...(process.env.RTC_EVENT_LOG ? ['--webrtc-event-logging='+process.env.RTC_EVENT_LOG] : []),
  '--no-first-run',
  '--no-default-browser-check',
  '--disable-background-timer-throttling',
  ...(movie ? ['--disable-backgrounding-occluded-windows', '--disable-renderer-backgrounding'] : []),
  '--window-size=1280,900',
  '--user-data-dir=' + profile,
];
const startURL = new URL('/settings', url).href;
const window = launchedWindow
  ? await (await import('./chrome-window.mjs')).launchChromeWindow(chromePath, profile, flags, startURL)
  : null;
const chrome = window ? null : spawn(chromePath, [
  ...(process.env.HEADED ? [] : ['--headless=new']), ...flags, '--remote-debugging-pipe', 'about:blank',
], { stdio: ['ignore', 'ignore', 'ignore', 'pipe', 'pipe'] });
const requests = new Map();
let nextID = 0, sessionId;
function receive(raw) {
  const message = JSON.parse(raw);
  const request = requests.get(message.id);
  if (request) {
    requests.delete(message.id);
    message.error ? request.reject(Error(message.error.message)) : request.resolve(message.result);
  }
}
if (window) {
  window.socket.addEventListener('message', ({ data }) => receive(data));
} else {
  let incoming = '';
  chrome.stdio[4].setEncoding('utf8');
  chrome.stdio[4].on('data', (chunk) => {
    incoming += chunk;
    for (let end; (end = incoming.indexOf('\0')) !== -1;) {
      receive(incoming.slice(0, end));
      incoming = incoming.slice(end + 1);
    }
  });
}
function call(method, params = {}, session = sessionId) {
  const id = ++nextID;
  const answer = new Promise((resolve, reject) => requests.set(id, { resolve, reject }));
  const command = JSON.stringify({ id, method, params, sessionId: session || undefined });
  if (window) window.socket.send(command);
  else chrome.stdio[3].write(command + '\0');
  return answer;
}
async function evaluate(expression) {
  const { result, exceptionDetails } = await call('Runtime.evaluate', {
    expression,
    returnByValue: true,
    awaitPromise: true,
  });
  if (exceptionDetails)
    throw Error(exceptionDetails.exception?.description || exceptionDetails.text);
  return result.value;
}
async function until(expression, label) {
  for (let i = 0; i < 80; i++) {
    if (await evaluate(expression)) return;
    await delay(250);
  }
  throw Error(
    'Timed out waiting for ' +
      label +
      ': ' +
      (await evaluate('document.body.innerText')).slice(0, 230),
  );
}
function sampleVideo() {
  const video = document.querySelector('video');
  const canvas = document.createElement('canvas');
  canvas.width = 100;
  canvas.height = 100;
  const context = canvas.getContext('2d');
  context.drawImage(video, 0, 0, 100, 100);
  return [20, 46, 80, 65].map((x) =>
    Array.from(context.getImageData(x, 50, 1, 1).data).slice(0, 3),
  );
}
function uniformRedAtPointer() {
  const video = document.querySelector('video');
  const canvas = document.createElement('canvas');
  canvas.width = canvas.height = 50;
  const context = canvas.getContext('2d');
  context.drawImage(
    video,
    video.videoWidth * 0.2 - 3,
    video.videoHeight * 0.5 - 3,
    50,
    50,
    0,
    0,
    50,
    50,
  );
  const { data } = context.getImageData(0, 0, 50, 50);
  for (let i = 0; i < data.length; i += 4) {
    if (data[i] < 180 || data[i + 1] > 90 || data[i + 2] > 90) return false;
  }
  return true;
}

async function measureDetail() {
  const video = document.querySelector('video');
  const canvas = document.createElement('canvas');
  canvas.width = 256;
  canvas.height = 128;
  const ctx = canvas.getContext('2d', { willReadFrequently: true });
  const scores = [];
  for (let n = 0; n < 24; ++n) {
    await new Promise(resolve => video.requestVideoFrameCallback(resolve));
    ctx.drawImage(video, 0, 0, 256, 128, 0, 0, 256, 128);
    const pixels = ctx.getImageData(0, 0, 256, 128).data;
    const errors = [0, 0];
    for (let y = 0; y < 128; ++y) for (let x = 0; x < 256; ++x) {
      for (let phase = 0; phase < 2; ++phase) {
        const col = (x + phase * 7) % 17;
        const dark = (col === 2 || col === 8 || (y % 13 === 3 && col >= 2 && col <= 8)) && y % 13 < 10;
        const ref = ((dark ? 40 : 215) - 16) * 255 / 219;
        errors[phase] += (pixels[(y * 256 + x) * 4] - ref) ** 2;
      }
    }
    scores.push(10 * Math.log10(255 ** 2 * 256 * 128 / Math.min(...errors)));
  }
  scores.sort((a,b) => a-b);
  return {width: video.videoWidth, height: video.videoHeight, median: scores[12], worst: scores[0]};
}

async function inbound() {
  const stats = await globalThis.testPeer.getStats();
  const values = Array.from(stats.values());
  const v = values.find((x) => x.type === 'inbound-rtp' && x.kind === 'video');
  const a = values.find((x) => x.type === 'inbound-rtp' && x.kind === 'audio');
  const transport = values.find((x) => x.type === 'transport');
  const pair = stats.get(transport?.selectedCandidatePairId);
  const response = await fetch(
    '/api/sessions/' + encodeURIComponent(globalThis.testSession) + '/stats',
  );
  if (!response.ok) throw new Error('Host statistics returned HTTP ' + response.status);
  const sender = await response.json();
  const quality = document.querySelector('video').getVideoPlaybackQuality();
  return {
    sender,
    sessionID: globalThis.testSession,
    ssrc: v?.ssrc,
    firstFrameMs: globalThis.testFirstFrameMs,
    mediaFrames: quality.totalVideoFrames,
    mediaDropped: quality.droppedVideoFrames,
    received: v?.framesReceived,
    frames: v?.framesDecoded,
    drops: v?.framesDropped,
    width: v?.frameWidth,
    height: v?.frameHeight,
    decodeTime: v?.totalDecodeTime,
    jitterBufferDelay: v?.jitterBufferDelay,
    jitterBufferEmittedCount: v?.jitterBufferEmittedCount,
    packetsLost: v?.packetsLost,
    freezeCount: v?.freezeCount,
    totalFreezeDuration: v?.totalFreezesDuration,
    codec: stats.get(v?.codecId)?.mimeType,
    decoder: v?.decoderImplementation,
    powerEfficientDecoder: v?.powerEfficientDecoder,
    remoteAddress: stats.get(pair?.remoteCandidateId)?.address,
    remoteType: stats.get(pair?.remoteCandidateId)?.candidateType,
    transport: stats.get(pair?.remoteCandidateId)?.protocol,
    audioPackets: a?.packetsReceived,
    audioEnergy: a?.totalAudioEnergy,
    audioCodec: stats.get(a?.codecId)?.mimeType,
  };
}
async function measurePresentation() {
  const video = document.querySelector('video');
  const frames = [];
  let id;
  function frame(_, data) {
    frames.push(data);
    id = video.requestVideoFrameCallback(frame);
  }
  id = video.requestVideoFrameCallback(frame);
  await new Promise((resolve) => setTimeout(resolve, 5000));
  video.cancelVideoFrameCallback(id);
  const intervals = {};
  for (const field of ['expectedDisplayTime', 'captureTime', 'receiveTime', 'rtpTimestamp']) {
    const values = frames.map((f) => f[field]).filter(Number.isFinite);
    if (values.length < 2) continue;
    const scale = field === 'rtpTimestamp' ? 90 : 1;
    const gaps = values
      .slice(1)
      .map((n, i) => (n - values[i]) / scale)
      .sort((a, b) => a - b);
    intervals[field] = {
      medianMs: gaps[Math.floor(gaps.length / 2)],
      p95Ms: gaps[Math.floor(gaps.length * 0.95)],
      maxMs: gaps.at(-1),
    };
  }
  return { presented: frames.length, intervals };
}

async function testDesktop() {
  const ready =
    "document.querySelector('video')?.videoWidth > 0 && globalThis.testPeer?.connectionState === 'connected'";
  if (movie) {
    await until("globalThis.testPeer?.connectionState === 'connected' && globalThis.testChannel?.readyState === 'open'", 'WebRTC connection');
  } else {
    await until(ready, 'decoded video');
  }
  if (hover) {
    const { testHover } = await import('./hover-timeline.mjs');
    const lines = createInterface({input:process.stdin});
    try {
      await testHover({ evaluate, until, call, lines, inbound: () => evaluate('(' + inbound + ')()'),
        rounds: Number(process.env.HOVER_ROUNDS || 24) });
    } finally { lines.close(); }
    return;
  }
  if (process.argv.includes('--delete-test-virtual')) {
    const { testVirtualDeletion } = await import('./display-mode.mjs');
    return testVirtualDeletion({ url, evaluate, until, call });
  }
  if (process.argv.includes('--physical-observer')) {
    const original = await evaluate("document.querySelector('video').videoWidth");
    console.log('Secondary viewer ready at',original);
    await until(ready + " && document.querySelector('video').videoWidth !== " + original,'other viewer resized');
    console.log('Secondary viewer resized to',await evaluate("document.querySelector('video').videoWidth"));
    return;
  }
  if (process.argv.includes('--physical-mode')) {
    const {testPhysicalMode} = await import('./windows-display-mode.mjs');
    return testPhysicalMode({url,evaluate,until,call,ready});
  }
  if (process.argv.includes('--display-mode')) {
    const { testDisplayMode } = await import('./display-mode.mjs');
    return testDisplayMode({ url, evaluate, until, call, ready });
  }
  if (movie) {
    if (process.env.HEADED && !window) {
      execFileSync('osascript',['-l','JavaScript','-e',`ObjC.import('AppKit'); $.NSRunningApplication.runningApplicationWithProcessIdentifier(${chrome.pid}).activateWithOptions(3)`]);
      await call('Page.bringToFront');
    }
    await evaluate(`(()=>{
      const focusButton=document.createElement('button');
      focusButton.id='testFocusButton';focusButton.style='position:fixed;left:0;top:0;width:48px;height:48px;z-index:2147483647';
      document.body.append(focusButton);
    })()`);
    for(const type of ['mousePressed','mouseReleased']) {
      await call('Input.dispatchMouseEvent',{type,x:20,y:20,button:'left',clickCount:1});
    }
    await evaluate("document.getElementById('testFocusButton').remove(); document.getElementById('stage').focus()");
    const lines = createInterface({input:process.stdin});
    const systemLoad = [];
    const loadTimer = setInterval(() => {
      const cpu = os.cpus().reduce((sum,c) => {
        for (const [key,value] of Object.entries(c.times)) sum[key]=(sum[key]||0)+value;
        return sum;
      }, {});
      systemLoad.push({timeMs:Date.now(), load:os.loadavg(), cpu, freeMemory:os.freemem()});
    }, 1000);
    console.log('MOVIE_READY');
    try {
      for await (const line of lines) {
        const command=JSON.parse(line);
        if (command.ping) {
          console.log('CLOCK ' + Date.now());
        } else {
          const report = await evaluate('('+measureMovie+')('+JSON.stringify(command)+')');
          report.systemLoad=systemLoad;
          await call('Page.navigate',{url:'about:blank'});
          console.log('MOVIE_RESULT ' + JSON.stringify(report));
          break;
        }
      }
    } finally { clearInterval(loadTimer); lines.close(); }
    return;
  }
  console.log(
    'Browser capabilities:',
    await evaluate(
      "[...new Set(RTCRtpReceiver.getCapabilities('video').codecs.map(c=>c.mimeType))]",
    ),
  );
  if (audio) {
    await call('Runtime.evaluate', {
      expression: "document.getElementById('sound').click()",
      userGesture: true,
    });
    await until(
      "globalThis.testPeer?.connectionState === 'connected' && (" +
        inbound +
        ')().then(s => s.audioPackets > 0)',
      'audio packets',
    );
    await until(ready, 'video with sound enabled');
  }
  if (fixture) {
    await until("globalThis.testChannel?.readyState === 'open'", 'input channel');
    const [left, center, right] = await evaluate('(' + sampleVideo + ')()');
    assert(
      left[0] > 180 && left[2] < 90 && right[2] > 180 && right[0] < 90,
      'Input requires the red/blue fixture on this display',
    );
    const { x, y } = await evaluate(
      "(()=>{const r=document.querySelector('video').getBoundingClientRect();return {x:r.left+r.width/2,y:r.top+r.height/2}})()",
    );
    const target = await evaluate(`({
      foreground:document.hasFocus(),
      target:document.elementFromPoint(${x},${y})?.id,
      focus:document.activeElement?.id,
      center:(${sampleVideo})()[1]
    })`);
    console.log('Click target:', target);
    await call('Input.dispatchMouseEvent', { type: 'mouseMoved', x, y });
    await call('Input.dispatchMouseEvent', {
      type: 'mousePressed',
      x,
      y,
      button: 'left',
      buttons: 1,
      clickCount: 1,
    });
    await call('Input.dispatchMouseEvent', {
      type: 'mouseReleased',
      x,
      y,
      button: 'left',
      clickCount: 1,
    });
    console.log('Key target:', await evaluate('document.activeElement?.id'));
    for (const type of ['keyDown', 'keyUp'])
      await call('Input.dispatchKeyEvent', {
        type,
        key: 't',
        code: 'KeyT',
        windowsVirtualKeyCode: 84,
        nativeVirtualKeyCode: 17,
      });
    await until(
      '(' + sampleVideo + ')()[1][1] ' + (center[1] > 180 ? '< 70' : '> 180'),
      'remote click and key confirmation',
    );
    const redX = await evaluate(`(()=>{
      const v=document.querySelector('video'), r=v.getBoundingClientRect();
      const width=Math.min(r.width, r.height*v.videoWidth/v.videoHeight);
      return r.left+r.width/2-width*0.3;
    })()`);
    await call('Input.dispatchMouseEvent', { type: 'mouseMoved', x: redX, y });
    await until('(' + sampleVideo + ')()[3][1] > 180', 'pointer arrived at red patch');
    assert(
      await evaluate('(' + uniformRedAtPointer + ')()'),
      'remote cursor appears in captured video',
    );
    console.log('Captured cursor absent at confirmed pointer location');
  }
  if (process.argv.includes('--detail')) {
    const result = await evaluate('(' + measureDetail.toString() + ')()');
    console.log('Native detail PSNR (dB):', JSON.stringify(result));
    assert.equal(result.width, 3440);
    assert.equal(result.height, 1440);
    assert(result.median >= 30, 'Native fine-detail pattern lost contrast or edge definition');
  }
  const before = await evaluate('(' + inbound + ')()');
  if (process.argv.includes('--expect-h264')) assert.equal(before.codec, 'video/H264');
  const start = performance.now();
  const presentation = await evaluate('(' + measurePresentation + ')()');
  const after = await evaluate('(' + inbound + ')()');
  const elapsedMs = performance.now() - start;
  console.log(
    JSON.stringify({ before, after, presentation, elapsedMs, fixtureInput: fixture }, null, 2),
  );
  if (process.argv.includes('--expect-h264')) assert.equal(after.codec, 'video/H264');
  if (audio) {
    assert(after.audioPackets > before.audioPackets, 'audio packets stopped');
    assert(after.audioEnergy > before.audioEnergy, 'no signal from host; play a tone for the test');
  }
  if (fixture)
    assert(after.frames - before.frames >= 20, 'moving fixture did not advance 20 frames');
  if (process.argv.includes('--live-stream')) {
    await evaluate('window.initialPeer = window.testPeer; document.getElementById("qualityButton").click()');
    async function choose(group, value) {
      await evaluate(`[...document.querySelectorAll('[aria-label="${group}"] button')].find(b => b.textContent.split(' ')[0] === ${JSON.stringify(value)}).click()`);
    }
    let previousFrames = after.frames;
    async function checkStream(fps, cap) {
      await until(`(${inbound})().then(s => s.sender.captureFps === ${fps} && s.sender.maxBitrate === ${cap} && s.sender.targetBitrate > 0 && s.sender.targetBitrate <= ${cap} && s.frames >= ${previousFrames + 12})`, 'live stream settings');
      const now = await evaluate('(' + inbound + ')()');
      previousFrames = now.frames;
      assert.equal(now.sessionID, after.sessionID);
      assert.equal(now.ssrc, after.ssrc);
      assert.equal(now.width, after.width);
      assert.equal(now.height, after.height);
      assert(await evaluate('window.testPeer === window.initialPeer'));
      console.log('Live stream:', fps, cap, now.sender.targetBitrate, now.frames);
    }
    for (const cap of [20, 6, 1]) {
      await choose('Max bitrate', cap + 'M');
      await checkStream(60, cap * 1000000);
    }
    await choose('Frame rate', '30');
    await checkStream(30, 1000000);
    await choose('Max bitrate', 'Auto');
    await checkStream(30, 50000000);
    for (const fps of [90, 120]) {
      const status = await evaluate(`fetch('/api/sessions/' + testSession + '/stream',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({fps:${fps}})}).then(r => r.status)`);
      assert.equal(status, 200);
      await checkStream(fps, 50000000);
    }
    await choose('Frame rate', '60');
    await choose('Max bitrate', '6M');
    await checkStream(60, 6000000);
  }

  const run = await evaluate('performance.timeOrigin');
  await call('Page.reload');
  await until('performance.timeOrigin !== ' + run, 'new page after refresh');
  await until(ready, 'decoded video after refresh');
  const reloaded = await evaluate('(' + inbound + ')()');
  if (process.argv.includes('--live-stream')) assert.equal(reloaded.sender.maxBitrate, 6000000);
  console.log('Reload:', reloaded);
}

const exits = window ? window.exited : once(chrome, 'exit');
const deadline = setTimeout(() => process.kill(window ? window.pid : chrome.pid, 'SIGKILL'), 75000).unref();
exits.then(() => {
  for (const r of requests.values()) r.reject(Error('Chrome exited'));
  requests.clear();
});
try {
  const { targetInfos } = await call('Target.getTargets');
  const target = targetInfos.find((t) => t.type === 'page' && (!launchedWindow || t.url === startURL));
  ({ sessionId } = await call('Target.attachToTarget', {
    targetId: target.targetId,
    flatten: true,
  }));
  await call('Page.enable');
  await call('Page.bringToFront');
  const hoverHook = hover ? (await import('./hover-timeline.mjs')).recordHoverSends.toString() : '';
  const prefs = { codec: process.env.FORCE_CODEC };
  await call('Page.addScriptToEvaluateOnNewDocument', {
    source: `if (${Boolean((movie || hover) && Object.values(prefs).some(Boolean))} && location.pathname.startsWith('/display/')) {
        const id=decodeURIComponent(location.pathname.split('/')[2]);
        localStorage.setItem('tailremote.display.'+id,${JSON.stringify(JSON.stringify(prefs))});
      }
      const originalFetch = window.fetch.bind(window);
      window.fetch = async (...args) => {
        if (${movie || hover} && args[1]?.method === 'POST' && new URL(args[0],location.href).pathname === '/api/offer') {
          const offer=JSON.parse(args[1].body);
          args[1]={...args[1],body:JSON.stringify({...offer,trace:true})};
        }
        const response = await originalFetch(...args);
        if (new URL(response.url).pathname === '/api/offer' && response.ok) {
          window.testSession = (await response.clone().json()).sessionID;
        }
        return response;
      };
      const BasePC = window.RTCPeerConnection;
      window.RTCPeerConnection = class extends BasePC {
        constructor(...args) {
          super(...args);
          window.testPeer = this;
          window.testFirstFrameMs = null;
          const start = performance.now();
          document.querySelector('video').requestVideoFrameCallback(now => {
            if (window.testPeer === this) window.testFirstFrameMs = now - start;
          });
        }
        createDataChannel(...args) {
          const channel = super.createDataChannel(...args);
          if (channel.label === 'input') window.testChannel = channel;
          return ${hover ? '(' + hoverHook + ')(channel)' : 'channel'};
        }
      };`,
  });
  await call('Page.navigate', { url: url.href });
  await testDesktop();
} finally {
  clearTimeout(deadline);
  if (window) {
    if (window.socket.readyState === WebSocket.OPEN) await call('Browser.close', {}, null).catch(() => {});
  } else if (chrome.exitCode === null && chrome.signalCode === null) {
    if (movie) await call('Browser.close', {}, null).catch(() => {});
    else chrome.kill('SIGTERM');
  }
  await exits;
  await rm(profile, { recursive: true, force: true });
}
