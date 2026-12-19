import test from 'node:test';
import assert from 'node:assert/strict';
import { createZoom } from '../web/zoom.js';

function createHarness({ stageRect = { left: 0, top: 0, width: 412, height: 915 }, videoWidth = 1920, videoHeight = 1080, dpr = 2.625 } = {}) {
  const windowListeners = new Map();
  const videoListeners = new Map();
  let resizeCallback = null;

  const add = (map, type, fn) => {
    if (!map.has(type)) map.set(type, new Set());
    map.get(type).add(fn);
  };
  const emit = (map, type) => {
    for (const fn of map.get(type) ?? []) fn();
  };

  let currentRect = { ...stageRect };
  const stage = {
    getBoundingClientRect: () => ({ ...currentRect }),
  };
  const video = {
    videoWidth,
    videoHeight,
    style: {},
    addEventListener: (type, fn) => add(videoListeners, type, fn),
  };

  globalThis.window = {
    devicePixelRatio: dpr,
    addEventListener: (type, fn) => add(windowListeners, type, fn),
  };
  globalThis.ResizeObserver = class {
    constructor(cb) {
      resizeCallback = cb;
    }
    observe() {}
  };
  globalThis.matchMedia = () => ({
    addEventListener() {},
  });

  const view = createZoom(stage, video);

  function focalPoint() {
    const { viewport, frame } = view;
    assert.ok(frame, 'expected non-null frame');
    const cx = viewport.left + viewport.width / 2;
    const cy = viewport.top + viewport.height / 2;
    return {
      u: (cx - frame.left) / frame.width,
      v: (cy - frame.top) / frame.height,
    };
  }

  return {
    view,
    stage,
    video,
    focalPoint,
    setStageRect(next) {
      currentRect = { ...next };
      resizeCallback?.();
    },
    setVideoSize(w, h, event = 'resize') {
      video.videoWidth = w;
      video.videoHeight = h;
      emit(videoListeners, event);
    },
    triggerWindowResize() {
      emit(windowListeners, 'resize');
    },
  };
}

test('preserves scale and off-center focal point across transient 0x0 and emptied events', () => {
  const h = createHarness();
  assert.equal(h.view.scale, 1);

  // Zoom to 2.5x anchored at an off-center point.
  const anchor = { x: 310, y: 490 };
  h.view.zoomAt(2.5, anchor, anchor);
  assert.ok(Math.abs(h.view.scale - 2.5) < 1e-9);
  const before = h.focalPoint();
  assert.notEqual(before.u, 0.5);

  // Simulate Android Chrome tab-switcher: stage shrinks to 0x0 and video empties.
  h.setStageRect({ left: 0, top: 0, width: 0, height: 0 });
  assert.equal(h.view.frame, null);
  assert.equal(h.view.scale, 1);

  h.setVideoSize(0, 0, 'emptied');
  assert.equal(h.view.frame, null);
  assert.equal(h.view.scale, 1);

  // Restore viewport and video stream with the same display resolution.
  h.setStageRect({ left: 0, top: 0, width: 412, height: 915 });
  assert.equal(h.view.frame, null); // still waiting on video frames

  h.setVideoSize(1920, 1080, 'resize');
  assert.ok(h.view.frame, 'expected frame to be restored');
  assert.ok(Math.abs(h.view.scale - 2.5) < 1e-9, `expected scale ~2.5, got ${h.view.scale}`);

  const after = h.focalPoint();
  assert.ok(Math.abs(after.u - before.u) < 1e-9, `expected u=${before.u}, got ${after.u}`);
  assert.ok(Math.abs(after.v - before.v) < 1e-9, `expected v=${before.v}, got ${after.v}`);
});

test('preserves pan position across transient emptied event', () => {
  const h = createHarness();
  h.view.zoomAt(2.5, { x: 206, y: 457.5 });
  h.view.panBy(-60, -25);
  const before = h.focalPoint();

  h.setVideoSize(0, 0, 'emptied');
  assert.equal(h.view.frame, null);

  h.setVideoSize(1920, 1080, 'resize');
  assert.ok(Math.abs(h.view.scale - 2.5) < 1e-9);
  const after = h.focalPoint();
  assert.ok(Math.abs(after.u - before.u) < 1e-9);
  assert.ok(Math.abs(after.v - before.v) < 1e-9);
});

test('explicit zoom-out to 1.0 clears savedZoom', () => {
  const h = createHarness();
  h.view.zoomAt(2.5, { x: 310, y: 490 });
  assert.ok(h.view.isZoomed);

  // Explicitly zoom back out to 1.0.
  h.view.zoomAt(1, { x: 206, y: 457.5 });
  assert.equal(h.view.scale, 1);
  assert.equal(h.view.isZoomed, false);

  // Transient 0x0 / emptied -> restore should stay at 1.0 centered.
  h.setStageRect({ left: 0, top: 0, width: 0, height: 0 });
  h.setVideoSize(0, 0, 'emptied');
  h.setStageRect({ left: 0, top: 0, width: 412, height: 915 });
  h.setVideoSize(1920, 1080, 'resize');

  assert.equal(h.view.scale, 1);
  const after = h.focalPoint();
  assert.ok(Math.abs(after.u - 0.5) < 1e-9);
  assert.ok(Math.abs(after.v - 0.5) < 1e-9);
});

test('switching to a different display resolution clears savedZoom', () => {
  const h = createHarness({ videoWidth: 1920, videoHeight: 1080 });
  h.view.zoomAt(2.5, { x: 310, y: 490 });
  assert.ok(h.view.isZoomed);

  h.setVideoSize(0, 0, 'emptied');
  assert.equal(h.view.frame, null);

  // New display with a different resolution arrives.
  h.setVideoSize(2560, 1440, 'resize');
  assert.equal(h.view.scale, 1);
  const after = h.focalPoint();
  assert.ok(Math.abs(after.u - 0.5) < 1e-9);
  assert.ok(Math.abs(after.v - 0.5) < 1e-9);
});
