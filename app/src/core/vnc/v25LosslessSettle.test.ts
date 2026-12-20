/**
 * OpenMobileGuac v2.5 Seamless Direct VNC "Lossless Text Settle" Test Suite:
 * - RfbClient.setEncodings lossless-only mode (omitting -32..-23 per RFB Tight spec),
 *   restoring JPEG quality on demand, and zero wire chatter on redundant calls.
 * - AdaptiveVncQuality raised motion bounds (Q=7/8), 160 ms saccadic settle window,
 *   JPEG-only tight clamped union dirty rect tracking, cancellation on new motion/JPEG,
 *   'low' preset & severe-RTT (>= 140 ms) suppression, lossless persistence across small
 *   typing/cursor updates, immediate TightJPEG resumption on sustained motion, and cleanup.
 * - Worker (`rfbWorker.ts` + `RfbWorkerClient.ts`) `losslessOnly` & `framePainted.jpegBounds`
 *   plumbing (excluding lossless rects from `jpegBounds`).
 * - End-to-end `DirectVncTunnel` wire verification proving `SetEncodings` (lossless) +
 *   targeted non-incremental `FramebufferUpdateRequest(x, y, w, h)` fire seamlessly on settle.
 */

import { afterEach, describe, expect, it, vi } from 'vitest';
import { TunnelState } from '../transport/TunnelLike.ts';
import {
  AdaptiveVncQuality,
  adaptiveIdleQuality,
  type AdaptiveDirtyRect,
} from './adaptiveQuality.ts';
import { DirectVncTunnel } from './DirectVncTunnel.ts';
import { RFB_ENCODING, RFB_SECURITY, RfbClient } from './RfbProtocol.ts';
import {
  RfbWorkerClient,
  type RfbFramePaintedInfo,
  type RfbWorkerLike,
} from './RfbWorkerClient.ts';
import {
  attachRfbWorkerScope,
  type RfbWorkerCommand,
  type RfbWorkerEvent,
  type RfbWorkerScopeLike,
} from './rfbWorker.ts';

function concatBytes(...parts: readonly Uint8Array[]): Uint8Array<ArrayBuffer> {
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

function buildServerInit(width: number, height: number, name: string): Uint8Array<ArrayBuffer> {
  const nameBytes = new TextEncoder().encode(name);
  const out = new Uint8Array(24 + nameBytes.length);
  const dv = new DataView(out.buffer);
  dv.setUint16(0, width, false);
  dv.setUint16(2, height, false);
  dv.setUint32(20, nameBytes.length, false);
  out.set(nameBytes, 24);
  return out;
}

function buildHandshakeNone(
  width: number,
  height: number,
  name = 'LosslessDesk',
): Uint8Array<ArrayBuffer> {
  const banner = new TextEncoder().encode('RFB 003.008\n');
  const secTypes = new Uint8Array([1, RFB_SECURITY.NONE]);
  const secResult = new Uint8Array([0, 0, 0, 0]);
  return concatBytes(banner, secTypes, secResult, buildServerInit(width, height, name));
}

function encodeCompactLen(len: number): Uint8Array<ArrayBuffer> {
  if (len < 0x80) return new Uint8Array([len]);
  if (len < 0x4000) return new Uint8Array([(len & 0x7f) | 0x80, (len >>> 7) & 0x7f]);
  return new Uint8Array([(len & 0x7f) | 0x80, ((len >>> 7) & 0x7f) | 0x80, (len >>> 14) & 0xff]);
}

function makeRectHeader(
  x: number,
  y: number,
  w: number,
  h: number,
  encoding: number,
): Uint8Array<ArrayBuffer> {
  const hdr = new Uint8Array(12);
  const dv = new DataView(hdr.buffer);
  dv.setUint16(0, x, false);
  dv.setUint16(2, y, false);
  dv.setUint16(4, w, false);
  dv.setUint16(6, h, false);
  dv.setInt32(8, encoding, false);
  return hdr;
}

function makeTightFillRect(
  x: number,
  y: number,
  w: number,
  h: number,
  r: number,
  g: number,
  b: number,
): Uint8Array<ArrayBuffer> {
  return concatBytes(
    makeRectHeader(x, y, w, h, RFB_ENCODING.TIGHT),
    new Uint8Array([0x80, r, g, b]),
  );
}

function makeTightJpegRect(
  x: number,
  y: number,
  w: number,
  h: number,
  jpegBytes: Uint8Array = new Uint8Array([0xff, 0xd8, 0xff, 0xd9]),
): Uint8Array<ArrayBuffer> {
  return concatBytes(
    makeRectHeader(x, y, w, h, RFB_ENCODING.TIGHT),
    new Uint8Array([0x90]),
    encodeCompactLen(jpegBytes.byteLength),
    jpegBytes,
  );
}

function buildFramebufferUpdate(...rects: readonly Uint8Array[]): Uint8Array<ArrayBuffer> {
  const head = new Uint8Array(4);
  head[0] = 0; // FramebufferUpdate
  new DataView(head.buffer).setUint16(2, rects.length, false);
  return concatBytes(head, ...rects);
}

interface ParsedSetEncodings {
  readonly type: 'setEncodings';
  readonly encodings: readonly number[];
}

interface ParsedFbur {
  readonly type: 'fbur';
  readonly incremental: boolean;
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
}

type ParsedWireMsg = ParsedSetEncodings | ParsedFbur;

/** Parse SetEncodings (msg 2) and FramebufferUpdateRequest (msg 3) out of coalesced wire blobs. */
function parseClientMessages(chunks: readonly Uint8Array[]): ParsedWireMsg[] {
  const all = concatBytes(...chunks);
  const out: ParsedWireMsg[] = [];
  const dv = new DataView(all.buffer, all.byteOffset, all.byteLength);
  let pos = 0;

  while (pos < all.byteLength) {
    const t = all[pos];
    if (t === 0 && pos + 20 <= all.byteLength) {
      // SetPixelFormat (20 bytes)
      pos += 20;
      continue;
    }
    if (t === 2 && pos + 4 <= all.byteLength) {
      // SetEncodings
      const count = dv.getUint16(pos + 2, false);
      const end = pos + 4 + count * 4;
      if (end > all.byteLength) break;
      const encodings: number[] = [];
      for (let i = 0; i < count; i++) {
        encodings.push(dv.getInt32(pos + 4 + i * 4, false));
      }
      out.push({ type: 'setEncodings', encodings });
      pos = end;
      continue;
    }
    if (t === 3 && pos + 10 <= all.byteLength) {
      // FramebufferUpdateRequest
      out.push({
        type: 'fbur',
        incremental: all[pos + 1] !== 0,
        x: dv.getUint16(pos + 2, false),
        y: dv.getUint16(pos + 4, false),
        width: dv.getUint16(pos + 6, false),
        height: dv.getUint16(pos + 8, false),
      });
      pos += 10;
      continue;
    }
    // Skip handshake / unknown bytes cleanly
    pos += 1;
  }
  return out;
}

function hasJpegQualityPseudoEncoding(encodings: readonly number[]): boolean {
  return encodings.some(
    (e) => e >= RFB_ENCODING.JPEG_QUALITY_BASE && e <= RFB_ENCODING.JPEG_QUALITY_BASE + 9,
  );
}

function createInMemoryWorkerPair(): {
  readonly worker: RfbWorkerLike;
} {
  let workerToMain: ((ev: { readonly data: RfbWorkerEvent }) => void) | null = null;
  let mainToWorker: ((ev: { readonly data: RfbWorkerCommand }) => void) | null = null;

  const scope: RfbWorkerScopeLike = {
    get onmessage() {
      return mainToWorker;
    },
    set onmessage(fn) {
      mainToWorker = fn;
    },
    postMessage(message) {
      workerToMain?.({ data: message });
    },
  };

  attachRfbWorkerScope(scope);

  const worker: RfbWorkerLike = {
    get onmessage() {
      return workerToMain;
    },
    set onmessage(fn) {
      workerToMain = fn;
    },
    onerror: null,
    postMessage(message) {
      mainToWorker?.({ data: message });
    },
    terminate() {
      workerToMain = null;
      mainToWorker = null;
    },
  };

  return { worker };
}

class MockBinaryWebSocket {
  readyState = 1;
  binaryType = 'arraybuffer';
  onmessage: ((ev: { readonly data: ArrayBuffer }) => void) | null = null;
  onclose: (() => void) | null = null;
  onerror: (() => void) | null = null;
  readonly sent: Uint8Array[] = [];

  send(data: Uint8Array | ArrayBuffer): void {
    if (data instanceof Uint8Array) {
      this.sent.push(data.slice());
    } else {
      this.sent.push(new Uint8Array(data).slice());
    }
  }

  close(): void {
    this.readyState = 3;
  }

  emitServerBytes(bytes: Uint8Array): void {
    const copy = bytes.slice();
    this.onmessage?.({ data: copy.buffer });
  }
}

describe('RfbClient lossless-only SetEncodings (v2.5)', () => {
  it('omits -32..-23 JPEG quality pseudo-encoding when losslessOnly=true, keeps core encodings, deduplicates no-ops, and restores JPEG when losslessOnly=false', () => {
    const sent: Uint8Array[] = [];
    const client = new RfbClient({
      jpegQuality: 9,
      compressionLevel: 2,
      callbacks: {
        sendBytes: (b) => sent.push(b.slice()),
        onReady: () => undefined,
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onError: (msg) => {
          throw new Error(msg);
        },
      },
    });

    client.feed(buildHandshakeNone(1280, 720));
    expect(client.isLosslessOnly).toBe(false);
    expect(client.currentJpegQuality).toBe(9);

    const initialSetEnc = parseClientMessages(sent).filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    expect(initialSetEnc).toHaveLength(1);
    expect(initialSetEnc[0]?.encodings).toContain(RFB_ENCODING.JPEG_QUALITY_BASE + 9);

    // Switch to lossless-only mode
    const beforeLossless = sent.length;
    client.setEncodings(undefined, undefined, true);
    expect(client.isLosslessOnly).toBe(true);

    const losslessMsgs = parseClientMessages(sent.slice(beforeLossless)).filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    expect(losslessMsgs).toHaveLength(1);
    const enc = losslessMsgs[0]?.encodings ?? [];
    expect(hasJpegQualityPseudoEncoding(enc)).toBe(false);
    expect(enc).toContain(RFB_ENCODING.TIGHT);
    expect(enc).toContain(RFB_ENCODING.ZRLE);
    expect(enc).toContain(RFB_ENCODING.COPY_RECT);
    expect(enc).toContain(RFB_ENCODING.RAW);
    expect(enc).toContain(RFB_ENCODING.COMPRESS_LEVEL_BASE + 2);
    expect(enc).toContain(RFB_ENCODING.CONTINUOUS_UPDATES);
    expect(enc).toContain(RFB_ENCODING.RICH_CURSOR);
    expect(enc).toContain(RFB_ENCODING.FENCE);
    expect(enc).toContain(RFB_ENCODING.EXTENDED_CLIPBOARD);
    expect(enc).toContain(RFB_ENCODING.LAST_RECT);

    // Repeated identical lossless calls (and JPEG quality updates while lossless) produce ZERO wire chatter
    const countAfterLossless = sent.length;
    client.setEncodings(undefined, undefined, true);
    client.setEncodings(7, undefined, true);
    client.setEncodings(7, 2, true);
    expect(sent.length).toBe(countAfterLossless);
    expect(client.currentJpegQuality).toBe(7);
    expect(client.isLosslessOnly).toBe(true);

    // Re-enable TightJPEG with Q=7 -> emits exactly one SetEncodings with JPEG_QUALITY_BASE + 7 (-25)
    client.setEncodings(7, undefined, false);
    expect(client.isLosslessOnly).toBe(false);
    const restoredMsgs = parseClientMessages(sent.slice(countAfterLossless)).filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    expect(restoredMsgs).toHaveLength(1);
    expect(restoredMsgs[0]?.encodings).toContain(RFB_ENCODING.JPEG_QUALITY_BASE + 7);

    // Repeated identical JPEG call is also a clean no-op
    const countAfterRestore = sent.length;
    client.setEncodings(7, 2, false);
    client.setEncodings(undefined, undefined, false);
    expect(sent.length).toBe(countAfterRestore);
  });
});

describe('AdaptiveVncQuality Seamless Lossless Text Settle (v2.5)', () => {
  afterEach(() => {
    vi.useRealTimers();
  });

  it('uses raised motion-clean quality bounds across all presets', () => {
    expect(adaptiveIdleQuality('low')).toBe(6);
    expect(adaptiveIdleQuality('fast')).toBe(9);
    expect(adaptiveIdleQuality('auto')).toBe(9);
    expect(adaptiveIdleQuality('best')).toBe(9);

    const fastChanges: number[] = [];
    const fast = new AdaptiveVncQuality({
      basePreset: 'fast',
      onQualityChange: (q) => fastChanges.push(q),
    });
    fast.onFrameMotion(0.3, 1000);
    expect(fast.currentQuality).toBe(7);
    expect(fastChanges).toEqual([7]);
    fast.dispose();

    const bestChanges: number[] = [];
    const best = new AdaptiveVncQuality({
      basePreset: 'best',
      onQualityChange: (q) => bestChanges.push(q),
    });
    best.onFrameMotion(0.3, 1000);
    expect(best.currentQuality).toBe(8);
    expect(bestChanges).toEqual([8]);
    best.dispose();
  });

  it('fires ZERO lossless settles when frames contain no TightJPEG rects', () => {
    vi.useFakeTimers();
    const settles: AdaptiveDirtyRect[] = [];
    const modeChanges: boolean[] = [];

    const controller = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: () => undefined,
      onLosslessSettle: (rect) => settles.push(rect),
      onLosslessModeChange: (lossless) => modeChanges.push(lossless),
    });

    // Rapid motion with ONLY lossless Tight/ZRLE/Fill rects (onJpegRects never called)
    controller.onFrameMotion(0.5, 1000);
    vi.advanceTimersByTime(1000);

    expect(settles).toEqual([]);
    expect(modeChanges).toEqual([]);
    expect(controller.isLosslessMode).toBe(false);
    expect(controller.hasPendingJpegDamage).toBe(false);
    controller.dispose();
  });

  it('computes a tight clamped union bounding box of ONLY TightJPEG rects and fires at exactly 160 ms', () => {
    vi.useFakeTimers();
    const settles: AdaptiveDirtyRect[] = [];
    const modeChanges: boolean[] = [];
    const qualityChanges: number[] = [];

    const controller = new AdaptiveVncQuality({
      basePreset: 'fast',
      onQualityChange: (q) => qualityChanges.push(q),
      onLosslessSettle: (rect) => settles.push(rect),
      onLosslessModeChange: (lossless) => modeChanges.push(lossless),
    });

    // Rapid motion burst with out-of-bounds and multiple JPEG rects
    controller.onFrameMotion(0.35, 1000);
    controller.onJpegRects(
      [
        { x: -10, y: 20, width: 110, height: 80 }, // clamps to x: [0..100], y: [20..100]
        { x: 300, y: 250, width: 600, height: 400 }, // clamps to x: [300..800], y: [250..600]
        { x: 50, y: 50, width: 0, height: 10 }, // degenerate -> ignored
      ],
      800,
      600,
      1000,
    );
    expect(controller.hasPendingJpegDamage).toBe(true);
    expect(qualityChanges).toEqual([7]);

    // 1 ms before 160 ms saccadic settle window -> must NOT fire yet
    vi.advanceTimersByTime(159);
    expect(settles).toEqual([]);
    expect(modeChanges).toEqual([]);
    expect(controller.isLosslessMode).toBe(false);

    // Exactly at 160 ms -> fires lossless mode + clamped union rect (NOT delayed by 350 ms cooldown!)
    vi.advanceTimersByTime(1);
    expect(controller.isLosslessMode).toBe(true);
    expect(controller.hasPendingJpegDamage).toBe(false);
    expect(modeChanges).toEqual([true]);
    expect(settles).toEqual([{ x: 0, y: 20, width: 800, height: 580 }]);

    // After cooldown expires (350 ms), must NOT emit onQualityChange while in lossless mode
    vi.advanceTimersByTime(500);
    expect(qualityChanges).toEqual([7]);
    expect(controller.currentQuality).toBe(9);
    expect(controller.isLosslessMode).toBe(true);
    controller.dispose();
  });

  it('cancels pending settle cleanly when new motion or JPEG damage arrives before 160 ms', () => {
    vi.useFakeTimers();
    const settles: AdaptiveDirtyRect[] = [];
    const modeChanges: boolean[] = [];

    const controller = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: () => undefined,
      onLosslessSettle: (rect) => settles.push(rect),
      onLosslessModeChange: (lossless) => modeChanges.push(lossless),
    });

    // Idle JPEG rect at t=0
    controller.onJpegRects([{ x: 10, y: 10, width: 100, height: 50 }], 1920, 1080);
    vi.advanceTimersByTime(120);
    expect(settles).toEqual([]);

    // New rapid motion arrives before 160 ms -> cancels idle settle!
    controller.onFrameMotion(0.4);
    vi.advanceTimersByTime(100);
    expect(settles).toEqual([]);
    expect(controller.isLosslessMode).toBe(false);

    // Another JPEG rect arrives during motion -> extends union bbox & pushes settle deadline
    controller.onJpegRects([{ x: 200, y: 300, width: 150, height: 100 }], 1920, 1080);

    // 60 ms later (160 ms since motion, only 60 ms since second JPEG rect) -> waits remaining 100 ms
    vi.advanceTimersByTime(60);
    expect(settles).toEqual([]);

    vi.advanceTimersByTime(99);
    expect(settles).toEqual([]);

    // Exactly 160 ms after second JPEG rect -> settles with union of both rects
    vi.advanceTimersByTime(1);
    expect(modeChanges).toEqual([true]);
    expect(settles).toEqual([{ x: 10, y: 10, width: 340, height: 390 }]);
    controller.dispose();
  });

  it('disables lossless settle on low preset and suppresses it under severe RTT (>= 140 ms)', () => {
    vi.useFakeTimers();
    const lowSettles: AdaptiveDirtyRect[] = [];
    const lowController = new AdaptiveVncQuality({
      basePreset: 'low',
      onQualityChange: () => undefined,
      onLosslessSettle: (rect) => lowSettles.push(rect),
    });

    lowController.onJpegRects([{ x: 0, y: 0, width: 400, height: 300 }], 1280, 720);
    vi.advanceTimersByTime(500);
    expect(lowSettles).toEqual([]);
    expect(lowController.isLosslessMode).toBe(false);
    lowController.dispose();

    // Severe RTT (>= 140 ms) on 'auto' suppresses lossless settle
    const rttSettles: AdaptiveDirtyRect[] = [];
    const rttModes: boolean[] = [];
    const rttController = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: () => undefined,
      onLosslessSettle: (rect) => rttSettles.push(rect),
      onLosslessModeChange: (lossless) => rttModes.push(lossless),
    });

    rttController.onRttSample(140);
    rttController.onJpegRects([{ x: 0, y: 0, width: 400, height: 300 }], 1280, 720);
    vi.advanceTimersByTime(500);
    expect(rttSettles).toEqual([]);
    expect(rttModes).toEqual([]);
    expect(rttController.isLosslessMode).toBe(false);
    expect(rttController.hasPendingJpegDamage).toBe(false);
    rttController.dispose();
  });

  it('stays lossless across small typing/cursor updates and resumes TightJPEG on sustained rapid motion', () => {
    vi.useFakeTimers();
    const settles: AdaptiveDirtyRect[] = [];
    const modeChanges: boolean[] = [];
    const qualityChanges: number[] = [];

    const controller = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: (q) => qualityChanges.push(q),
      onLosslessSettle: (rect) => settles.push(rect),
      onLosslessModeChange: (lossless) => modeChanges.push(lossless),
    });

    // Initial JPEG rect settles into lossless mode at 160 ms
    controller.onJpegRects([{ x: 50, y: 60, width: 200, height: 100 }], 1920, 1080);
    vi.advanceTimersByTime(160);
    expect(controller.isLosslessMode).toBe(true);
    expect(modeChanges).toEqual([true]);
    expect(settles).toHaveLength(1);

    // Small interactions (typing, blinking cursor, hover) must STAY lossless
    controller.onFrameMotion(0.01);
    controller.onFrameMotion(0.02);
    controller.onFrameMotion(0.04);
    vi.advanceTimersByTime(500);
    expect(controller.isLosslessMode).toBe(true);
    expect(modeChanges).toEqual([true]);
    expect(qualityChanges).toEqual([]);

    // Late in-flight JPEG rect arriving while already lossless settles without re-emitting modeChanges(true)
    controller.onJpegRects([{ x: 100, y: 120, width: 64, height: 32 }], 1920, 1080);
    vi.advanceTimersByTime(160);
    expect(modeChanges).toEqual([true]);
    expect(settles).toEqual([
      { x: 50, y: 60, width: 200, height: 100 },
      { x: 100, y: 120, width: 64, height: 32 },
    ]);

    // Sustained rapid motion (scrolling) immediately exits lossless mode and drops to Q=7
    controller.onFrameMotion(0.35);
    expect(controller.isLosslessMode).toBe(false);
    expect(modeChanges).toEqual([true, false]);
    expect(qualityChanges).toEqual([7]);

    controller.dispose();
  });

  it('clears pending lossless settle timer on dispose() and setManualQuality()', () => {
    vi.useFakeTimers();
    const settles: AdaptiveDirtyRect[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'best',
      onQualityChange: () => undefined,
      onLosslessSettle: (rect) => settles.push(rect),
    });

    controller.onJpegRects([{ x: 0, y: 0, width: 100, height: 100 }], 800, 600);
    controller.setManualQuality(5);
    vi.advanceTimersByTime(500);
    expect(settles).toEqual([]);

    // Fresh controller disposed before 160 ms
    const c2 = new AdaptiveVncQuality({
      basePreset: 'best',
      onQualityChange: () => undefined,
      onLosslessSettle: (rect) => settles.push(rect),
    });
    c2.onJpegRects([{ x: 0, y: 0, width: 100, height: 100 }], 800, 600);
    c2.dispose();
    vi.advanceTimersByTime(500);
    expect(settles).toEqual([]);
  });
});

describe('RFB worker jpegBounds & losslessOnly plumbing (v2.5)', () => {
  afterEach(() => {
    vi.restoreAllMocks();
  });

  it('forwards losslessOnly in setEncodings and reports tight jpegBounds on framePainted only when JPEG/bitmap rects exist', async () => {
    const { worker } = createInMemoryWorkerPair();
    const sent: Uint8Array[] = [];
    const painted: RfbFramePaintedInfo[] = [];

    const mockBitmap = { width: 120, height: 80, close: vi.fn<() => void>() };
    const origCreateBitmap = globalThis.createImageBitmap;
    vi.stubGlobal(
      'createImageBitmap',
      vi.fn(async () => mockBitmap as unknown as ImageBitmap),
    );

    try {
      const client = new RfbWorkerClient({
        worker,
        jpegQuality: 9,
        callbacks: {
          sendBytes: (b) => sent.push(b.slice()),
          onReady: () => undefined,
          onFrame: () => undefined,
          onFramePainted: (info) => painted.push(info),
          onClipboard: () => undefined,
          onError: (msg) => {
            throw new Error(msg);
          },
        },
      });

      const fakeCtx = {
        fillStyle: '',
        fillRect: vi.fn(),
        drawImage: vi.fn(),
        putImageData: vi.fn(),
      };
      const fakeCanvas = {
        width: 800,
        height: 600,
        getContext: vi.fn(() => fakeCtx),
      } as unknown as OffscreenCanvas;

      client.attachCanvas(fakeCanvas, 800, 600);
      client.feed(buildHandshakeNone(800, 600));

      // 1) Lossless-only Fill frame -> framePainted has NO jpegBounds!
      client.feed(buildFramebufferUpdate(makeTightFillRect(0, 0, 800, 600, 20, 30, 40)));
      expect(painted).toHaveLength(1);
      expect(painted[0]?.jpegBounds).toBeUndefined();

      // 2) Mixed Fill + 2 TightJPEG rects -> jpegBounds covers ONLY the 2 JPEG rects!
      client.feed(
        buildFramebufferUpdate(
          makeTightFillRect(0, 0, 800, 600, 10, 10, 10),
          makeTightJpegRect(40, 50, 120, 80),
          makeTightJpegRect(200, 100, 100, 90),
        ),
      );
      await vi.waitFor(() => {
        expect(painted).toHaveLength(2);
      });
      expect(painted[1]?.jpegBounds).toEqual({ x: 40, y: 50, width: 260, height: 140 });

      // 3) setEncodings losslessOnly=true -> omits JPEG pseudo-encoding on wire & sets stats.losslessOnly
      const before = sent.length;
      client.setEncodings(undefined, undefined, true);
      expect(client.isLosslessOnly).toBe(true);
      const msgs = parseClientMessages(sent.slice(before)).filter(
        (m): m is ParsedSetEncodings => m.type === 'setEncodings',
      );
      expect(msgs).toHaveLength(1);
      expect(hasJpegQualityPseudoEncoding(msgs[0]?.encodings ?? [])).toBe(false);

      client.dispose();
    } finally {
      vi.stubGlobal('createImageBitmap', origCreateBitmap);
    }
  });
});

describe('DirectVncTunnel end-to-end Seamless Lossless Text Settle (v2.5)', () => {
  afterEach(() => {
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('emits SetEncodings (lossless) + targeted non-incremental FramebufferUpdateRequest on settle, skips lossless frames, and resumes JPEG on new motion', async () => {
    vi.useFakeTimers();
    let mockWs: MockBinaryWebSocket | null = null;

    const tunnel = new DirectVncTunnel({
      target: { scheme: 'ws', host: '127.0.0.1', port: 5900, url: 'ws://127.0.0.1:5900' },
      jpegQuality: 9,
      qualityPreset: 'auto',
      useWorker: false,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
      createWebSocket: () => {
        mockWs = new MockBinaryWebSocket();
        return mockWs as unknown as WebSocket;
      },
    });

    tunnel.connect();
    expect(mockWs).not.toBeNull();
    if (!mockWs) throw new Error('MockBinaryWebSocket was not created');
    const ws: MockBinaryWebSocket = mockWs;

    // Complete RFB 3.8 handshake -> tunnel OPEN
    ws.emitServerBytes(buildHandshakeNone(800, 600, 'CrispTextDesktop'));
    await Promise.resolve();
    expect(tunnel.state).toBe(TunnelState.OPEN);

    const baselineSent = ws.sent.length;

    // 1) Pure lossless Tight Fill frames -> must emit ZERO lossless SetEncodings and ZERO non-incremental FBUR
    ws.emitServerBytes(buildFramebufferUpdate(makeTightFillRect(0, 0, 100, 100, 255, 255, 255)));
    vi.advanceTimersByTime(500);
    await Promise.resolve();
    expect(ws.sent.length).toBe(baselineSent);

    ws.emitServerBytes(buildFramebufferUpdate(makeTightFillRect(0, 0, 800, 600, 255, 255, 255)));
    // Wait for both 350 ms restore + 350 ms post-restore cooldown so phase 2 starts fresh
    vi.advanceTimersByTime(800);
    await Promise.resolve();
    const losslessOnlyMsgs = parseClientMessages(ws.sent.slice(baselineSent));
    expect(
      losslessOnlyMsgs.filter((m): m is ParsedFbur => m.type === 'fbur' && !m.incremental),
    ).toEqual([]);
    expect(
      losslessOnlyMsgs.filter(
        (m): m is ParsedSetEncodings =>
          m.type === 'setEncodings' && !hasJpegQualityPseudoEncoding(m.encodings),
      ),
    ).toEqual([]);

    const beforeJpegMotion = ws.sent.length;

    // 2) Rapid motion frame with full-screen Fill + 2 localized TightJPEG rects
    ws.emitServerBytes(
      buildFramebufferUpdate(
        makeTightFillRect(0, 0, 800, 600, 240, 240, 240),
        makeTightJpegRect(20, 40, 200, 120),
        makeTightJpegRect(300, 100, 150, 200),
      ),
    );
    await Promise.resolve();

    // Motion drops JPEG quality to 7 (-25) immediately
    const motionMsgs = parseClientMessages(ws.sent.slice(beforeJpegMotion));
    const motionSetEnc = motionMsgs.filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    expect(motionSetEnc).toHaveLength(1);
    expect(motionSetEnc[0]?.encodings).toContain(RFB_ENCODING.JPEG_QUALITY_BASE + 7);

    const beforeSettle = ws.sent.length;

    // 159 ms -> still inside saccadic window, no lossless settle yet
    vi.advanceTimersByTime(159);
    await Promise.resolve();
    expect(ws.sent.length).toBe(beforeSettle);

    // 160 ms -> fires SetEncodings (lossless, no -32..-23) + targeted non-incremental FBUR for JPEG union (20, 40, 430, 260)!
    vi.advanceTimersByTime(1);
    await Promise.resolve();

    const settleMsgs = parseClientMessages(ws.sent.slice(beforeSettle));
    const settleSetEnc = settleMsgs.filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    const settleFbur = settleMsgs.filter((m): m is ParsedFbur => m.type === 'fbur');

    expect(settleSetEnc).toHaveLength(1);
    expect(hasJpegQualityPseudoEncoding(settleSetEnc[0]?.encodings ?? [])).toBe(false);
    expect(settleSetEnc[0]?.encodings).toContain(RFB_ENCODING.TIGHT);
    expect(settleSetEnc[0]?.encodings).toContain(RFB_ENCODING.ZRLE);

    expect(settleFbur).toEqual([
      {
        type: 'fbur',
        incremental: false,
        x: 20,
        y: 40,
        width: 430,
        height: 260,
      },
    ]);

    // 3) Advance past cooldown + send small typing update -> stays lossless (zero extra SetEncodings or FBUR)
    const afterSettle = ws.sent.length;
    vi.advanceTimersByTime(500);
    ws.emitServerBytes(buildFramebufferUpdate(makeTightFillRect(50, 50, 12, 18, 0, 0, 0)));
    vi.advanceTimersByTime(300);
    await Promise.resolve();
    expect(ws.sent.length).toBe(afterSettle);

    // 4) Sustained rapid motion restarts -> immediately re-enables TightJPEG at Q=7 (single SetEncodings!)
    ws.emitServerBytes(buildFramebufferUpdate(makeTightFillRect(0, 0, 800, 600, 128, 128, 128)));
    await Promise.resolve();

    const resumeMsgs = parseClientMessages(ws.sent.slice(afterSettle));
    const resumeSetEnc = resumeMsgs.filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    expect(resumeSetEnc).toHaveLength(1);
    expect(resumeSetEnc[0]?.encodings).toContain(RFB_ENCODING.JPEG_QUALITY_BASE + 7);

    tunnel.disconnect();
  });

  it('P0 regression: caps stubborn servers that keep sending TightJPEG at 2 attempts, latches losslessUnsupported, and stops settling forever', async () => {
    vi.useFakeTimers();

    // Unit-level state machine check
    const settles: AdaptiveDirtyRect[] = [];
    const modes: boolean[] = [];
    const controller = new AdaptiveVncQuality({
      basePreset: 'auto',
      onQualityChange: () => undefined,
      onLosslessSettle: (rect) => settles.push(rect),
      onLosslessModeChange: (lossless) => modes.push(lossless),
    });

    // Attempt 1
    controller.onJpegRects([{ x: 0, y: 0, width: 100, height: 100 }], 800, 600);
    vi.advanceTimersByTime(160);
    expect(settles).toHaveLength(1);
    expect(controller.isLosslessMode).toBe(true);
    expect(controller.isLosslessUnsupported).toBe(false);

    // Attempt 2 (retry for late in-flight JPEG)
    controller.onJpegRects([{ x: 0, y: 0, width: 100, height: 100 }], 800, 600);
    vi.advanceTimersByTime(160);
    expect(settles).toHaveLength(2);
    expect(controller.isLosslessMode).toBe(true);
    expect(controller.isLosslessUnsupported).toBe(false);

    // 3rd TightJPEG while lossless -> latches losslessUnsupported, exits lossless mode immediately
    controller.onJpegRects([{ x: 0, y: 0, width: 100, height: 100 }], 800, 600);
    expect(controller.isLosslessUnsupported).toBe(true);
    expect(controller.isLosslessMode).toBe(false);
    expect(controller.hasPendingJpegDamage).toBe(false);
    expect(modes).toEqual([true, false]);

    // Subsequent JPEG rects & motion bursts NEVER trigger lossless settle again
    vi.advanceTimersByTime(1000);
    controller.onFrameMotion(0.5);
    controller.onJpegRects([{ x: 10, y: 10, width: 200, height: 200 }], 800, 600);
    vi.advanceTimersByTime(2000);
    expect(settles).toHaveLength(2);
    expect(modes).toEqual([true, false]);
    controller.dispose();

    // End-to-end DirectVncTunnel check with a stubborn server always replying with full-screen TightJPEG
    let mockWs: MockBinaryWebSocket | null = null;
    const tunnel = new DirectVncTunnel({
      target: { scheme: 'ws', host: '127.0.0.1', port: 5900, url: 'ws://127.0.0.1:5900' },
      jpegQuality: 9,
      qualityPreset: 'auto',
      useWorker: false,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
      createWebSocket: () => {
        mockWs = new MockBinaryWebSocket();
        return mockWs as unknown as WebSocket;
      },
    });

    tunnel.connect();
    if (!mockWs) throw new Error('MockBinaryWebSocket was not created');
    const ws: MockBinaryWebSocket = mockWs;

    ws.emitServerBytes(buildHandshakeNone(800, 600, 'StubbornServer'));
    await Promise.resolve();
    const afterHandshake = ws.sent.length;

    // Simulate stubborn server replying with TightJPEG every time a non-incremental FBUR arrives
    ws.emitServerBytes(buildFramebufferUpdate(makeTightJpegRect(0, 0, 800, 600)));
    await Promise.resolve();

    for (let cycle = 0; cycle < 6; cycle++) {
      const beforeTick = ws.sent.length;
      vi.advanceTimersByTime(200);
      await Promise.resolve();
      const emitted = parseClientMessages(ws.sent.slice(beforeTick));
      const fbur = emitted.find((m): m is ParsedFbur => m.type === 'fbur' && !m.incremental);
      if (fbur) {
        // Stubborn server ignores omitted JPEG pseudo-encoding and replies with TightJPEG again!
        ws.emitServerBytes(
          buildFramebufferUpdate(makeTightJpegRect(fbur.x, fbur.y, fbur.width, fbur.height)),
        );
        await Promise.resolve();
      }
    }

    // Advance past cooldown so quality settles back to idle Q=9 cleanly
    vi.advanceTimersByTime(1000);
    await Promise.resolve();

    const allPostHandshake = parseClientMessages(ws.sent.slice(afterHandshake));
    const allNonIncFburs = allPostHandshake.filter(
      (m): m is ParsedFbur => m.type === 'fbur' && !m.incremental,
    );
    expect(allNonIncFburs).toHaveLength(2);

    // Final SetEncodings restored TightJPEG at crisp idle Q=9 (-23)
    const allSetEncs = allPostHandshake.filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    const lastSetEnc = allSetEncs[allSetEncs.length - 1];
    expect(lastSetEnc?.encodings).toContain(RFB_ENCODING.JPEG_QUALITY_BASE + 9);

    tunnel.disconnect();
  });

  it('P1 regression: RfbClient.requestUpdate clamps or skips out-of-bounds rects safely after a DesktopSize shrink', () => {
    const sent: Uint8Array[] = [];
    const client = new RfbClient({
      jpegQuality: 9,
      callbacks: {
        sendBytes: (b) => sent.push(b.slice()),
        onReady: () => undefined,
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onError: (msg) => {
          throw new Error(msg);
        },
      },
    });

    client.feed(buildHandshakeNone(1280, 720));
    expect(client.framebufferWidth).toBe(1280);
    expect(client.framebufferHeight).toBe(720);

    // Server shrinks desktop to 640x480 via DesktopSize (-223)
    client.feed(buildFramebufferUpdate(makeRectHeader(0, 0, 640, 480, RFB_ENCODING.DESKTOP_SIZE)));
    expect(client.framebufferWidth).toBe(640);
    expect(client.framebufferHeight).toBe(480);

    const before = sent.length;

    // Completely out-of-bounds request -> skipped cleanly, ZERO wire bytes emitted!
    client.requestUpdate(false, 800, 600, 500, 500);
    expect(sent.length).toBe(before);

    // Partially out-of-bounds request -> clamped strictly to [500..640] x [300..480]
    client.requestUpdate(false, 500, 300, 500, 500);
    // Negative origin overflowing right/bottom -> clamped strictly to [0..640] x [0..480]
    client.requestUpdate(true, -10, -20, 700, 600);

    const fburs = parseClientMessages(sent.slice(before)).filter(
      (m): m is ParsedFbur => m.type === 'fbur',
    );
    expect(fburs).toEqual([
      { type: 'fbur', incremental: false, x: 500, y: 300, width: 140, height: 180 },
      { type: 'fbur', incremental: true, x: 0, y: 0, width: 640, height: 480 },
    ]);
  });

  it('P2 regression: exiting lossless mode sends the latest RTT-adjusted currentQuality on SetEncodings', async () => {
    vi.useFakeTimers();
    let mockWs: MockBinaryWebSocket | null = null;

    const tunnel = new DirectVncTunnel({
      target: { scheme: 'ws', host: '127.0.0.1', port: 5900, url: 'ws://127.0.0.1:5900' },
      jpegQuality: 9,
      qualityPreset: 'auto',
      useWorker: false,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
      createWebSocket: () => {
        mockWs = new MockBinaryWebSocket();
        return mockWs as unknown as WebSocket;
      },
    });

    tunnel.connect();
    if (!mockWs) throw new Error('MockBinaryWebSocket was not created');
    const ws: MockBinaryWebSocket = mockWs;

    ws.emitServerBytes(buildHandshakeNone(800, 600, 'RttLosslessDesk'));
    await Promise.resolve();

    // Small JPEG rect settles into lossless mode at 160 ms (rfb.jpegQuality is still 9)
    ws.emitServerBytes(buildFramebufferUpdate(makeTightJpegRect(10, 10, 100, 100)));
    vi.advanceTimersByTime(160);
    await Promise.resolve();

    // High RTT arrives via RFB Fence reply (100 ms > 70 ms HIGH_RTT_MS) while in lossless mode ->
    // adaptiveQuality.currentQuality drops 9 -> 8 silently without exiting lossless mode!
    const sentAt = performance.now() - 100;
    const fencePayload = new Uint8Array(8);
    new DataView(fencePayload.buffer).setFloat64(0, sentAt, false);
    const serverFence = concatBytes(new Uint8Array([248, 0, 0, 0, 0, 0, 0, 0, 8]), fencePayload);
    ws.emitServerBytes(serverFence);
    await Promise.resolve();

    const beforeExit = ws.sent.length;

    // Immediately trigger rapid motion inside the 350 ms cooldown from the RTT drop ->
    // maybeApplyTarget is blocked by cooldown (stays 8), so onLosslessModeChange(false) MUST
    // send SetEncodings with the latest RTT-adjusted quality Q=8 (NOT stale Q=9)!
    ws.emitServerBytes(buildFramebufferUpdate(makeTightFillRect(0, 0, 800, 600, 10, 20, 30)));
    await Promise.resolve();

    const exitSetEncs = parseClientMessages(ws.sent.slice(beforeExit)).filter(
      (m): m is ParsedSetEncodings => m.type === 'setEncodings',
    );
    expect(exitSetEncs).toHaveLength(1);
    expect(exitSetEncs[0]?.encodings).toContain(RFB_ENCODING.JPEG_QUALITY_BASE + 8);

    tunnel.disconnect();
  });
});
