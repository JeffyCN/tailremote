export function recordHoverSends(channel) {
  const send = channel.send.bind(channel);
  window.testHoverSends = [];
  channel.send = function (message) {
    if (typeof message === 'string' && message.startsWith('{')) {
      const input = JSON.parse(message);
      if (input.type === 'pointer' && input.action === 'move' && input.buttons === 0) {
        window.testHoverSends.push({ x: input.x, y: input.y, ms: performance.now(), queued: channel.bufferedAmount });
      }
    }
    return send(message);
  };
  return channel;
}

function hoverRecorder() {
  const video = document.querySelector('video');
  // Sample three known test pixels without copying the rest of the video frame.
  const canvas = document.createElement('canvas');
  canvas.width = 3;
  canvas.height = 1;
  const context = canvas.getContext('2d', { willReadFrequently: true });
  const sample = () => {
    for (const [i, x, y] of [[0, 0.3, 0.5], [1, 0.7, 0.5], [2, 0.5, 0.84]]) {
      context.drawImage(video, Math.floor(x * video.videoWidth), Math.floor(y * video.videoHeight), 1, 1, i, 0, 1, 1);
    }
    const { data } = context.getImageData(0, 0, 3, 1);
    const witness = data[8] > 100 && data[10] > 135 && data[9] < 130;
    const yellow = (i) => data[i] > 155 && data[i + 1] > 100 && data[i + 2] < 105;
    return { witness, zone: yellow(0) ? 1 : yellow(4) ? 2 : 0 };
  };
  window.testHover = { last: sample(), frames: [], input: [], timeOrigin: performance.timeOrigin };
  function sampleFrame(_, data) {
    const sampleState = sample();
    if (sampleState.witness && sampleState.zone !== window.testHover.last.zone) {
      window.testHover.frames.push({ zone: sampleState.zone, ...data });
    }
    window.testHover.last = sampleState;
    video.requestVideoFrameCallback(sampleFrame);
  }
  video.requestVideoFrameCallback(sampleFrame);
  window.addEventListener('mousemove', (event) => {
    if (document.getElementById('stage').contains(event.target)) {
      window.testHover.input.push({ x: event.clientX, y: event.clientY, ms: performance.now() });
    }
  }, true);
  return window.testHover.last;
}

export async function testHover({ evaluate, until, call, lines, inbound, rounds }) {
  await until("globalThis.testChannel?.readyState === 'open'", 'input channel');
  await until("document.querySelector('video').style.transform.length > 0", 'viewer layout');
  const initial = await evaluate('(' + hoverRecorder + ')()');
  if (!initial.witness) throw new Error('Hover test chart was not the streamed surface; sent no input');
  // Give the dedicated Chrome window focus without clicking on the remote desktop.
  await evaluate(`(() => {
    const focus = document.createElement('button');
    focus.id = 'hoverTestFocus';
    focus.style = 'position:fixed;left:0;top:0;width:44px;height:44px;z-index:2147483647';
    document.body.append(focus);
  })()`);
  for (const type of ['mousePressed', 'mouseReleased']) {
    await call('Input.dispatchMouseEvent', { type, x: 18, y: 18, button: 'left', clickCount: 1 });
  }
  await evaluate("document.getElementById('hoverTestFocus').remove(); document.getElementById('stage').focus()");
  console.log('HOVER_READY');
  for await (const line of lines) {
    if (JSON.parse(line).ping) {
      console.log('CLOCK ' + Date.now());
      continue;
    }
    const before = await inbound();
    const context = await evaluate('({ focus:document.hasFocus(), visibility:document.visibilityState, width:document.querySelector("video").videoWidth, height:document.querySelector("video").videoHeight })');
    for (let i = 0; i < rounds; i++) {
      const zone = ((i + initial.zone) % 2) + 1;
      const count = await evaluate('window.testHover.frames.length');
      const point = await evaluate(`(() => {
        const rect = document.querySelector('video').getBoundingClientRect();
        return {x: rect.left + rect.width * ${zone === 1 ? 0.3 : 0.7}, y: rect.top + rect.height / 2};
      })()`);
      await call('Input.dispatchMouseEvent', { type: 'mouseMoved', ...point });
      try {
        await until(`window.testHover.frames.slice(${count}).some(x => x.zone === ${zone})`, 'highlight at button ' + zone);
      } catch (error) {
        const sent = await evaluate('window.testHoverSends.slice(-3)');
        throw new Error(`${error.message}\nPointer target ${JSON.stringify(point)}, sent ${JSON.stringify(sent)}`);
      }
    }
    const after = await inbound();
    const receiver = await evaluate('({...window.testHover, sends: window.testHoverSends})');
    console.log('HOVER_RESULT ' + JSON.stringify({ ...receiver, context, before, after }));
    await call('Page.navigate', { url: 'about:blank' });
    break;
  }
}
