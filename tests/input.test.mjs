import test from 'node:test';
import assert from 'node:assert/strict';
import { inputSender, installInput } from '../web/input.js';

function createStageHarness() {
  const listeners = new Map();
  const add = (map, type, fn) => {
    if (!map.has(type)) map.set(type, new Set());
    map.get(type).add(fn);
  };
  const emit = (map, type, event) => {
    for (const fn of map.get(type) ?? []) fn(event);
  };

  globalThis.window = {
    innerWidth: 1280,
    innerHeight: 720,
    addEventListener() {},
    removeEventListener() {},
  };
  globalThis.document = {
    hidden: false,
    activeElement: null,
    getElementById: () => null,
    addEventListener() {},
    removeEventListener() {},
  };
  globalThis.requestAnimationFrame = (cb) => setTimeout(cb, 0);
  globalThis.cancelAnimationFrame = (id) => clearTimeout(id);

  const stage = {
    style: {},
    classList: { toggle() {}, add() {}, remove() {} },
    addEventListener: (type, fn) => add(listeners, type, fn),
    removeEventListener() {},
    setPointerCapture() {},
    releasePointerCapture() {},
    hasPointerCapture: () => false,
    focus() {},
    contains: () => false,
    getBoundingClientRect: () => ({ left: 0, top: 0, width: 1280, height: 720 }),
  };

  const sent = [];
  installInput({
    stage,
    zoom: {
      view: { scale: 1, frame: { left: 0, top: 0, width: 1280, height: 720 } },
      clientToRemote: () => ({ x: 0.5, y: 0.5 }),
      clientToFrame: () => ({ x: 0.5, y: 0.5 }),
    },
    touchViewer: false,
    touchCursor: null,
    softKeyboard: { addEventListener() {}, focus() {}, blur() {}, value: '' },
    send: (msg) => sent.push(msg),
    mode: () => 'direct',
  });

  function dispatchKey(type, props) {
    let prevented = false;
    const event = {
      type,
      code: '',
      key: '',
      keyCode: 0,
      isComposing: false,
      repeat: false,
      shiftKey: false,
      ctrlKey: false,
      altKey: false,
      metaKey: false,
      preventDefault() { prevented = true; },
      ...props,
    };
    emit(listeners, type, event);
    return { prevented };
  }

  return { sent, dispatchKey };
}

test('hardwareKey forwards Chromium dead keys (keyCode 229, key === "Dead")', () => {
  const { sent, dispatchKey } = createStageHarness();

  const down = dispatchKey('keydown', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });
  const up = dispatchKey('keyup', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });

  assert.equal(down.prevented, true);
  assert.equal(up.prevented, true);
  assert.deepEqual(sent.map((e) => [e.type, e.action, e.code]), [
    ['key', 'down', 'Quote'],
    ['key', 'up', 'Quote'],
  ]);
});

test('hardwareKey drops CJK IME Process/isComposing keydowns but never drops held keyup', () => {
  const { sent, dispatchKey } = createStageHarness();

  // IME Process keydown is ignored
  dispatchKey('keydown', { code: 'KeyA', key: 'Process', keyCode: 229, isComposing: false });
  // isComposing keydown is ignored
  dispatchKey('keydown', { code: 'KeyB', key: 'b', keyCode: 66, isComposing: true });
  assert.equal(sent.length, 0);

  // Press normally, then release while keyCode===229 / isComposing===true -> must still send keyup
  dispatchKey('keydown', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });
  dispatchKey('keyup', { code: 'Quote', key: 'Process', keyCode: 229, isComposing: true });

  assert.deepEqual(sent.map((e) => [e.type, e.action, e.code]), [
    ['key', 'down', 'Quote'],
    ['key', 'up', 'Quote'],
  ]);
});

test('inputSender encodes IntlBackslash, IntlRo, and IntlYen into binary key frames', () => {
  const frames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      frames.push(new Uint8Array(data));
    },
  };
  const send = inputSender(channel);
  const decoder = new TextDecoder();

  for (const code of ['IntlBackslash', 'IntlRo', 'IntlYen']) {
    send({ type: 'key', action: 'down', code, modifiers: 1, repeat: false });
    send({ type: 'key', action: 'up', code, modifiers: 0, repeat: false });
  }

  assert.equal(frames.length, 6);
  const decoded = frames.map((f) => ({
    tag: f[0],
    mods: f[1],
    repeat: f[2],
    len: f[3],
    code: decoder.decode(f.subarray(4)),
  }));
  assert.deepEqual(decoded, [
    { tag: 0x05, mods: 1, repeat: 0, len: 13, code: 'IntlBackslash' },
    { tag: 0x06, mods: 0, repeat: 0, len: 13, code: 'IntlBackslash' },
    { tag: 0x05, mods: 1, repeat: 0, len: 6, code: 'IntlRo' },
    { tag: 0x06, mods: 0, repeat: 0, len: 6, code: 'IntlRo' },
    { tag: 0x05, mods: 1, repeat: 0, len: 7, code: 'IntlYen' },
    { tag: 0x06, mods: 0, repeat: 0, len: 7, code: 'IntlYen' },
  ]);
});
