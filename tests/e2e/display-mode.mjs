// Run with a temporary virtual display whose original size differs from the viewer's screen.
import assert from 'node:assert/strict';

export async function testDisplayMode({ url, evaluate, until, call, ready }) {
  assert.equal(url.pathname, '/display/virtual', 'Use the test virtual display.');
  const panel = '#panelContent';
  const status = `(await (await fetch('/api/status')).json()).displays.find(d => d.id === 'virtual')`;
  const readDisplay = () => evaluate(`(async () => ${status})()`);
  const click = selector => evaluate(`document.querySelector(${JSON.stringify(selector)}).click()`);
  const writes = () => evaluate("performance.getEntriesByType('resource').filter(e => new URL(e.name).pathname.endsWith('/mode')).length");
  const geometry = d => [d.width, d.height, d.pixelWidth, d.pixelHeight];
  const openOptions = async () => {
    if (!await evaluate("document.querySelector('#panel').open")) {
      if (await evaluate("document.querySelector('#toolbar').classList.contains('collapsed')")) await click('#revealBar');
      await click('#displayButton');
    }
    await until(`Boolean(document.querySelector('${panel} [data-match]')?.checkVisibility())`, 'display mode controls');
  };
  const videoMatches = ([, , w, h]) => {
    const matches = `document.querySelector('video').videoWidth === ${w} && document.querySelector('video').videoHeight === ${h}`;
    return until(`${ready} && ${matches}`, `decoded native ${w} x ${h}`);
  };
  const [width, height, dpr] = await evaluate('[screen.width, screen.height, devicePixelRatio]');
  const scale = dpr >= 1.5 ? 2 : 1;
  const target = [width, height, width * scale, height * scale];
  // Virtual displays auto-match the viewer's screen geometry on first open.
  await videoMatches(target);
  const matched = await readDisplay();
  assert(matched && matched.canRestore, 'Auto-matched virtual display should be restorable.');
  assert.deepEqual(geometry(matched), target);
  assert.equal(await writes(), 1);
  console.log('Auto-matched virtual display', JSON.stringify(target), 'controller screen', JSON.stringify([width, height, dpr]));

  await openOptions();
  const { windowId, bounds } = await call('Browser.getWindowForTarget', { targetId: (await call('Target.getTargetInfo')).targetInfo.targetId }, undefined);
  await call('Browser.setWindowBounds', {windowId, bounds:{width:bounds.width-47, height:bounds.height-33}});
  await until(`outerWidth === ${bounds.width - 47}`, 'resized viewer window');
  assert.deepEqual(geometry(await readDisplay()), target);
  assert.equal(await writes(), 1, 'Window resize changed the host display.');

  try {
    const page = await evaluate('performance.timeOrigin');
    await call('Page.reload');
    await until(`performance.timeOrigin !== ${page}`, 'reload');
    await videoMatches(target);
    await openOptions();
    assert.equal(await writes(), 0, 'Reopening the tab changed the already-matched host display.');
    assert.deepEqual(geometry(await readDisplay()), target);

    await until(`document.querySelector('${panel} [data-restore]')?.checkVisibility() === true`, 'restorable host mode');
    await click(panel + ' [data-restore]');
    await until(`(async () => (await (await fetch('/api/status')).json()).displays.find(d => d.id === 'virtual')?.canRestore === false)()`, 'restored host mode');
    const restored = await readDisplay();
    const original = geometry(restored);
    assert.notDeepEqual(original, target);
    await videoMatches(original);
    console.log('Restored host and decoded video', JSON.stringify(original));

    await until(`document.querySelector('${panel} [data-match]')?.disabled === false`, 'enabled match button');
    await click(panel + ' [data-match]');
    await videoMatches(target);
    const rematched = await readDisplay();
    assert.deepEqual(geometry(rematched), target);
    assert.equal(rematched.canRestore, true);
    assert.equal(await writes(), 2);
    console.log('Re-matched host and decoded video', JSON.stringify(target));
  } finally {
    // Release the mode owned by this test even if a browser assertion fails.
    if ((await readDisplay())?.canRestore) {
      await evaluate(`fetch('/api/displays/virtual/mode',{method:'POST',headers:{'Content-Type':'application/json'},body:'{"restore":true}'})`);
    }
  }
}

// Delete only a virtual display that the test setup owns.
export async function testVirtualDeletion({ url, evaluate, until }) {
  assert.equal(url.pathname, '/display/virtual');
  const state = "(async () => (await (await fetch('/api/status')).json()).displays)()";
  const before = await evaluate(state);
  assert(before.some(d => d.id === 'virtual' && d.isVirtual), 'Create the test virtual display first.');
  const others = before.filter(d => !d.isVirtual);

  if (await evaluate("document.querySelector('#toolbar').classList.contains('collapsed')")) {
    await evaluate("document.querySelector('#revealBar').click()");
  }
  await evaluate("document.querySelector('#displayButton').click()");
  const remove = "#panelContent button[aria-label='Remove virtual display']";
  await until(`Boolean(document.querySelector(${JSON.stringify(remove)})?.checkVisibility())`, 'Remove virtual display button');
  await evaluate(`document.querySelector(${JSON.stringify(remove)}).click()`);
  await until(`(async () => !(await ${state}).some(d => d.id === 'virtual'))()`, 'Deletion confirmed');
  assert.deepEqual(await evaluate(state), others, 'Only the test virtual display was removed.');
  console.log('Viewer -> Displays -> Remove virtual display passed');
}
