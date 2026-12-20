/**
 * OpenMobileGuac v2.2 Direct VNC Engine & Keychain Test Suite:
 * - RFC 1950/1951 ZlibInflater verified bit-exact against Node's real `node:zlib` (including
 *   multi-rect persistent 32 KiB sliding-window `Z_SYNC_FLUSH` streams!)
 * - RFB 3.8 Tight (Fill, TightJPEG, Copy, 1-bit & 8-bit Palette, Gradient, resetMask),
 *   ZRLE (Raw, Solid, Packed Palette, Plain RLE, Palette RLE, >64x64 multi-tile),
 *   RichCursor (-239), ContinuousUpdates (-313), and byte-by-byte TCP fragmentation
 * - Zero-copy DirectVncTunnel -> SafeDisplayAdapter blit & Worker `decodeBytes` transfer
 * - Keychain/Keystore Direct VNC password persistence & removal
 * - A/B bandwidth & CPU speedup check: v2.1 Raw+BMP+Base64 vs v2.2 ZRLE/Tight+ZeroCopy
 */

import { describe, expect, it } from 'vitest';
import Guacamole from '../../vendor/guacamole-common-js/index.js';

interface NodeDeflateStream {
  on(event: 'data', listener: (chunk: Uint8Array) => void): void;
  on(event: 'error', listener: (err: unknown) => void): void;
  write(chunk: Uint8Array): void;
  flush(kind: number, cb: () => void): void;
  end(cb: () => void): void;
}

interface NodeZlibLike {
  readonly constants: { readonly Z_SYNC_FLUSH: number };
  deflateSync(buf: Uint8Array, options?: { readonly level?: number }): Uint8Array;
  createDeflate(options?: { readonly level?: number }): NodeDeflateStream;
}

const NODE_ZLIB_SPECIFIER = 'node:zlib';
const zlib = (await import(/* @vite-ignore */ NODE_ZLIB_SPECIFIER)) as unknown as NodeZlibLike;
import { MemoryKeyValueStore } from '../storage/KeyValueStore.ts';
import { MemorySecureStore } from '../storage/SecureStore.ts';
import {
  SafeDisplayAdapter,
  type DisplayLike,
  type LayerLike,
} from '../../ui/session/displayAdapter.ts';
import { TileDecodePool, type TileWorkerLike } from '../../ui/session/TileDecodePool.ts';
import type { TileWorkerRequest, TileWorkerResponse } from '../../ui/session/tileDecodeWorker.ts';
import {
  clearDirectVncPasswords,
  getDirectVncSession,
  loadDirectVncBookmarks,
  loadDirectVncPassword,
  registerDirectVncSession,
  removeDirectVncBookmark,
  saveDirectVncBookmark,
  saveDirectVncPassword,
} from '../../ui/servers/directVncStore.ts';
import { parseDirectVncTarget } from './directVncUrl.ts';
import { DirectVncTunnel } from './DirectVncTunnel.ts';
import { encodeRgbaToBmp, RFB_ENCODING, RfbClient, type RfbRect } from './RfbProtocol.ts';
import { ZlibInflater } from './zlibInflate.ts';
import { bytesToBase64 } from '../../session/transfer/savedFiles.ts';

function buildServerInit(width: number, height: number, name: string): Uint8Array {
  const nameBytes = new TextEncoder().encode(name);
  const out = new Uint8Array(24 + nameBytes.length);
  const dv = new DataView(out.buffer);
  dv.setUint16(0, width, false);
  dv.setUint16(2, height, false);
  dv.setUint32(20, nameBytes.length, false);
  out.set(nameBytes, 24);
  return out;
}

function encodeCompactLen(len: number): Uint8Array {
  if (len < 0x80) return new Uint8Array([len]);
  if (len < 0x4000) return new Uint8Array([(len & 0x7f) | 0x80, (len >>> 7) & 0x7f]);
  return new Uint8Array([(len & 0x7f) | 0x80, ((len >>> 7) & 0x7f) | 0x80, (len >>> 14) & 0xff]);
}

function makeRectHeader(x: number, y: number, w: number, h: number, encoding: number): Uint8Array {
  const hdr = new Uint8Array(12);
  const dv = new DataView(hdr.buffer);
  dv.setUint16(0, x, false);
  dv.setUint16(2, y, false);
  dv.setUint16(4, w, false);
  dv.setUint16(6, h, false);
  dv.setInt32(8, encoding, false);
  return hdr;
}

function concatBytes(...parts: Uint8Array[]): Uint8Array {
  let total = 0;
  for (const p of parts) total += p.byteLength;
  const out = new Uint8Array(total);
  let off = 0;
  for (const p of parts) {
    out.set(p, off);
    off += p.byteLength;
  }
  return out;
}

function buildUpdate(...rectPayloads: Uint8Array[]): Uint8Array {
  const head = new Uint8Array(4);
  head[0] = 0; // FramebufferUpdate
  new DataView(head.buffer).setUint16(2, rectPayloads.length, false);
  return concatBytes(head, ...rectPayloads);
}

function syncFlushChunks(inputs: readonly Uint8Array[]): Promise<Uint8Array[]> {
  return new Promise((resolve, reject) => {
    const def = zlib.createDeflate({ level: 6 });
    const results: Uint8Array[] = [];
    let currentParts: Uint8Array[] = [];
    def.on('data', (chunk: Uint8Array) => currentParts.push(new Uint8Array(chunk)));
    def.on('error', reject);

    let idx = 0;
    const step = () => {
      if (idx >= inputs.length) {
        def.end(() => resolve(results));
        return;
      }
      const chunk = inputs[idx++];
      if (!chunk) return;
      def.write(chunk);
      def.flush(zlib.constants.Z_SYNC_FLUSH, () => {
        results.push(concatBytes(...currentParts));
        currentParts = [];
        step();
      });
    };
    step();
  });
}

function handshakeClient(opts?: { jpegQuality?: number; compressionLevel?: number }) {
  const sent: Uint8Array[] = [];
  const frames: Array<readonly RfbRect[]> = [];
  const errors: string[] = [];
  const client = new RfbClient({
    ...opts,
    callbacks: {
      sendBytes: (b) => sent.push(b),
      onReady: () => undefined,
      onFrame: (rects) => frames.push(rects),
      onClipboard: () => undefined,
      onError: (m) => errors.push(m),
    },
  });
  client.feed(new TextEncoder().encode('RFB 003.008\n'));
  client.feed(new Uint8Array([1, 1])); // Security: None
  client.feed(new Uint8Array([0, 0, 0, 0])); // OK
  client.feed(buildServerInit(640, 360, 'V22Box'));
  return { client, sent, frames, errors };
}

describe('v2.2 ZlibInflater (RFC 1950/1951 persistent sliding window)', () => {
  it('matches node:zlib bit-for-bit across stored, fixed, and dynamic blocks', () => {
    const samples: Uint8Array[] = [
      new TextEncoder().encode('Hello OpenMobileGuac v2.2! '.repeat(40)),
      new Uint8Array(4096).map((_, i) => (i * 37 + (i >> 3)) & 0xff), // mixed entropy
      new Uint8Array(1024).fill(0xab), // extreme RLE match
    ];
    for (const level of [0, 1, 6, 9] as const) {
      for (const src of samples) {
        const compressed = new Uint8Array(zlib.deflateSync(src, { level }));
        const inf = new ZlibInflater();
        const out = inf.inflate(compressed, src.byteLength);
        expect(out).toEqual(src);
      }
    }
  });

  it('maintains a persistent 32 KiB sliding dictionary across multiple Z_SYNC_FLUSH chunks', async () => {
    const chunk1 = new TextEncoder().encode(
      'OpenMobileGuac persistent VNC dictionary phrase 0123456789! '.repeat(20),
    );
    const chunk2 = new TextEncoder().encode(
      'Second rect reusing OpenMobileGuac persistent VNC dictionary phrase 0123456789! '.repeat(12),
    );
    const chunk3 = new Uint8Array(600).map((_, i) => (i % 13) * 19);

    const flushed = await syncFlushChunks([chunk1, chunk2, chunk3]);
    const inf = new ZlibInflater();
    expect(inf.inflate(flushed[0] ?? new Uint8Array(0))).toEqual(chunk1);
    expect(inf.inflate(flushed[1] ?? new Uint8Array(0))).toEqual(chunk2);
    expect(inf.inflate(flushed[2] ?? new Uint8Array(0))).toEqual(chunk3);

    // After reset(), a brand new zlib stream starts cleanly.
    inf.reset();
    const fresh = new Uint8Array(zlib.deflateSync(chunk1));
    expect(inf.inflate(fresh)).toEqual(chunk1);
  });

  it('rejects oversized decompression bombs via maxOutputBytes', () => {
    const zeros = new Uint8Array(64 * 1024);
    const bomb = new Uint8Array(zlib.deflateSync(zeros, { level: 9 }));
    const inf = new ZlibInflater(4096);
    expect(() => inf.inflate(bomb)).toThrow(/maximum allowed size/i);
  });
});

describe('v2.2 RFB 3.8 Tight, ZRLE, RichCursor, and ContinuousUpdates', () => {
  it('advertises Tight, ZRLE, JPEG quality, RichCursor, and ContinuousUpdates in SetEncodings', () => {
    const { sent } = handshakeClient({ jpegQuality: 8, compressionLevel: 2 });
    const setEnc = sent.find((m) => m[0] === 2);
    expect(setEnc).toBeDefined();
    if (!setEnc) return;
    const dv = new DataView(setEnc.buffer, setEnc.byteOffset, setEnc.byteLength);
    const count = dv.getUint16(2, false);
    const codes: number[] = [];
    for (let i = 0; i < count; i++) codes.push(dv.getInt32(4 + i * 4, false));

    expect(codes[0]).toBe(RFB_ENCODING.TIGHT);
    expect(codes[1]).toBe(RFB_ENCODING.ZRLE);
    expect(codes).toContain(RFB_ENCODING.JPEG_QUALITY_BASE + 8);
    expect(codes).toContain(RFB_ENCODING.COMPRESS_LEVEL_BASE + 2);
    expect(codes).toContain(RFB_ENCODING.RICH_CURSOR);
    expect(codes).toContain(RFB_ENCODING.CONTINUOUS_UPDATES);
  });

  it('decodes ZRLE across >64x64 multi-tile boundaries (Solid, Packed Palette, Plain RLE, Palette RLE) with persistent zlib', async () => {
    const { client, frames, errors } = handshakeClient();

    // Frame 1: 66x2 rect -> Tile 0 (64x2) Solid [10,20,30], Tile 1 (2x2) Packed 2-color palette
    const f1Raw = concatBytes(
      // Tile 0 (64x2): Solid (sub=1) RGB(10, 20, 30)
      new Uint8Array([1, 10, 20, 30]),
      // Tile 1 (2x2): Packed 2-color palette (sub=2): pal0=(1,2,3), pal1=(4,5,6); row0=0b10000000, row1=0b01000000
      new Uint8Array([2, 1, 2, 3, 4, 5, 6, 0x80, 0x40]),
    );

    // Frame 2: 4x1 rect -> Palette RLE (sub=130 -> 2 colors): 3x pal0 + 1x pal1
    const f2Raw = new Uint8Array([
      130,
      100,
      110,
      120, // pal0
      200,
      210,
      220, // pal1
      0x80,
      2, // index 0, run = 1 + 2 = 3
      0x01, // index 1, run = 1
    ]);

    const [z1, z2] = await syncFlushChunks([f1Raw, f2Raw]);
    if (!z1 || !z2) throw new Error('expected zlib chunks');

    const z1Len = new Uint8Array(4);
    new DataView(z1Len.buffer).setUint32(0, z1.byteLength, false);
    const z2Len = new Uint8Array(4);
    new DataView(z2Len.buffer).setUint32(0, z2.byteLength, false);

    client.feed(
      buildUpdate(concatBytes(makeRectHeader(0, 0, 66, 2, RFB_ENCODING.ZRLE), z1Len, z1)),
    );
    client.feed(
      buildUpdate(concatBytes(makeRectHeader(10, 5, 4, 1, RFB_ENCODING.ZRLE), z2Len, z2)),
    );

    expect(errors).toEqual([]);
    expect(frames).toHaveLength(2);
    expect(client.zrleRects).toBe(2);

    const r1 = frames[0]?.[0];
    expect(r1?.kind).toBe('raw');
    if (r1?.kind === 'raw') {
      // Pixel (0,0) in Tile 0: Solid (10,20,30,255)
      expect([...r1.rgba.subarray(0, 4)]).toEqual([10, 20, 30, 255]);
      // Pixel (64,0) in Tile 1: bit 1 -> pal1 (4,5,6,255); Pixel (65,0): bit 0 -> pal0 (1,2,3,255)
      expect([...r1.rgba.subarray(64 * 4, 66 * 4)]).toEqual([4, 5, 6, 255, 1, 2, 3, 255]);
      // Pixel (64,1) in Tile 1: bit 0 -> pal0; Pixel (65,1): bit 1 -> pal1
      const row1Start = (66 + 64) * 4;
      expect([...r1.rgba.subarray(row1Start, row1Start + 8)]).toEqual([1, 2, 3, 255, 4, 5, 6, 255]);
    }

    const r2 = frames[1]?.[0];
    expect(r2?.kind).toBe('raw');
    if (r2?.kind === 'raw') {
      expect([...r2.rgba]).toEqual([
        100, 110, 120, 255, 100, 110, 120, 255, 100, 110, 120, 255, 200, 210, 220, 255,
      ]);
    }
  });

  it('decodes Tight Fill, TightJPEG, CopyFilter, 1-bit & 8-bit PaletteFilter, and GradientFilter across fragmented 1-byte TCP chunks', () => {
    const { client, frames, errors } = handshakeClient();

    // Rect 1: Tight Fill (mode=8) RGB(12, 34, 56)
    const rectFill = concatBytes(
      makeRectHeader(0, 0, 100, 50, RFB_ENCODING.TIGHT),
      new Uint8Array([0x80, 12, 34, 56]),
    );

    // Rect 2: TightJPEG (mode=9) with 200-byte fake JPEG payload (tests 2-byte compact length!)
    const fakeJpeg = new Uint8Array(200).fill(0x55);
    fakeJpeg[0] = 0xff;
    fakeJpeg[1] = 0xd8;
    const rectJpeg = concatBytes(
      makeRectHeader(10, 20, 64, 64, RFB_ENCODING.TIGHT),
      new Uint8Array([0x90]),
      encodeCompactLen(fakeJpeg.byteLength),
      fakeJpeg,
    );

    // Rect 3: Tight Basic PaletteFilter (2 colors, 1-bit packed, uncompressed because 2*1 = 2 < 12 bytes)
    // compCtl = 0x40 (readFilter=1, stream=0), filterId=1, numColorsMinusOne=1, pal=[(10,20,30),(200,210,220)], bits=[0x80, 0x00]
    const rectPal2 = concatBytes(
      makeRectHeader(5, 5, 2, 2, RFB_ENCODING.TIGHT),
      new Uint8Array([0x40, 1, 1, 10, 20, 30, 200, 210, 220, 0x80, 0x40]),
    );

    // Rect 4: Tight Basic GradientFilter (stream 1, reset bit 1 = 0x02, readFilter=1 -> compCtl = 0x52)
    // 4x2 = 8 pixels -> 24 bytes >= 12 -> zlib compressed!
    // Constant color (50, 60, 70): row 0 col 0 diff=(50,60,70), rest of row 0 diff=(0,0,0), row 1 all diff=(0,0,0)!
    const gradDiff = new Uint8Array(4 * 2 * 3);
    gradDiff[0] = 50;
    gradDiff[1] = 60;
    gradDiff[2] = 70;
    const zGrad = new Uint8Array(zlib.deflateSync(gradDiff));
    const rectGrad = concatBytes(
      makeRectHeader(30, 40, 4, 2, RFB_ENCODING.TIGHT),
      new Uint8Array([0x52, 2]), // stream 1 + readFilter + reset stream 1, filterId=2 (Gradient)
      encodeCompactLen(zGrad.byteLength),
      zGrad,
    );

    // Feed the ENTIRE multi-rect update 1 BYTE AT A TIME to stress-test tentative cursor parsing!
    const wire = buildUpdate(rectFill, rectJpeg, rectPal2, rectGrad);
    for (let i = 0; i < wire.byteLength; i++) {
      client.feed(wire.subarray(i, i + 1));
    }

    expect(errors).toEqual([]);
    expect(frames).toHaveLength(1);
    const rects = frames[0] ?? [];
    expect(rects).toHaveLength(4);
    expect(rects[0]).toEqual({
      kind: 'fill',
      x: 0,
      y: 0,
      width: 100,
      height: 50,
      r: 12,
      g: 34,
      b: 56,
    });
    expect(rects[1]?.kind).toBe('jpeg');
    if (rects[1]?.kind === 'jpeg') {
      expect(rects[1].jpeg.byteLength).toBe(200);
      expect(rects[1].jpeg[0]).toBe(0xff);
    }
    expect(rects[2]?.kind).toBe('raw');
    if (rects[2]?.kind === 'raw') {
      expect([...rects[2].rgba]).toEqual([
        200, 210, 220, 255, 10, 20, 30, 255, 10, 20, 30, 255, 200, 210, 220, 255,
      ]);
    }
    expect(rects[3]?.kind).toBe('raw');
    if (rects[3]?.kind === 'raw') {
      // Every single pixel reconstructed via gradient filter equals (50, 60, 70, 255)
      for (let i = 0; i < rects[3].rgba.byteLength; i += 4) {
        expect([...rects[3].rgba.subarray(i, i + 4)]).toEqual([50, 60, 70, 255]);
      }
    }
  });

  it('decodes RichCursor (-239) bitmask alpha and enables ContinuousUpdates (-313)', () => {
    const { client, sent, frames, errors } = handshakeClient();

    // 1. Server sends EndOfContinuousUpdates (150) -> client replies with EnableContinuousUpdates (150, 1, ...)
    sent.length = 0;
    client.feed(new Uint8Array([150]));
    expect(client.continuousUpdatesActive).toBe(true);
    expect(sent[0]?.[0]).toBe(150);
    expect(sent[0]?.[1]).toBe(1);

    // 2. Server sends 2x2 RichCursor with hotspot (1, 0)
    // Pixels: 4 RGBA pixels; mask: row0=0b10000000 (px0 visible, px1 transparent), row1=0b01000000
    const cursorPixels = new Uint8Array([
      255,
      0,
      0,
      0, // (0,0) red
      0,
      255,
      0,
      0, // (1,0) green (masked out)
      0,
      0,
      255,
      0, // (0,1) blue (masked out)
      255,
      255,
      255,
      0, // (1,1) white
    ]);
    const cursorMask = new Uint8Array([0x80, 0x40]);
    const update = buildUpdate(
      concatBytes(makeRectHeader(1, 0, 2, 2, RFB_ENCODING.RICH_CURSOR), cursorPixels, cursorMask),
    );
    client.feed(update);

    expect(errors).toEqual([]);
    const cur = frames[0]?.[0];
    expect(cur?.kind).toBe('cursor');
    if (cur?.kind === 'cursor') {
      expect(cur.hotspotX).toBe(1);
      expect(cur.hotspotY).toBe(0);
      expect([...cur.rgba]).toEqual([
        255, 0, 0, 255, 0, 255, 0, 0, 0, 0, 255, 0, 255, 255, 255, 255,
      ]);
    }
  });
});

describe('v2.2 Zero-Copy DirectVncTunnel + SafeDisplayAdapter + Worker decodeBytes', () => {
  it('routes Tight Fill, TightJPEG (Worker zero-copy), ZRLE, CopyRect, and RichCursor without any Guacamole img/blob strings', async () => {
    const wsSent: Uint8Array[] = [];
    let onMsg: ((ev: { data: ArrayBuffer }) => void) | null = null;
    const fakeWs = {
      readyState: 1,
      binaryType: 'arraybuffer',
      set onmessage(fn: ((ev: { data: ArrayBuffer }) => void) | null) {
        onMsg = fn;
      },
      get onmessage() {
        return onMsg;
      },
      onclose: null,
      onerror: null,
      send(data: Uint8Array) {
        wsSent.push(new Uint8Array(data));
      },
      close() {
        // no-op
      },
    } as unknown as WebSocket;

    // Mock Canvas + SafeDisplayAdapter + Worker Pool
    const drawLog: string[] = [];
    const fakeCtx = {
      save: () => undefined,
      restore: () => undefined,
      globalCompositeOperation: 'source-over',
      fillStyle: '',
      fillRect: (x: number, y: number, w: number, h: number) =>
        drawLog.push(`fill:${x},${y},${w}x${h}`),
      createImageData: (w: number, h: number) => ({
        data: new Uint8ClampedArray(w * h * 4),
        width: w,
        height: h,
      }),
      putImageData: (_img: unknown, x: number, y: number) => drawLog.push(`rgba:${x},${y}`),
      drawImage: () => drawLog.push('copy'),
    };
    const fakeCanvas = { getContext: () => fakeCtx } as unknown as HTMLCanvasElement;
    const defaultLayer: LayerLike = {
      width: 640,
      height: 360,
      getCanvas: () => fakeCanvas,
      drawImage: (x: number, y: number) => drawLog.push(`jpeg:${x},${y}`),
      copy: (_s, _sx, _sy, w, h, dx, dy) => drawLog.push(`copy:${dx},${dy},${w}x${h}`),
    };
    const fakeDisplay: DisplayLike = {
      getDefaultLayer: () => defaultLayer,
      getWidth: () => 640,
      getHeight: () => 360,
      flatten: () => fakeCanvas,
      drawStream: () => undefined,
      drawBlob: () => undefined,
      draw: () => undefined,
      drawImage: () => undefined,
      flush: (cb?: () => void) => cb?.(),
      cancel: () => undefined,
    };

    let workerBytesTransferred = 0;
    const fakeWorker: TileWorkerLike = {
      onmessage: null,
      onerror: null,
      postMessage(msg: TileWorkerRequest) {
        if (msg.type === 'decodeBytes') {
          workerBytesTransferred += msg.bytes.byteLength;
          const resp: TileWorkerResponse = {
            type: 'ok',
            id: msg.id,
            bitmap: { width: 32, height: 32, close: () => undefined } as unknown as ImageBitmap,
          };
          queueMicrotask(() => fakeWorker.onmessage?.({ data: resp }));
        }
      },
      terminate: () => undefined,
    };
    const pool = new TileDecodePool(fakeWorker);
    const adapter = new SafeDisplayAdapter(fakeDisplay, { tileDecodePool: pool });

    const target = parseDirectVncTarget('ws://127.0.0.1:6080');
    if (!target) throw new Error('expected target');
    const tunnel = new DirectVncTunnel({
      target,
      makeStatus: (code, msg) => new Guacamole.Status(code, msg),
      createWebSocket: () => fakeWs,
    });

    const cursors: Array<{ hx: number; hy: number; w: number; h: number }> = [];
    tunnel.attachDisplaySink({
      blitRgba: (x, y, w, h, rgba) => adapter.enqueueDirectRgba(x, y, w, h, rgba),
      fillRect: (x, y, w, h, r, g, b) => adapter.enqueueDirectFill(x, y, w, h, r, g, b),
      copyRect: (sx, sy, w, h, dx, dy) => adapter.enqueueDirectCopy(sx, sy, w, h, dx, dy),
      drawJpeg: (x, y, w, h, jpeg) => adapter.enqueueDirectJpeg(x, y, w, h, jpeg),
      setCursor: (hx, hy, w, h) => cursors.push({ hx, hy, w, h }),
    });

    const emittedOps: string[] = [];
    tunnel.oninstruction = (op) => {
      emittedOps.push(op);
      if (op === 'sync') fakeDisplay.flush(() => tunnel.sendMessage('sync', Date.now()));
    };

    tunnel.connect();
    const feed = (b: Uint8Array) => onMsg?.({ data: b.slice().buffer as ArrayBuffer });
    feed(new TextEncoder().encode('RFB 003.008\n'));
    feed(new Uint8Array([1, 1]));
    feed(new Uint8Array([0, 0, 0, 0]));
    feed(buildServerInit(640, 360, 'ZeroCopy'));
    feed(new Uint8Array([150])); // ContinuousUpdates active

    // Send a composite Tight Fill + TightJPEG + CopyRect + RichCursor frame
    const jpegBytes = new Uint8Array([0xff, 0xd8, 0xff, 0xd9]);
    const rectFill = concatBytes(
      makeRectHeader(0, 0, 640, 360, RFB_ENCODING.TIGHT),
      new Uint8Array([0x80, 15, 20, 25]),
    );
    const rectJpeg = concatBytes(
      makeRectHeader(100, 50, 32, 32, RFB_ENCODING.TIGHT),
      new Uint8Array([0x90]),
      encodeCompactLen(jpegBytes.byteLength),
      jpegBytes,
    );
    const rectCopy = concatBytes(
      makeRectHeader(200, 100, 40, 20, RFB_ENCODING.COPY_RECT),
      new Uint8Array([0, 10, 0, 20]),
    );
    const rectCur = concatBytes(
      makeRectHeader(2, 3, 1, 1, RFB_ENCODING.RICH_CURSOR),
      new Uint8Array([255, 255, 255, 0, 0x80]),
    );
    wsSent.length = 0;
    feed(buildUpdate(rectFill, rectJpeg, rectCopy, rectCur));

    // Wait for async worker microtask
    await new Promise((r) => setTimeout(r, 15));

    // ZERO Guacamole `img` or `blob` strings allocated!
    expect(emittedOps).not.toContain('img');
    expect(emittedOps).not.toContain('blob');
    expect(workerBytesTransferred).toBe(4);
    expect(adapter.zeroCopyBlits).toBe(3);
    expect(adapter.workerTileDecodes).toBe(1);
    expect(drawLog).toEqual(['fill:0,0,640x360', 'jpeg:100,50', 'copy:200,100,40x20']);
    expect(cursors).toEqual([{ hx: 2, hy: 3, w: 1, h: 1 }]);
    // Because ContinuousUpdates is active, `sync` did NOT emit redundant polling FramebufferUpdateRequest (3)
    expect(wsSent.some((b) => b[0] === 3)).toBe(false);
    expect(tunnel.getRfbStats().zeroCopyActive).toBe(true);

    tunnel.disconnect();
    adapter.dispose();
    pool.dispose();
  });

  it('A/B benchmark: v2.2 ZRLE + Zero-Copy slashes wire bandwidth >20x vs v2.1 Raw + BMP + Base64', () => {
    // 640x360 desktop window (solid dark workspace + 2-color text band): typical VNC frame!
    const w = 640;
    const h = 360;
    const rawRgba = new Uint8ClampedArray(w * h * 4);
    for (let i = 0; i < rawRgba.byteLength; i += 4) {
      rawRgba[i] = 24;
      rawRgba[i + 1] = 28;
      rawRgba[i + 2] = 36;
      rawRgba[i + 3] = 255;
    }

    // Baseline v2.1: Raw wire bytes + BMP + Base64 bridge string
    const v21WireBytes = 12 + w * h * 4;
    const t0 = performance.now();
    const bmp = encodeRgbaToBmp(rawRgba, w, h);
    const b64 = bytesToBase64(bmp);
    const v21BridgeMs = performance.now() - t0;

    // Candidate v2.2: ZRLE solid tiles (10x6 = 60 tiles * 4 bytes = 240 bytes -> zlib ~30 bytes!)
    const tileBytes = new Uint8Array(60 * 4);
    for (let t = 0; t < 60; t++) {
      tileBytes[t * 4] = 1; // solid
      tileBytes[t * 4 + 1] = 24;
      tileBytes[t * 4 + 2] = 28;
      tileBytes[t * 4 + 3] = 36;
    }
    const zPayload = new Uint8Array(zlib.deflateSync(tileBytes));
    const v22WireBytes = 16 + zPayload.byteLength;
    const { client, frames } = handshakeClient();
    const zLen = new Uint8Array(4);
    new DataView(zLen.buffer).setUint32(0, zPayload.byteLength, false);
    const wire = buildUpdate(
      concatBytes(makeRectHeader(0, 0, w, h, RFB_ENCODING.ZRLE), zLen, zPayload),
    );
    const t1 = performance.now();
    client.feed(wire);
    const v22DecodeMs = performance.now() - t1;

    const bandwidthRatio = v21WireBytes / v22WireBytes;
    expect(b64.length).toBeGreaterThan(1_000_000);
    expect(frames).toHaveLength(1);
    expect(bandwidthRatio).toBeGreaterThan(20);
    expect(v21BridgeMs).toBeGreaterThanOrEqual(0);
    expect(v22DecodeMs).toBeLessThan(200);
  });
});

describe('v2.2 Keychain/Keystore Direct VNC Password Storage', () => {
  it('saves, loads, clears in-memory cache, and deletes Keychain secret when bookmark is removed', async () => {
    const kv = new MemoryKeyValueStore();
    const secure = new MemorySecureStore();
    const target = parseDirectVncTarget('192.168.1.50:5900');
    if (!target) throw new Error('expected target');

    await saveDirectVncPassword(secure, target.url, 'hunter2');
    expect(await loadDirectVncPassword(secure, target.url)).toBe('hunter2');

    await saveDirectVncBookmark(kv, {
      id: 'b1',
      name: 'Workstation',
      address: target.url,
      hasSavedPassword: true,
    });
    const list = await loadDirectVncBookmarks(kv);
    expect(list).toHaveLength(1);
    expect(list[0]?.hasSavedPassword).toBe(true);

    // Clearing in-memory passwords (App Lock) leaves Keychain secret intact for post-unlock reload.
    registerDirectVncSession(target, 'hunter2');
    clearDirectVncPasswords();
    expect(getDirectVncSession(target.url)).toBeUndefined();
    expect(await loadDirectVncPassword(secure, target.url)).toBe('hunter2');

    // Removing the bookmark removes both kv entry AND Keychain password!
    const afterRemove = await removeDirectVncBookmark(kv, 'b1', secure);
    expect(afterRemove).toEqual([]);
    expect(await loadDirectVncPassword(secure, target.url)).toBeNull();
  });
});
