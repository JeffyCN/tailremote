// This function runs in the page through the dedicated viewer's DevTools session.
export async function measureMovie(config) {
  const video = document.querySelector('video');
  const pc = window.testPeer;
  const frames = [];
  const stats = [];
  const origin = performance.timeOrigin;
  const epoch = now => Math.round((origin + now)*100)/100;
  const start = config.playbackStartEpochMs;
  const sourceWidth = 1280;
  const canvas = document.createElement('canvas');
  canvas.width = 12;
  canvas.height = 1;
  const context = canvas.getContext('2d', {willReadFrequently:true});
  let previousDisplay, lastMarker = 0, frameID;
  function sampleMarker() {
    const sx = video.videoWidth/sourceWidth, sy = video.videoHeight/720;
    context.imageSmoothingEnabled = false;
    context.drawImage(video,16*sx,16*sy,144*sx,16*sy,0,0,12,1);
    const pixels = context.getImageData(0,0,12,1).data;
    if (pixels[0]<170 || pixels[44]>80) return null;
    let index=0;
    for (let bit=0; bit<10; bit++) {
      if(pixels[(bit+1)*4]>128) index |= 1<<bit;
    }
    return index;
  }
  // Sample this marked movie after the measured cadence window. Keep pixels at
  // the movie's native 720p, including when AVPlayer scales it onto a 4K screen.
  const qualityShots = [];
  const qualityTargets = [...(config.qualityTargets || [900, 925, 950, 975, 1000])];
  function sampleQuality(now, settled = false) {
    if (!settled && (now < start + 15100 || !qualityTargets.length)) return;
    // The sender and receiver can be seconds apart. Trigger from the visual
    // frame number so each run samples the same scenes at similar moments.
    const current = sampleMarker();
    if (current === null) return;
    // A frozen viewer can skip a whole target range. Do not label a later
    // scene as that missed target when the stream starts moving again.
    while (qualityTargets.length && current > qualityTargets[0] + 8) qualityTargets.shift();
    if (!settled && (!qualityTargets.length || current < qualityTargets[0])) return;
    const snapshot = document.createElement('canvas');
    snapshot.width = sourceWidth;
    snapshot.height = 720;
    const ctx = snapshot.getContext('2d', {willReadFrequently:true, colorSpace:'srgb'});
    ctx.drawImage(video, 0, 0, sourceWidth, 720);
    const marker = ctx.getImageData(22, 24, 133, 1).data;
    if (marker[0] < 195 || marker[132 * 4] > 55) return;
    let index = 0;
    for (let bit = 0; bit < 10; bit++) {
      const value = marker[(bit + 1) * 12 * 4];
      if (value > 55 && value < 195) return;
      if (value >= 195) index |= 1 << bit;
    }
    if (index < 900 || index >= 1020 || index === qualityShots.at(-1)?.index) return;
    if (settled && index !== 1019) return;
    if (!settled && index < qualityTargets[0]) return;
    const target = settled ? 1019 : qualityTargets.shift();
    qualityShots.push({index, target, timeMs:now, snapshot});
  }
  function onFrame(now,m) {
    const item={timeMs:epoch(now), presentedFrames:m.presentedFrames, rtpTimestamp:m.rtpTimestamp,
      mediaTime:m.mediaTime, processingDuration:m.processingDuration};
    for (const key of ['captureTime','receiveTime','presentationTime','expectedDisplayTime']) {
      if(Number.isFinite(m[key])) item[key]=epoch(m[key]);
    }
    if (now-lastMarker>=200 || m.expectedDisplayTime-previousDisplay>=80) {
      lastMarker=now;
      const began = performance.now();
      item.index=sampleMarker();
      item.markerReadMs=performance.now()-began;
    }
    previousDisplay=m.expectedDisplayTime;
    frames.push(item);
    sampleQuality(epoch(now));
    frameID=video.requestVideoFrameCallback(onFrame);
  }
  frameID=video.requestVideoFrameCallback(onFrame);
  async function collect() {
    const beginMs=Date.now();
    const [peer, response] = await Promise.all([pc.getStats(), fetch('/api/sessions/'+encodeURIComponent(window.testSession)+'/stats')]);
    const sender = await response.json();
    if (!response.ok) throw Error(JSON.stringify(sender));
    const receiver = [...peer.values()].find(r=>r.type==='inbound-rtp' && r.kind==='video' && r.framesDecoded>0);
    const transport = [...peer.values()].find(r=>r.type==='transport');
    const pair = peer.get(transport?.selectedCandidatePairId);
    const q=video.getVideoPlaybackQuality();
    return {timeMs:receiver?.timestamp || beginMs,beginMs,endMs:Date.now(),foreground:document.hasFocus(),visibility:document.visibilityState,sender,receiver,
      playback:{totalVideoFrames:q.totalVideoFrames,droppedVideoFrames:q.droppedVideoFrames},
      pair,codec:peer.get(receiver?.codecId),remote:peer.get(pair?.remoteCandidateId)};
  }
  const until=ts => new Promise(res=>setTimeout(res,Math.max(0,ts-Date.now())));
  try {
    for(let i=-1;i<=21;i++) {
      await until(start+i*1000);
      stats.push(await collect());
    }
  } finally {
    video.cancelVideoFrameCallback(frameID);
  }
  sampleQuality(Date.now(), true);
  return {...config, startEpochMs:start+3000,endEpochMs:start+15000,sessionID:window.testSession,
    foreground:document.hasFocus(),visibility:document.visibilityState,frames,stats,
    qualityShots:qualityShots.map(({index,target,timeMs,snapshot})=>({index,target,timeMs,png:snapshot.toDataURL('image/png').split(',')[1]}))};
}
