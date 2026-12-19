import {readFile} from 'node:fs/promises';
import assert from 'node:assert/strict';
import {setTimeout as delay} from 'node:timers/promises';

export async function testPhysicalMode({url, evaluate, until, call, ready}) {
  assert.equal(url.hostname,'127.0.0.1');
  const id = decodeURIComponent(url.pathname.split('/')[2]);
  const row = async () => (await (await fetch(new URL('/api/status',url))).json()).displays.find(d => d.id === id);
  const original = await row();
  assert(original && !original.primary && !original.canRestore, 'Use an unmodified secondary monitor');
  const modes = await (await fetch(new URL('/api/displays/'+id+'/modes',url))).json();
  const target = modes.find(m => m.width===1920 && m.height===1080 && m.width!==original.pixelWidth) ??
    modes.find(m => m.width>=1024 && m.height>=720 && m.width!==original.pixelWidth);
  assert(target,'No alternative monitor mode');
  const pixels = (w,h) => until(ready + ' && document.querySelector("video").videoWidth === '+w+
    ' && document.querySelector("video").videoHeight === '+h, 'decoded '+w+' x '+h);
  const button = name => evaluate('document.querySelector('+JSON.stringify('[data-'+name+']')+').click()');
  const open = async () => {
    if (!await evaluate('document.querySelector("#panel").open'))
      await evaluate('document.querySelector("#displayButton").click()');
    await until(`document.querySelector('select[aria-label="Host resolution"]')?.options.length > 0`,'Windows mode list');
  };
  await pixels(original.pixelWidth,original.pixelHeight);
  await call('Emulation.setDeviceMetricsOverride',{width:960,height:540,deviceScaleFactor:1,mobile:false,
    screenWidth:target.width,screenHeight:target.height});
  const invalid = await evaluate(`fetch('/api/displays/${id}/mode',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({width:123,height:321})}).then(r=>r.status)`);
  assert.equal(invalid,422);
  await open();
  await button('match');
  await pixels(target.width,target.height);
  if (process.argv.includes('--with-observer')) {
    let observed = false;
    for (let i = 0; i < 60 && !observed; ++i) {
      const log = await readFile(process.env.TAILREMOTE_OBSERVER_LOG, 'utf8');
      observed = log.includes('Secondary viewer resized to ' + target.width);
      if (!observed) await delay(250);
    }
    assert(observed, 'Second viewer decoded the new resolution');
  }
  assert((await row()).canRestore);
  await open();
  await button('restore');
  await pixels(original.pixelWidth,original.pixelHeight);
  assert(!(await row()).canRestore);
  await open();
  await evaluate(`(()=>{const s=document.querySelector('select[aria-label="Host resolution"]');s.value='${target.width} \u00d7 ${target.height}';s.dispatchEvent(new Event('change'));})()`);
  await pixels(target.width,target.height);
  await call('Page.navigate',{url:'about:blank'});
  await delay(800);
  assert.equal((await row()).pixelWidth,target.width);
  await call('Page.navigate',{url:url.href});
  await pixels(target.width,target.height);
  await delay(3300);
  assert((await row()).canRestore);
  await call('Page.navigate',{url:'about:blank'});
  for(let i=0;i<60;++i) {
    const d=await row();
    if(!d.canRestore && d.pixelWidth===original.pixelWidth && d.pixelHeight===original.pixelHeight) {
      console.log('Physical mode match, manual restore, reconnect and idle restore:',original.pixelWidth,original.pixelHeight,'via',target.width,target.height);
      return;
    }
    await delay(250);
  }
  throw Error('Original monitor mode was not restored');
}
