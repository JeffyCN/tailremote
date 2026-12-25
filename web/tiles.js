// Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
// TailRemote TRTF v1 compressed tile renderer (WebRTC SCTP binary DataChannel "tiles")

const TRTF_MAGIC = 0x46545254; // 'T','R','T','F' little-endian
const TACK_MAGIC = 0x4b434154; // 'T','A','C','K' little-endian
const TR_TILE_VERSION = 1;
const TR_TILE_HDR_BYTES = 24;
const TR_TILE_DESC_BYTES = 12;
const TR_TILE_MAX_DIM = 8192;
const TR_TILE_MAX_PER_PKT = 256;
const TR_TILE_MAX_PKTS_PER_FRM = 4096;

const TR_TF_KEYFRAME = 0x01;
const TR_TF_LAST_PKT = 0x02;
const TR_TF_PIXFMT_RGB565 = 0x04;
const TR_TF_FLAGS_MASK = TR_TF_KEYFRAME | TR_TF_LAST_PKT | TR_TF_PIXFMT_RGB565;

const TR_TILE_RAW = 0x00;
const TR_TILE_SOLID = 0x01;

const LUT5 = new Uint8Array(32);
for (let i = 0; i < 32; i++) LUT5[i] = (i << 3) | (i >> 2);
const LUT6 = new Uint8Array(64);
for (let i = 0; i < 64; i++) LUT6[i] = (i << 2) | (i >> 4);

export function parseTrtfPacket(ab) {
  if (!(ab instanceof ArrayBuffer) || ab.byteLength < TR_TILE_HDR_BYTES) {
    throw new Error('TRTF packet shorter than header');
  }
  const dv = new DataView(ab);
  const magic = dv.getUint32(0, true);
  if (magic !== TRTF_MAGIC) {
    throw new Error('TRTF bad magic');
  }
  const version = dv.getUint8(4);
  if (version !== TR_TILE_VERSION) {
    throw new Error('TRTF unsupported version');
  }
  const flags = dv.getUint8(5);
  if ((flags & ~TR_TF_FLAGS_MASK) !== 0) {
    throw new Error('TRTF reserved flags set');
  }
  const fbW = dv.getUint16(6, true);
  const fbH = dv.getUint16(8, true);
  const tileCount = dv.getUint16(10, true);
  const frameSeq = dv.getUint32(12, true);
  const pktIdx = dv.getUint16(16, true);
  const pktCnt = dv.getUint16(18, true);
  const zlibLen = dv.getUint32(20, true);

  if (
    fbW < 1 ||
    fbW > TR_TILE_MAX_DIM ||
    fbH < 1 ||
    fbH > TR_TILE_MAX_DIM ||
    tileCount < 1 ||
    tileCount > TR_TILE_MAX_PER_PKT ||
    pktCnt < 1 ||
    pktCnt > TR_TILE_MAX_PKTS_PER_FRM ||
    pktIdx >= pktCnt
  ) {
    throw new Error('TRTF invalid header dimensions or packet indices');
  }
  const isLastPkt = (flags & TR_TF_LAST_PKT) !== 0;
  if (isLastPkt !== (pktIdx + 1 === pktCnt)) {
    throw new Error('TRTF LAST_PKT flag mismatch');
  }

  const payloadOffset = TR_TILE_HDR_BYTES + tileCount * TR_TILE_DESC_BYTES;
  if (payloadOffset + zlibLen !== ab.byteLength) {
    throw new Error('TRTF packet length mismatch');
  }

  const isRgb565 = (flags & TR_TF_PIXFMT_RGB565) !== 0;
  const bpp = isRgb565 ? 2 : 4;
  const tiles = new Array(tileCount);
  let expectedRawBytes = 0;
  let hasRaw = false;

  for (let i = 0; i < tileCount; i++) {
    const off = TR_TILE_HDR_BYTES + i * TR_TILE_DESC_BYTES;
    const x = dv.getUint16(off, true);
    const y = dv.getUint16(off + 2, true);
    const w = dv.getUint16(off + 4, true);
    const h = dv.getUint16(off + 6, true);
    const tflags = dv.getUint8(off + 8);
    const r = dv.getUint8(off + 9);
    const g = dv.getUint8(off + 10);
    const b = dv.getUint8(off + 11);
    if (w < 1 || w > 64 || h < 1 || h > 64 || x + w > fbW || y + h > fbH) {
      throw new Error('TRTF tile out of bounds');
    }
    if (tflags === TR_TILE_RAW) {
      hasRaw = true;
      expectedRawBytes += w * h * bpp;
    } else if (tflags !== TR_TILE_SOLID) {
      throw new Error('TRTF unknown tile flags');
    }
    tiles[i] = { x, y, w, h, tflags, r, g, b };
  }

  if (!hasRaw && zlibLen !== 0) {
    throw new Error('TRTF unexpected zlib payload for solid-only packet');
  }
  if (hasRaw && zlibLen === 0) {
    throw new Error('TRTF missing zlib payload for raw tiles');
  }

  const compBytes = new Uint8Array(ab, payloadOffset, zlibLen);

  return {
    version,
    flags,
    isKeyframe: (flags & TR_TF_KEYFRAME) !== 0,
    isLastPkt,
    isRgb565,
    pktIdx,
    pktCnt,
    frameSeq,
    fbW,
    fbH,
    tiles,
    expectedRawBytes,
    compBytes,
  };
}

async function inflateZlib(compBytes) {
  const ds = new DecompressionStream('deflate');
  const writer = ds.writable.getWriter();
  const readPromise = new Response(ds.readable).arrayBuffer();
  const writePromise = writer.write(compBytes).then(() => writer.close());
  const [rawAb] = await Promise.all([readPromise, writePromise]);
  return rawAb;
}

export function buildTackPacket(frameSeq) {
  const ab = new ArrayBuffer(8);
  const dv = new DataView(ab);
  dv.setUint32(0, TACK_MAGIC, true);
  dv.setUint32(4, frameSeq >>> 0, true);
  return ab;
}

export function createTileRenderer({
  canvas,
  channel,
  onFirstFrame,
  onRequestKeyframe,
  onStats,
}) {
  const ctx = canvas.getContext('2d', { alpha: false });
  const rgb565Rgba = new Uint8ClampedArray(64 * 64 * 4);

  let destroyed = false;
  let decodeQueue = Promise.resolve();
  let awaitingKeyframe = true;
  let activeSeq = 0;
  let expectedPktIdx = 0;
  let firstFrameFired = false;
  let lastKeyframeReqAt = 0;
  let framesRendered = 0;
  let packetsReceived = 0;
  let bytesReceived = 0;
  let decodeErrors = 0;
  let consecutiveErrors = 0;

  function requestKeyframeThrottled() {
    if (destroyed) return;
    const now = performance.now();
    const minIntervalMs = consecutiveErrors >= 5 ? 2000 : 250;
    if (now - lastKeyframeReqAt < minIntervalMs) return;
    lastKeyframeReqAt = now;
    onRequestKeyframe?.();
  }

  function sendTack(frameSeq) {
    if (destroyed || !channel || channel.readyState !== 'open') return;
    try {
      channel.send(buildTackPacket(frameSeq));
    } catch {
      // Ignore transient send errors when channel is closing.
    }
  }

  function renderTiles(pkt, rawAb) {
    if (canvas.width !== pkt.fbW || canvas.height !== pkt.fbH) {
      canvas.width = pkt.fbW;
      canvas.height = pkt.fbH;
      canvas.dispatchEvent(new Event('tile-resize'));
    }
    let rawOff = 0;
    const rawDv = rawAb ? new DataView(rawAb) : null;

    for (let i = 0; i < pkt.tiles.length; i++) {
      const tile = pkt.tiles[i];
      if (tile.tflags === TR_TILE_SOLID) {
        ctx.fillStyle = `rgb(${tile.r},${tile.g},${tile.b})`;
        ctx.fillRect(tile.x, tile.y, tile.w, tile.h);
      } else if (!pkt.isRgb565) {
        const bytes = tile.w * tile.h * 4;
        const pixels = new Uint8ClampedArray(rawAb, rawOff, bytes);
        ctx.putImageData(new ImageData(pixels, tile.w, tile.h), tile.x, tile.y);
        rawOff += bytes;
      } else {
        const pxCount = tile.w * tile.h;
        for (let p = 0; p < pxCount; p++) {
          const v = rawDv.getUint16(rawOff + p * 2, true);
          const dst = p * 4;
          rgb565Rgba[dst] = LUT5[(v >> 11) & 0x1f];
          rgb565Rgba[dst + 1] = LUT6[(v >> 5) & 0x3f];
          rgb565Rgba[dst + 2] = LUT5[v & 0x1f];
          rgb565Rgba[dst + 3] = 255;
        }
        const sub = rgb565Rgba.subarray(0, pxCount * 4);
        ctx.putImageData(new ImageData(sub, tile.w, tile.h), tile.x, tile.y);
        rawOff += pxCount * 2;
      }
    }
  }

  async function processMessage(data) {
    if (destroyed) return;
    let ab = data;
    if (ab instanceof Blob) {
      ab = await ab.arrayBuffer();
      if (destroyed) return;
    }
    if (!(ab instanceof ArrayBuffer)) {
      throw new Error('TRTF expected binary ArrayBuffer');
    }

    packetsReceived++;
    bytesReceived += ab.byteLength;

    const pkt = parseTrtfPacket(ab);

    if (awaitingKeyframe) {
      if (!pkt.isKeyframe || pkt.pktIdx !== 0) {
        requestKeyframeThrottled();
        return;
      }
      activeSeq = pkt.frameSeq;
      expectedPktIdx = 0;
    } else if (pkt.pktIdx === 0) {
      if (expectedPktIdx !== 0 && pkt.frameSeq !== activeSeq) {
        if (!pkt.isKeyframe) {
          awaitingKeyframe = true;
          requestKeyframeThrottled();
          return;
        }
      }
      activeSeq = pkt.frameSeq;
      expectedPktIdx = 0;
    } else if (pkt.frameSeq !== activeSeq || pkt.pktIdx !== expectedPktIdx) {
      awaitingKeyframe = true;
      requestKeyframeThrottled();
      return;
    }

    let rawAb = null;
    if (pkt.expectedRawBytes > 0) {
      rawAb = await inflateZlib(pkt.compBytes);
      if (destroyed) return;
      if (rawAb.byteLength !== pkt.expectedRawBytes) {
        throw new Error('TRTF decompressed size mismatch');
      }
    }

    renderTiles(pkt, rawAb);
    expectedPktIdx = pkt.isLastPkt ? 0 : pkt.pktIdx + 1;

    if (pkt.isLastPkt) {
      awaitingKeyframe = false;
      consecutiveErrors = 0;
      framesRendered++;
      sendTack(pkt.frameSeq);
      if (!firstFrameFired) {
        firstFrameFired = true;
        onFirstFrame?.();
      }
      onStats?.({
        framesRendered,
        packetsReceived,
        bytesReceived,
        decodeErrors,
        lastFrameSeq: pkt.frameSeq,
        width: pkt.fbW,
        height: pkt.fbH,
      });
    }
  }

  const onMessage = ({ data }) => {
    if (destroyed) return;
    decodeQueue = decodeQueue
      .then(() => processMessage(data))
      .catch(() => {
        if (destroyed) return;
        decodeErrors++;
        consecutiveErrors++;
        awaitingKeyframe = true;
        expectedPktIdx = 0;
        requestKeyframeThrottled();
      });
  };

  if (channel) {
    channel.binaryType = 'arraybuffer';
    channel.addEventListener('message', onMessage);
  }

  return {
    get framesRendered() {
      return framesRendered;
    },
    get stats() {
      return {
        framesRendered,
        packetsReceived,
        bytesReceived,
        decodeErrors,
        width: canvas.width,
        height: canvas.height,
      };
    },
    enqueue(data) {
      onMessage({ data });
      return decodeQueue;
    },
    destroy() {
      destroyed = true;
      if (channel) {
        channel.removeEventListener('message', onMessage);
      }
    },
  };
}
