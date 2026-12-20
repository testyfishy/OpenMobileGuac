/**
 * OpenMobileGuac v2.3 Off-Main-Thread RFB Worker Test Suite:
 * - End-to-end RFB 3.8 handshake, control commands, Fence RTT, Clipboard, DesktopName,
 *   ExtendedDesktopSize, and VeNCrypt STARTTLS upgrade across `attachRfbWorkerScope` +
 *   `RfbWorkerClient`
 * - Tight Fill + ZRLE + TightJPEG (`createImageBitmap` inside worker) zero-copy Transferable
 *   verification (both `ArrayBuffer` and `ImageBitmap` ownership transfer) + fallback without
 *   `createImageBitmap`
 * - Strict FIFO frame ordering when out-of-order `createImageBitmap` decodes resolve before
 *   earlier frames or while synchronous non-JPEG frames arrive
 * - Post-dispose `ImageBitmap.close()` GPU texture leak immunity (both worker-side in-flight
 *   decodes and late main-thread `frame` deliveries after `dispose()`)
 */

import { afterEach, describe, expect, it, vi } from 'vitest';
import { RFB_ENCODING, RFB_SECURITY, VENCRYPT_SUBTYPE } from './RfbProtocol.ts';
import {
  RfbWorkerClient,
  tryCreateRfbWorker,
  type RfbWorkerLike,
  type RfbWorkerRect,
  type RfbWorkerStats,
} from './RfbWorkerClient.ts';
import {
  attachRfbWorkerScope,
  type RfbWorkerCommand,
  type RfbWorkerEvent,
  type RfbWorkerScopeLike,
} from './rfbWorker.ts';

interface NodeZlibLike {
  deflateSync(buf: Uint8Array, options?: { readonly level?: number }): Uint8Array;
}

const NODE_ZLIB_SPECIFIER = 'node:zlib';
const zlib = (await import(/* @vite-ignore */ NODE_ZLIB_SPECIFIER)) as unknown as NodeZlibLike;

interface MockBitmap {
  readonly id: number;
  readonly width: number;
  readonly height: number;
  readonly close: ReturnType<typeof vi.fn<() => void>>;
}

function makeMockBitmap(id: number, width: number, height: number): MockBitmap {
  return {
    id,
    width,
    height,
    close: vi.fn<() => void>(),
  };
}

interface Deferred<T> {
  readonly promise: Promise<T>;
  readonly resolve: (value: T) => void;
  readonly reject: (reason?: unknown) => void;
}

function createDeferred<T>(): Deferred<T> {
  let resolveFn: (value: T) => void = () => undefined;
  let rejectFn: (reason?: unknown) => void = () => undefined;
  const promise = new Promise<T>((resolve, reject) => {
    resolveFn = resolve;
    rejectFn = reject;
  });
  return { promise, resolve: resolveFn, reject: rejectFn };
}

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

function encodeCompactLen(len: number): Uint8Array<ArrayBuffer> {
  if (len < 0x80) return new Uint8Array([len]);
  if (len < 0x4000) return new Uint8Array([(len & 0x7f) | 0x80, (len >>> 7) & 0x7f]);
  return new Uint8Array([(len & 0x7f) | 0x80, ((len >>> 7) & 0x7f) | 0x80, (len >>> 14) & 0xff]);
}

function buildFramebufferUpdate(...rectPayloads: readonly Uint8Array[]): Uint8Array<ArrayBuffer> {
  const head = new Uint8Array(4);
  head[0] = 0; // FramebufferUpdate
  new DataView(head.buffer).setUint16(2, rectPayloads.length, false);
  return concatBytes(head, ...rectPayloads);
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
  jpeg: Uint8Array,
): Uint8Array<ArrayBuffer> {
  return concatBytes(
    makeRectHeader(x, y, w, h, RFB_ENCODING.TIGHT),
    new Uint8Array([0x90]),
    encodeCompactLen(jpeg.byteLength),
    jpeg,
  );
}

function makeZrleSolidRect(
  x: number,
  y: number,
  w: number,
  h: number,
  r: number,
  g: number,
  b: number,
): Uint8Array<ArrayBuffer> {
  // Single <= 64x64 tile: subencoding 1 (solid) + 3-byte CPIXEL [R, G, B].
  const compressed = new Uint8Array(zlib.deflateSync(new Uint8Array([1, r, g, b]), { level: 6 }));
  const zlen = new Uint8Array(4);
  new DataView(zlen.buffer).setUint32(0, compressed.byteLength, false);
  return concatBytes(makeRectHeader(x, y, w, h, RFB_ENCODING.ZRLE), zlen, compressed);
}

interface PairedWorkerHarness {
  readonly worker: RfbWorkerLike;
  readonly scope: RfbWorkerScopeLike;
  readonly toWorkerLog: Array<{
    readonly cmd: RfbWorkerCommand;
    readonly transfer: readonly Transferable[];
  }>;
  readonly toMainLog: Array<{
    readonly event: RfbWorkerEvent;
    readonly transfer: readonly Transferable[];
  }>;
  terminated: boolean;
}

function createPairedWorker(): PairedWorkerHarness {
  const toWorkerLog: Array<{
    readonly cmd: RfbWorkerCommand;
    readonly transfer: readonly Transferable[];
  }> = [];
  const toMainLog: Array<{
    readonly event: RfbWorkerEvent;
    readonly transfer: readonly Transferable[];
  }> = [];

  const harness: PairedWorkerHarness = {
    worker: {
      onmessage: null,
      onerror: null,
      postMessage(cmd, transfer) {
        toWorkerLog.push({ cmd, transfer: transfer ? [...transfer] : [] });
        harness.scope.onmessage?.({ data: cmd });
      },
      terminate() {
        harness.terminated = true;
      },
    },
    scope: {
      onmessage: null,
      postMessage(event, transfer) {
        toMainLog.push({ event, transfer: transfer ? [...transfer] : [] });
        harness.worker.onmessage?.({ data: event });
      },
    },
    toWorkerLog,
    toMainLog,
    terminated: false,
  };

  attachRfbWorkerScope(harness.scope);
  return harness;
}

function createReadySession(opts?: {
  readonly username?: string;
  readonly password?: string;
  readonly tlsUpgradeSupported?: boolean;
  readonly jpegQuality?: number;
  readonly compressionLevel?: number;
}) {
  const pair = createPairedWorker();
  const sentBytes: Uint8Array<ArrayBuffer>[] = [];
  const readyEvents: Array<{
    readonly width: number;
    readonly height: number;
    readonly name: string;
  }> = [];
  const frames: Array<readonly RfbWorkerRect[]> = [];
  const clipboards: string[] = [];
  const desktopNames: string[] = [];
  const fences: Array<{ readonly flags: number; readonly payload: Uint8Array<ArrayBuffer> }> = [];
  const tlsUpgrades: boolean[] = [];
  const errors: Array<{ readonly message: string; readonly authFailed: boolean | undefined }> = [];
  const statsEvents: RfbWorkerStats[] = [];

  const client = new RfbWorkerClient({
    ...opts,
    worker: pair.worker,
    callbacks: {
      sendBytes: (b) => sentBytes.push(b),
      onReady: (info) => readyEvents.push(info),
      onFrame: (rects) => frames.push(rects),
      onClipboard: (text) => clipboards.push(text),
      onDesktopName: (name) => desktopNames.push(name),
      onFence: (flags, payload) => fences.push({ flags, payload }),
      onTlsUpgrade: (allowSelfSigned) => tlsUpgrades.push(allowSelfSigned),
      onError: (message, authFailed) => errors.push({ message, authFailed }),
      onStats: (stats) => statsEvents.push(stats),
    },
  });

  const completeHandshake = (width = 800, height = 600, name = 'WorkerBox') => {
    client.feed(new TextEncoder().encode('RFB 003.008\n'));
    client.feed(new Uint8Array([1, RFB_SECURITY.NONE]));
    client.feed(new Uint8Array([0, 0, 0, 0]));
    client.feed(buildServerInit(width, height, name));
  };

  return {
    pair,
    client,
    sentBytes,
    readyEvents,
    frames,
    clipboards,
    desktopNames,
    fences,
    tlsUpgrades,
    errors,
    statsEvents,
    completeHandshake,
  };
}

async function flushMicrotasks(): Promise<void> {
  await new Promise<void>((resolve) => setTimeout(resolve, 0));
}

afterEach(() => {
  vi.unstubAllGlobals();
});

describe('v2.3 RFB Web Worker (attachRfbWorkerScope + RfbWorkerClient)', () => {
  it('executes full RFB 3.8 handshake and control commands off-thread with zero-copy transfers', () => {
    const s = createReadySession({ jpegQuality: 7, compressionLevel: 3 });

    const banner = new TextEncoder().encode('RFB 003.008\n');
    const bannerBuf = banner.buffer;
    s.client.feed(banner);

    // Verify `feed()` transferred the incoming ArrayBuffer zero-copy to the worker.
    const feedEntry = s.pair.toWorkerLog.find((e) => e.cmd.type === 'feed');
    expect(feedEntry).toBeDefined();
    expect(feedEntry?.transfer).toEqual([bannerBuf]);

    // Worker replied with RFB 003.008\n via zero-copy `sendBytes` transfer.
    expect(new TextDecoder('ascii').decode(s.sentBytes[0])).toBe('RFB 003.008\n');
    const sendBytesEntry = s.pair.toMainLog.find((e) => e.event.type === 'sendBytes');
    expect(sendBytesEntry?.transfer.length).toBe(1);
    expect(sendBytesEntry?.transfer[0]).toBeInstanceOf(ArrayBuffer);

    // Complete None auth + ServerInit.
    s.client.feed(new Uint8Array([1, RFB_SECURITY.NONE]));
    s.client.feed(new Uint8Array([0, 0, 0, 0]));
    s.client.feed(buildServerInit(1280, 720, 'OffThreadVNC'));

    expect(s.errors).toEqual([]);
    expect(s.readyEvents).toEqual([{ width: 1280, height: 720, name: 'OffThreadVNC' }]);
    expect(s.client.framebufferWidth).toBe(1280);
    expect(s.client.framebufferHeight).toBe(720);
    expect(s.client.currentJpegQuality).toBe(7);

    // Control commands: Pointer, Key, RequestUpdate, Clipboard, SetEncodings, RawBytes, Fence.
    const before = s.sentBytes.length;
    s.client.sendPointerEvent(120, 240, 1);
    s.client.sendKeyEvent(0x0061, true);
    s.client.requestUpdate(true, 10, 20, 100, 50);
    s.client.sendClipboard('hello worker');
    s.client.setEncodings(4, 5);

    const raw = new Uint8Array([0xfe, 0x00, 0x01, 0x02]);
    const rawBuf = raw.buffer;
    s.client.sendRawBytes(raw);
    const rawEntry = s.pair.toWorkerLog.find((e) => e.cmd.type === 'sendRaw');
    expect(rawEntry?.transfer).toEqual([rawBuf]);

    const fencePayload = new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8]);
    s.client.sendFence(0x80000000, fencePayload);

    const emitted = s.sentBytes.slice(before);
    expect(emitted.map((b) => b[0])).toEqual([5, 4, 3, 6, 2, 0xfe, 248]);
    expect(s.client.currentJpegQuality).toBe(4);

    // Server Fence reply -> delivered to `onFence` + increments `fenceReplies`.
    const serverFence = concatBytes(
      new Uint8Array([248, 0, 0, 0, 0, 0, 0, 0, 4]),
      new Uint8Array([9, 8, 7, 6]),
    );
    s.client.feed(serverFence);
    expect(s.fences.length).toBe(1);
    expect(s.fences[0]?.payload).toEqual(new Uint8Array([9, 8, 7, 6]));
    expect(s.client.fenceReplies).toBe(1);
    expect(s.client.supportsFence).toBe(true);

    // ServerCutText + DesktopName + ExtendedDesktopSize + sendSetDesktopSize.
    const cutText = new TextEncoder().encode('from server');
    const cutHdr = new Uint8Array(8);
    cutHdr[0] = 3;
    new DataView(cutHdr.buffer).setUint32(4, cutText.byteLength, false);
    s.client.feed(concatBytes(cutHdr, cutText));
    expect(s.clipboards).toEqual(['from server']);

    const newName = new TextEncoder().encode('RenamedDesk');
    const nameLen = new Uint8Array(4);
    new DataView(nameLen.buffer).setUint32(0, newName.byteLength, false);
    const extDesktopPayload = new Uint8Array(4 + 16);
    extDesktopPayload[0] = 1; // 1 screen
    new DataView(extDesktopPayload.buffer).setUint32(4, 42, false); // screenId=42
    s.client.feed(
      buildFramebufferUpdate(
        concatBytes(makeRectHeader(0, 0, 0, 0, RFB_ENCODING.DESKTOP_NAME), nameLen, newName),
        concatBytes(
          makeRectHeader(0, 0, 1920, 1080, RFB_ENCODING.EXTENDED_DESKTOP_SIZE),
          extDesktopPayload,
        ),
      ),
    );
    expect(s.desktopNames).toEqual(['RenamedDesk']);
    expect(s.client.supportsExtendedDesktopSize).toBe(true);
    expect(s.client.framebufferWidth).toBe(1920);
    expect(s.client.framebufferHeight).toBe(1080);

    const beforeResize = s.sentBytes.length;
    s.client.sendSetDesktopSize(1440, 900);
    expect(s.sentBytes[beforeResize]?.[0]).toBe(251);

    s.client.dispose();
    expect(s.pair.terminated).toBe(true);
    expect(s.client.isDisposed).toBe(true);
    expect(s.client.available).toBe(false);
  });

  it('supports VeNCrypt STARTTLS upgrade and resumeAfterTlsUpgrade inside worker', () => {
    const s = createReadySession({ tlsUpgradeSupported: true });
    s.client.feed(new TextEncoder().encode('RFB 003.008\n'));
    s.client.feed(new Uint8Array([1, RFB_SECURITY.VENCRYPT]));
    s.client.feed(new Uint8Array([0, 2])); // VeNCrypt 0.2
    s.client.feed(new Uint8Array([0])); // Version OK
    const subOffer = new Uint8Array(5);
    subOffer[0] = 1;
    new DataView(subOffer.buffer).setUint32(1, VENCRYPT_SUBTYPE.TLS_NONE, false);
    s.client.feed(subOffer);
    s.client.feed(new Uint8Array([1])); // Subtype OK -> triggers STARTTLS

    expect(s.tlsUpgrades).toEqual([true]);
    s.client.resumeAfterTlsUpgrade();
    s.client.feed(new Uint8Array([0, 0, 0, 0])); // SecurityResult OK
    s.client.feed(buildServerInit(640, 480, 'TlsBox'));

    expect(s.readyEvents).toEqual([{ width: 640, height: 480, name: 'TlsBox' }]);
    s.client.dispose();
  });

  it('decodes Tight Fill + ZRLE + TightJPEG (mock createImageBitmap) with zero-copy Transferables', async () => {
    const mockBmp = makeMockBitmap(1, 32, 24);
    const seenBlobs: Blob[] = [];
    const mockCreateBitmap = vi.fn(async (source: ImageBitmapSource) => {
      if (source instanceof Blob) {
        seenBlobs.push(source);
      }
      return mockBmp as unknown as ImageBitmap;
    });
    vi.stubGlobal('createImageBitmap', mockCreateBitmap);

    const s = createReadySession();
    s.completeHandshake(800, 600, 'CodecBox');

    const jpegBytes = new Uint8Array([0xff, 0xd8, 0x11, 0x22, 0x33, 0xff, 0xd9]);
    const update = buildFramebufferUpdate(
      makeTightFillRect(0, 0, 16, 16, 10, 20, 30),
      makeZrleSolidRect(16, 0, 8, 8, 200, 100, 50),
      makeTightJpegRect(24, 0, 32, 24, jpegBytes),
    );
    s.client.feed(update);
    await flushMicrotasks();

    expect(s.errors).toEqual([]);
    expect(mockCreateBitmap).toHaveBeenCalledTimes(1);
    expect(seenBlobs.length).toBe(1);
    expect(seenBlobs[0]?.type).toBe('image/jpeg');
    const blobBytes = new Uint8Array(await (seenBlobs[0] ?? new Blob()).arrayBuffer());
    expect(blobBytes).toEqual(jpegBytes);

    expect(s.frames.length).toBe(1);
    const frameRects = s.frames[0];
    expect(frameRects?.length).toBe(3);

    const r0 = frameRects?.[0];
    const r1 = frameRects?.[1];
    const r2 = frameRects?.[2];
    expect(r0).toEqual({ kind: 'fill', x: 0, y: 0, width: 16, height: 16, r: 10, g: 20, b: 30 });
    expect(r1?.kind).toBe('raw');
    if (r1?.kind === 'raw') {
      expect(r1.width).toBe(8);
      expect(r1.height).toBe(8);
      expect(Array.from(r1.rgba.slice(0, 4))).toEqual([200, 100, 50, 255]);
    }
    expect(r2).toEqual({
      kind: 'bitmap',
      x: 24,
      y: 0,
      width: 32,
      height: 24,
      bitmap: mockBmp,
    });

    // Verify exact zero-copy Transferables sent back from worker: ZRLE rgba.buffer + ImageBitmap!
    const frameLog = s.pair.toMainLog.find((e) => e.event.type === 'frame');
    expect(frameLog).toBeDefined();
    expect(frameLog?.transfer.length).toBe(2);
    if (r1?.kind === 'raw') {
      expect(frameLog?.transfer).toContain(r1.rgba.buffer);
    }
    expect(frameLog?.transfer).toContain(mockBmp);

    // Worker stats updated cleanly.
    expect(s.client.tightFillRects).toBe(1);
    expect(s.client.zrleRects).toBe(1);
    expect(s.client.tightJpegRects).toBe(1);

    s.client.dispose();
  });

  it('falls back to transferring raw jpeg.buffer zero-copy when createImageBitmap is unavailable', () => {
    vi.stubGlobal('createImageBitmap', undefined);

    const s = createReadySession();
    s.completeHandshake(320, 240, 'FallbackBox');

    const jpegBytes = new Uint8Array([0xff, 0xd8, 0xaa, 0xbb, 0xff, 0xd9]);
    s.client.feed(buildFramebufferUpdate(makeTightJpegRect(4, 8, 16, 16, jpegBytes)));

    expect(s.frames.length).toBe(1);
    const rect = s.frames[0]?.[0];
    expect(rect?.kind).toBe('jpeg');
    if (rect?.kind === 'jpeg') {
      expect(rect.jpeg).toEqual(jpegBytes);
      const frameLog = s.pair.toMainLog.find((e) => e.event.type === 'frame');
      expect(frameLog?.transfer).toEqual([rect.jpeg.buffer]);
    }

    s.client.dispose();
  });

  it('enforces strict FIFO frame ordering even when later JPEG or Fill frames finish first', async () => {
    const d1 = createDeferred<ImageBitmap>();
    const d2 = createDeferred<ImageBitmap>();
    const bmp1 = makeMockBitmap(101, 16, 16);
    const bmp2 = makeMockBitmap(102, 16, 16);
    let callIdx = 0;

    vi.stubGlobal(
      'createImageBitmap',
      vi.fn(() => {
        callIdx++;
        return callIdx === 1 ? d1.promise : d2.promise;
      }),
    );

    const s = createReadySession();
    s.completeHandshake(640, 480, 'OrderBox');

    // Feed 3 frames back-to-back:
    // Frame 1: Slow TightJPEG
    // Frame 2: Fast TightJPEG (resolves BEFORE Frame 1!)
    // Frame 3: Synchronous Tight Fill (must STILL wait behind Frame 1 & Frame 2!)
    s.client.feed(
      buildFramebufferUpdate(makeTightJpegRect(0, 0, 16, 16, new Uint8Array([0xff, 0xd8, 1]))),
    );
    s.client.feed(
      buildFramebufferUpdate(makeTightJpegRect(16, 0, 16, 16, new Uint8Array([0xff, 0xd8, 2]))),
    );
    s.client.feed(buildFramebufferUpdate(makeTightFillRect(32, 0, 16, 16, 1, 2, 3)));

    // Resolve Frame 2 FIRST! Nothing may be delivered yet because Frame 1 is still pending.
    d2.resolve(bmp2 as unknown as ImageBitmap);
    await flushMicrotasks();
    expect(s.frames.length).toBe(0);

    // Now resolve Frame 1 -> all 3 frames must flush in strict [1, 2, 3] order!
    d1.resolve(bmp1 as unknown as ImageBitmap);
    await flushMicrotasks();

    expect(s.frames.length).toBe(3);
    expect(s.frames[0]?.[0]).toEqual({
      kind: 'bitmap',
      x: 0,
      y: 0,
      width: 16,
      height: 16,
      bitmap: bmp1,
    });
    expect(s.frames[1]?.[0]).toEqual({
      kind: 'bitmap',
      x: 16,
      y: 0,
      width: 16,
      height: 16,
      bitmap: bmp2,
    });
    expect(s.frames[2]?.[0]).toEqual({
      kind: 'fill',
      x: 32,
      y: 0,
      width: 16,
      height: 16,
      r: 1,
      g: 2,
      b: 3,
    });

    s.client.dispose();
  });

  it('closes all in-flight worker ImageBitmaps and late post-dispose frames with zero GPU leaks', async () => {
    const d1 = createDeferred<ImageBitmap>();
    const d2 = createDeferred<ImageBitmap>();
    const bmp1 = makeMockBitmap(201, 32, 32);
    const bmp2 = makeMockBitmap(202, 32, 32);
    let callIdx = 0;

    vi.stubGlobal(
      'createImageBitmap',
      vi.fn(() => {
        callIdx++;
        return callIdx === 1 ? d1.promise : d2.promise;
      }),
    );

    const s = createReadySession();
    s.completeHandshake(640, 480, 'LeakGuardBox');

    // Queue Frame 1 (still decoding) and Frame 2 (decoded and waiting behind Frame 1).
    s.client.feed(
      buildFramebufferUpdate(makeTightJpegRect(0, 0, 32, 32, new Uint8Array([0xff, 0xd8, 10]))),
    );
    s.client.feed(
      buildFramebufferUpdate(makeTightJpegRect(32, 0, 32, 32, new Uint8Array([0xff, 0xd8, 20]))),
    );

    // Frame 2 finishes decoding while blocked behind Frame 1.
    d2.resolve(bmp2 as unknown as ImageBitmap);
    await flushMicrotasks();
    expect(bmp2.close).not.toHaveBeenCalled();

    // Dispose while Frame 1 is still pending and Frame 2 is queued!
    s.client.dispose();

    // Frame 2's already-decoded bitmap is closed immediately on dispose.
    expect(bmp2.close).toHaveBeenCalledTimes(1);
    expect(s.frames.length).toBe(0);

    // Frame 1 resolves AFTER dispose -> its bitmap MUST be closed immediately, never delivered!
    d1.resolve(bmp1 as unknown as ImageBitmap);
    await flushMicrotasks();
    expect(bmp1.close).toHaveBeenCalledTimes(1);
    expect(bmp2.close).toHaveBeenCalledTimes(1); // Never double-closed!
    expect(s.frames.length).toBe(0);

    // Simulate a late frame message already buffered in the browser's worker MessagePort
    // arriving on the main thread AFTER `client.dispose()`.
    const lateBmp = makeMockBitmap(203, 64, 64);
    s.pair.worker.onmessage?.({
      data: {
        type: 'frame',
        rects: [
          {
            kind: 'bitmap',
            x: 0,
            y: 0,
            width: 64,
            height: 64,
            bitmap: lateBmp as unknown as ImageBitmap,
          },
        ],
      },
    });
    expect(lateBmp.close).toHaveBeenCalledTimes(1);
    expect(s.frames.length).toBe(0);
  });

  it('degrades gracefully when Worker is unavailable and reports runtime worker crashes', () => {
    vi.stubGlobal('Worker', undefined);
    expect(tryCreateRfbWorker()).toBeNull();

    const s = createReadySession();
    s.pair.worker.onerror?.({ message: 'Simulated OOM in worker' });
    expect(s.errors).toEqual([{ message: 'Simulated OOM in worker', authFailed: false }]);
    expect(s.client.isDisposed).toBe(true);
    expect(s.pair.terminated).toBe(true);
  });
});
