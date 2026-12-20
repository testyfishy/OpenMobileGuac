/**
 * Dedicated ES module Web Worker hosting `RfbClient` completely off the UI main thread (v2.3–v2.4).
 *
 * v2.3:
 * - Moves RFB binary framing, persistent RFC 1950/1951 `ZlibInflater` streams, `ZRLE`, `Tight`
 *   (Fill / Copy / Palette / Gradient), and `TightJPEG` `createImageBitmap` decoding onto a
 *   background thread, transferring decoded `ImageBitmap` and RGBA `ArrayBuffer` payloads back
 *   to the main thread with zero-copy ownership transfer and strict FIFO frame ordering.
 *
 * v2.4:
 * - Opt-9 (`connectLoopback`): connects directly to the native `127.0.0.1` binary WebSocket
 *   (subprotocol `omg.<token>`) inside the worker with microtask outbound coalescing, completely
 *   bypassing Capacitor's Base64/JSON bridge and main-thread wire traffic.
 * - Opt-10 (`attachCanvas` + `captureSnapshot`): paints `desktopSize`, `fill`, `copy`, `raw`,
 *   and `bitmap` rects directly onto a transferred `OffscreenCanvas` inside the worker, emitting
 *   only lightweight `{ type: 'framePainted' }` metadata to the main thread.
 */

import { bytesToBase64 } from '../../session/transfer/savedFiles.ts';
import { RfbClient, type RfbRect } from './RfbProtocol.ts';

export interface RfbBitmapRect {
  readonly kind: 'bitmap';
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
  /** Decoded TightJPEG `ImageBitmap` transferred zero-copy from the RFB worker. */
  readonly bitmap: ImageBitmap;
}

export type RfbWorkerRect = RfbRect | RfbBitmapRect;

export interface RfbDamageRect {
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
}

export interface RfbWorkerCursorPayload {
  readonly hotspotX: number;
  readonly hotspotY: number;
  readonly width: number;
  readonly height: number;
  readonly rgba: Uint8ClampedArray<ArrayBuffer>;
}

export interface RfbWorkerStats {
  readonly rawRects: number;
  readonly copyRects: number;
  readonly zrleRects: number;
  readonly tightFillRects: number;
  readonly tightJpegRects: number;
  readonly tightBasicRects: number;
  readonly cursorRects: number;
  readonly fenceReplies: number;
  readonly continuousUpdates: boolean;
  readonly extendedClipboard: boolean;
  readonly extendedDesktopSize: boolean;
  readonly supportsFence: boolean;
  readonly jpegQuality: number;
  readonly losslessOnly: boolean;
  readonly framebufferWidth: number;
  readonly framebufferHeight: number;
}

export type RfbWorkerCommand =
  | {
      readonly type: 'init';
      readonly username?: string;
      readonly password?: string;
      readonly tlsUpgradeSupported?: boolean;
      readonly jpegQuality?: number;
      readonly compressionLevel?: number;
    }
  | {
      readonly type: 'feed';
      readonly bytes: ArrayBuffer;
    }
  | {
      readonly type: 'connectLoopback';
      readonly url: string;
      readonly subprotocol: string;
    }
  | {
      readonly type: 'disconnectLoopback';
    }
  | {
      readonly type: 'attachCanvas';
      readonly canvas: OffscreenCanvas;
      readonly width: number;
      readonly height: number;
    }
  | {
      readonly type: 'releaseCanvas';
    }
  | {
      readonly type: 'captureSnapshot';
      readonly requestId: number;
      readonly maxWidth: number;
    }
  | {
      readonly type: 'requestUpdate';
      readonly incremental: boolean;
      readonly x?: number;
      readonly y?: number;
      readonly width?: number;
      readonly height?: number;
    }
  | {
      readonly type: 'sendPointer';
      readonly x: number;
      readonly y: number;
      readonly buttonMask: number;
    }
  | {
      readonly type: 'sendKey';
      readonly keysym: number;
      readonly pressed: boolean;
    }
  | {
      readonly type: 'sendRaw';
      readonly bytes: ArrayBuffer;
    }
  | {
      readonly type: 'sendClipboard';
      readonly text: string;
    }
  | {
      readonly type: 'sendSetDesktopSize';
      readonly width: number;
      readonly height: number;
    }
  | {
      readonly type: 'sendFence';
      readonly flags: number;
      readonly payload?: ArrayBuffer;
    }
  | {
      readonly type: 'setEncodings';
      readonly jpegQuality?: number;
      readonly compressionLevel?: number;
      readonly losslessOnly?: boolean;
    }
  | {
      readonly type: 'resumeAfterTlsUpgrade';
    }
  | {
      readonly type: 'dispose';
    };

export type RfbWorkerEvent =
  | {
      readonly type: 'sendBytes';
      readonly bytes: ArrayBuffer;
    }
  | {
      readonly type: 'ready';
      readonly width: number;
      readonly height: number;
      readonly name: string;
    }
  | {
      readonly type: 'frame';
      readonly rects: readonly RfbWorkerRect[];
    }
  | {
      readonly type: 'framePainted';
      readonly width: number;
      readonly height: number;
      readonly damagedPixels: number;
      readonly rectsCount: number;
      readonly rects: readonly RfbDamageRect[];
      readonly jpegBounds?: RfbDamageRect;
      readonly desktopSizeChanged?: boolean;
      readonly cursor?: RfbWorkerCursorPayload;
    }
  | {
      readonly type: 'offscreenReady';
    }
  | {
      readonly type: 'offscreenFailed';
      readonly reason: string;
    }
  | {
      readonly type: 'snapshot';
      readonly requestId: number;
      readonly dataUrl: string | null;
    }
  | {
      readonly type: 'loopbackOpen';
    }
  | {
      readonly type: 'loopbackFailed';
      readonly reason: string;
    }
  | {
      readonly type: 'loopbackClosed';
      readonly code: number;
      readonly reason: string;
    }
  | {
      readonly type: 'clipboard';
      readonly text: string;
    }
  | {
      readonly type: 'desktopName';
      readonly name: string;
    }
  | {
      readonly type: 'fence';
      readonly flags: number;
      readonly payload: ArrayBuffer;
    }
  | {
      readonly type: 'tlsUpgrade';
      readonly allowSelfSigned: boolean;
    }
  | {
      readonly type: 'error';
      readonly message: string;
      readonly authFailed: boolean;
    }
  | {
      readonly type: 'stats';
      readonly stats: RfbWorkerStats;
    }
  | {
      readonly type: 'chunkAck';
    };

export interface RfbWorkerScopeLike {
  onmessage: ((ev: { readonly data: RfbWorkerCommand }) => void) | null;
  postMessage(message: RfbWorkerEvent, transfer?: Transferable[]): void;
}

export interface LoopbackWebSocketLike {
  readonly readyState: number;
  binaryType: string;
  onopen: ((ev?: unknown) => void) | null;
  onmessage: ((ev: { readonly data: unknown }) => void) | null;
  onclose: ((ev?: { readonly code?: number; readonly reason?: string }) => void) | null;
  onerror: ((ev?: unknown) => void) | null;
  send(data: Uint8Array | ArrayBuffer): void;
  close(code?: number, reason?: string): void;
}

export interface AttachRfbWorkerOptions {
  /** Injectable WebSocket constructor for deterministic Opt-9 unit tests. */
  readonly createWebSocket?: (url: string, protocols: readonly string[]) => LoopbackWebSocketLike;
  /** Connect timeout (ms) before emitting `loopbackFailed` (default 2500 ms). */
  readonly loopbackTimeoutMs?: number;
}

const DEFAULT_LOOPBACK_TIMEOUT_MS = 2500;
const MAX_DAMAGE_RECTS = 64;

function safeCloseBitmap(bitmap: ImageBitmap): void {
  if (typeof bitmap.close !== 'function') return;
  try {
    bitmap.close();
  } catch {
    // Ignore already-closed or detached ImageBitmap errors.
  }
}

/** Safely closes every `ImageBitmap` rect in a worker frame to prevent GPU texture leaks. */
export function closeWorkerRectBitmaps(rects: readonly RfbWorkerRect[]): void {
  for (let i = 0; i < rects.length; i++) {
    const r = rects[i];
    if (r?.kind === 'bitmap') {
      safeCloseBitmap(r.bitmap);
    }
  }
}

function toOwnedArrayBuffer(view: Uint8Array | Uint8ClampedArray): ArrayBuffer {
  if (
    view.buffer instanceof ArrayBuffer &&
    view.byteOffset === 0 &&
    view.byteLength === view.buffer.byteLength
  ) {
    return view.buffer;
  }
  const copy = new Uint8Array(view.byteLength);
  copy.set(view);
  return copy.buffer;
}

function ensureOwnedClamped(
  arr: Uint8ClampedArray<ArrayBuffer>,
  seen: ReadonlySet<Transferable>,
): Uint8ClampedArray<ArrayBuffer> {
  if (arr.byteOffset === 0 && arr.byteLength === arr.buffer.byteLength && !seen.has(arr.buffer)) {
    return arr;
  }
  const copy = new Uint8ClampedArray(arr.byteLength);
  copy.set(arr);
  return copy;
}

function ensureOwnedUint8(
  arr: Uint8Array<ArrayBuffer>,
  seen: ReadonlySet<Transferable>,
): Uint8Array<ArrayBuffer> {
  if (arr.byteOffset === 0 && arr.byteLength === arr.buffer.byteLength && !seen.has(arr.buffer)) {
    return arr;
  }
  const copy = new Uint8Array(arr.byteLength);
  copy.set(arr);
  return copy;
}

function prepareFrameTransfer(rects: readonly RfbWorkerRect[]): {
  readonly outRects: RfbWorkerRect[];
  readonly transfers: Transferable[];
} {
  const outRects: RfbWorkerRect[] = [];
  const transfers: Transferable[] = [];
  const seen = new Set<Transferable>();

  for (let i = 0; i < rects.length; i++) {
    const r = rects[i];
    if (!r) continue;
    switch (r.kind) {
      case 'raw': {
        const owned = ensureOwnedClamped(r.rgba, seen);
        seen.add(owned.buffer);
        transfers.push(owned.buffer);
        outRects.push(owned === r.rgba ? r : { ...r, rgba: owned });
        break;
      }
      case 'cursor': {
        const owned = ensureOwnedClamped(r.rgba, seen);
        seen.add(owned.buffer);
        transfers.push(owned.buffer);
        outRects.push(owned === r.rgba ? r : { ...r, rgba: owned });
        break;
      }
      case 'jpeg': {
        const owned = ensureOwnedUint8(r.jpeg, seen);
        seen.add(owned.buffer);
        transfers.push(owned.buffer);
        outRects.push(owned === r.jpeg ? r : { ...r, jpeg: owned });
        break;
      }
      case 'bitmap': {
        if (!seen.has(r.bitmap)) {
          seen.add(r.bitmap);
          transfers.push(r.bitmap);
        }
        outRects.push(r);
        break;
      }
      case 'fill':
      case 'copy':
      case 'desktopSize': {
        outRects.push(r);
        break;
      }
    }
  }

  return { outRects, transfers };
}

function buildStats(client: RfbClient): RfbWorkerStats {
  return {
    rawRects: client.rawRects,
    copyRects: client.copyRects,
    zrleRects: client.zrleRects,
    tightFillRects: client.tightFillRects,
    tightJpegRects: client.tightJpegRects,
    tightBasicRects: client.tightBasicRects,
    cursorRects: client.cursorRects,
    fenceReplies: client.fenceReplies,
    continuousUpdates: client.continuousUpdatesActive,
    extendedClipboard: client.supportsExtendedClipboard,
    extendedDesktopSize: client.supportsExtendedDesktopSize,
    supportsFence: client.supportsFence,
    jpegQuality: client.currentJpegQuality,
    losslessOnly: client.isLosslessOnly,
    framebufferWidth: client.framebufferWidth,
    framebufferHeight: client.framebufferHeight,
  };
}

function statsFingerprint(s: RfbWorkerStats): string {
  return (
    `${s.rawRects},${s.copyRects},${s.zrleRects},${s.tightFillRects},` +
    `${s.tightJpegRects},${s.tightBasicRects},${s.cursorRects},${s.fenceReplies},` +
    `${s.continuousUpdates ? 1 : 0},${s.extendedClipboard ? 1 : 0},` +
    `${s.extendedDesktopSize ? 1 : 0},${s.supportsFence ? 1 : 0},` +
    `${s.jpegQuality},${s.losslessOnly ? 1 : 0},${s.framebufferWidth},${s.framebufferHeight}`
  );
}

/**
 * Attaches the RFB worker message handler to a `DedicatedWorkerGlobalScope` (or an in-memory
 * test scope for deterministic unit testing).
 */
export function attachRfbWorkerScope(
  scope: RfbWorkerScopeLike,
  options: AttachRfbWorkerOptions = {},
): void {
  const createWs =
    options.createWebSocket ??
    ((url: string, protocols: readonly string[]): LoopbackWebSocketLike =>
      new WebSocket(url, [...protocols]) as unknown as LoopbackWebSocketLike);
  const loopbackTimeoutMs = options.loopbackTimeoutMs ?? DEFAULT_LOOPBACK_TIMEOUT_MS;

  let client: RfbClient | null = null;
  let disposed = false;
  let frameChain: Promise<void> = Promise.resolve();
  let pendingAsyncFrames = 0;
  let lastStatsKey = '';
  const inFlightBitmaps = new Set<ImageBitmap>();

  // Opt-9: Direct loopback binary WebSocket state
  let loopbackWs: LoopbackWebSocketLike | null = null;
  let loopbackOpen = false;
  let loopbackTimer: ReturnType<typeof setTimeout> | null = null;
  let loopbackOutboundQueue: Uint8Array[] = [];
  let loopbackFlushScheduled = false;
  let tlsUpgradePaused = false;
  let pendingTlsChunks: Uint8Array[] = [];

  // Opt-10: Transferred OffscreenCanvas state
  let offscreenCanvas: OffscreenCanvas | null = null;
  let offscreenCtx: OffscreenCanvasRenderingContext2D | null = null;

  const emitStatsIfChanged = (): void => {
    if (disposed || !client) return;
    const stats = buildStats(client);
    const key = statsFingerprint(stats);
    if (key === lastStatsKey) return;
    lastStatsKey = key;
    scope.postMessage({ type: 'stats', stats });
  };

  const closeTrackedBitmaps = (rects: readonly RfbWorkerRect[]): void => {
    for (let i = 0; i < rects.length; i++) {
      const r = rects[i];
      if (r?.kind === 'bitmap' && inFlightBitmaps.delete(r.bitmap)) {
        safeCloseBitmap(r.bitmap);
      }
    }
  };

  const clearLoopbackTimer = (): void => {
    if (loopbackTimer !== null) {
      clearTimeout(loopbackTimer);
      loopbackTimer = null;
    }
  };

  const flushLoopbackOutboundNow = (): void => {
    if (loopbackOutboundQueue.length === 0) return;
    const batch = loopbackOutboundQueue;
    loopbackOutboundQueue = [];
    if (!loopbackOpen || !loopbackWs || loopbackWs.readyState !== 1) return;
    try {
      if (batch.length === 1 && batch[0]) {
        loopbackWs.send(batch[0]);
        return;
      }
      let total = 0;
      for (let i = 0; i < batch.length; i++) {
        total += batch[i]?.byteLength ?? 0;
      }
      const merged = new Uint8Array(total);
      let off = 0;
      for (let i = 0; i < batch.length; i++) {
        const chunk = batch[i];
        if (!chunk) continue;
        merged.set(chunk, off);
        off += chunk.byteLength;
      }
      loopbackWs.send(merged);
    } catch {
      // Underlying socket closing/closed; onclose reports state cleanly.
    }
  };

  const emitOutboundBytes = (bytes: Uint8Array): void => {
    if (disposed || bytes.byteLength === 0) return;
    if (loopbackOpen && loopbackWs && loopbackWs.readyState === 1) {
      loopbackOutboundQueue.push(bytes);
      if (!loopbackFlushScheduled) {
        loopbackFlushScheduled = true;
        queueMicrotask(() => {
          loopbackFlushScheduled = false;
          flushLoopbackOutboundNow();
        });
      }
      return;
    }
    const buf = toOwnedArrayBuffer(bytes);
    scope.postMessage({ type: 'sendBytes', bytes: buf }, [buf]);
  };

  const closeLoopbackSocket = (): void => {
    clearLoopbackTimer();
    flushLoopbackOutboundNow();
    loopbackOutboundQueue = [];
    loopbackFlushScheduled = false;
    pendingTlsChunks = [];
    tlsUpgradePaused = false;
    const ws = loopbackWs;
    loopbackWs = null;
    loopbackOpen = false;
    if (!ws) return;
    ws.onopen = null;
    ws.onmessage = null;
    ws.onclose = null;
    ws.onerror = null;
    try {
      ws.close(1000);
    } catch {
      // Ignore close errors on already-closed sockets.
    }
  };

  const resizeOffscreenCanvas = (newW: number, newH: number, preserveContent: boolean): void => {
    if (!offscreenCanvas || !offscreenCtx || newW <= 0 || newH <= 0) return;
    const oldW = offscreenCanvas.width;
    const oldH = offscreenCanvas.height;
    if (oldW === newW && oldH === newH) return;

    let backup: OffscreenCanvas | null = null;
    if (preserveContent && oldW > 0 && oldH > 0 && typeof OffscreenCanvas === 'function') {
      try {
        backup = new OffscreenCanvas(oldW, oldH);
        const bctx = backup.getContext('2d', { alpha: false });
        if (bctx) {
          bctx.drawImage(offscreenCanvas, 0, 0);
        } else {
          backup = null;
        }
      } catch {
        backup = null;
      }
    }

    offscreenCanvas.width = newW;
    offscreenCanvas.height = newH;
    offscreenCtx.fillStyle = '#000';
    offscreenCtx.fillRect(0, 0, newW, newH);
    if (backup) {
      try {
        offscreenCtx.drawImage(backup, 0, 0);
      } catch {
        // Ignore if backup draw fails on constrained engines.
      }
      backup.width = 0;
      backup.height = 0;
    }
  };

  const releaseOffscreenCanvas = (): void => {
    const canvas = offscreenCanvas;
    offscreenCanvas = null;
    offscreenCtx = null;
    if (canvas) {
      try {
        canvas.width = 0;
        canvas.height = 0;
      } catch {
        // Ignore already-released OffscreenCanvas errors.
      }
    }
  };

  const paintRectsToOffscreen = (rects: readonly RfbWorkerRect[]): void => {
    const canvas = offscreenCanvas;
    const ctx = offscreenCtx;
    if (!canvas || !ctx) {
      closeTrackedBitmaps(rects);
      return;
    }

    let damagedPixels = 0;
    let rectsCount = 0;
    let desktopSizeChanged = false;
    let lastCursor: RfbWorkerCursorPayload | undefined;
    const damageRects: RfbDamageRect[] = [];
    let mergedMinX = Infinity;
    let mergedMinY = Infinity;
    let mergedMaxX = -Infinity;
    let mergedMaxY = -Infinity;
    let jpegMinX = Infinity;
    let jpegMinY = Infinity;
    let jpegMaxX = -Infinity;
    let jpegMaxY = -Infinity;
    let overflowedDamage = false;
    let fallbackJpegs: RfbWorkerRect[] | null = null;

    const pushJpeg = (x: number, y: number, width: number, height: number): void => {
      if (x < jpegMinX) jpegMinX = x;
      if (y < jpegMinY) jpegMinY = y;
      if (x + width > jpegMaxX) jpegMaxX = x + width;
      if (y + height > jpegMaxY) jpegMaxY = y + height;
    };

    const pushDamage = (x: number, y: number, width: number, height: number): void => {
      if (x < mergedMinX) mergedMinX = x;
      if (y < mergedMinY) mergedMinY = y;
      if (x + width > mergedMaxX) mergedMaxX = x + width;
      if (y + height > mergedMaxY) mergedMaxY = y + height;
      if (!overflowedDamage) {
        if (damageRects.length < MAX_DAMAGE_RECTS) {
          damageRects.push({ x, y, width, height });
        } else {
          overflowedDamage = true;
        }
      }
    };

    for (let i = 0; i < rects.length; i++) {
      const r = rects[i];
      if (!r) continue;
      switch (r.kind) {
        case 'desktopSize': {
          resizeOffscreenCanvas(r.width, r.height, true);
          desktopSizeChanged = true;
          break;
        }
        case 'cursor': {
          lastCursor = {
            hotspotX: r.hotspotX,
            hotspotY: r.hotspotY,
            width: r.width,
            height: r.height,
            rgba: r.rgba,
          };
          break;
        }
        case 'fill': {
          if (r.width > 0 && r.height > 0) {
            ctx.fillStyle = `rgb(${r.r},${r.g},${r.b})`;
            ctx.fillRect(r.x, r.y, r.width, r.height);
            damagedPixels += r.width * r.height;
            rectsCount++;
            pushDamage(r.x, r.y, r.width, r.height);
          }
          break;
        }
        case 'copy': {
          if (r.width > 0 && r.height > 0) {
            ctx.drawImage(canvas, r.srcX, r.srcY, r.width, r.height, r.x, r.y, r.width, r.height);
            damagedPixels += r.width * r.height;
            rectsCount++;
            pushDamage(r.x, r.y, r.width, r.height);
          }
          break;
        }
        case 'raw': {
          if (r.width > 0 && r.height > 0) {
            if (typeof ImageData === 'function') {
              ctx.putImageData(new ImageData(r.rgba, r.width, r.height), r.x, r.y);
            } else if (typeof ctx.createImageData === 'function') {
              const img = ctx.createImageData(r.width, r.height);
              img.data.set(r.rgba);
              ctx.putImageData(img, r.x, r.y);
            }
            damagedPixels += r.width * r.height;
            rectsCount++;
            pushDamage(r.x, r.y, r.width, r.height);
          }
          break;
        }
        case 'bitmap': {
          try {
            if (r.width > 0 && r.height > 0) {
              ctx.drawImage(r.bitmap, r.x, r.y, r.width, r.height);
              damagedPixels += r.width * r.height;
              rectsCount++;
              pushDamage(r.x, r.y, r.width, r.height);
              pushJpeg(r.x, r.y, r.width, r.height);
            }
          } finally {
            inFlightBitmaps.delete(r.bitmap);
            safeCloseBitmap(r.bitmap);
          }
          break;
        }
        case 'jpeg': {
          // Forward undecoded JPEG rects to the main-thread display sink instead of silently dropping them.
          if (r.width > 0 && r.height > 0) {
            if (!fallbackJpegs) fallbackJpegs = [];
            fallbackJpegs.push(r);
            damagedPixels += r.width * r.height;
            rectsCount++;
            pushDamage(r.x, r.y, r.width, r.height);
            pushJpeg(r.x, r.y, r.width, r.height);
          }
          break;
        }
      }
    }

    if (fallbackJpegs && fallbackJpegs.length > 0) {
      const { outRects, transfers } = prepareFrameTransfer(fallbackJpegs);
      if (transfers.length > 0) {
        scope.postMessage({ type: 'frame', rects: outRects }, transfers);
      } else {
        scope.postMessage({ type: 'frame', rects: outRects });
      }
    }

    const outDamage: readonly RfbDamageRect[] =
      overflowedDamage && Number.isFinite(mergedMinX)
        ? [
            {
              x: mergedMinX,
              y: mergedMinY,
              width: Math.max(0, mergedMaxX - mergedMinX),
              height: Math.max(0, mergedMaxY - mergedMinY),
            },
          ]
        : damageRects;

    const jpegBounds: RfbDamageRect | undefined =
      Number.isFinite(jpegMinX) && jpegMaxX > jpegMinX && jpegMaxY > jpegMinY
        ? {
            x: jpegMinX,
            y: jpegMinY,
            width: jpegMaxX - jpegMinX,
            height: jpegMaxY - jpegMinY,
          }
        : undefined;

    if (lastCursor) {
      const ownedRgba = ensureOwnedClamped(lastCursor.rgba, new Set());
      const cursorPayload: RfbWorkerCursorPayload =
        ownedRgba === lastCursor.rgba ? lastCursor : { ...lastCursor, rgba: ownedRgba };
      scope.postMessage(
        {
          type: 'framePainted',
          width: canvas.width,
          height: canvas.height,
          damagedPixels,
          rectsCount,
          rects: outDamage,
          ...(jpegBounds ? { jpegBounds } : {}),
          ...(desktopSizeChanged ? { desktopSizeChanged: true } : {}),
          cursor: cursorPayload,
        },
        [cursorPayload.rgba.buffer],
      );
    } else {
      scope.postMessage({
        type: 'framePainted',
        width: canvas.width,
        height: canvas.height,
        damagedPixels,
        rectsCount,
        rects: outDamage,
        ...(jpegBounds ? { jpegBounds } : {}),
        ...(desktopSizeChanged ? { desktopSizeChanged: true } : {}),
      });
    }
    emitStatsIfChanged();
  };

  const postFrame = (rects: readonly RfbWorkerRect[]): void => {
    if (disposed) {
      closeTrackedBitmaps(rects);
      return;
    }
    if (offscreenCanvas && offscreenCtx) {
      paintRectsToOffscreen(rects);
      return;
    }
    const { outRects, transfers } = prepareFrameTransfer(rects);
    for (let i = 0; i < outRects.length; i++) {
      const r = outRects[i];
      if (r?.kind === 'bitmap') {
        inFlightBitmaps.delete(r.bitmap);
      }
    }
    try {
      if (transfers.length > 0) {
        scope.postMessage({ type: 'frame', rects: outRects }, transfers);
      } else {
        scope.postMessage({ type: 'frame', rects: outRects });
      }
    } catch {
      closeWorkerRectBitmaps(outRects);
      return;
    }
    emitStatsIfChanged();
  };

  const decodeRect = async (rect: RfbRect): Promise<RfbWorkerRect> => {
    const createBitmap = globalThis.createImageBitmap;
    if (rect.kind !== 'jpeg' || typeof createBitmap !== 'function') {
      return rect;
    }
    try {
      const blob = new Blob([rect.jpeg], { type: 'image/jpeg' });
      const bitmap = await createBitmap(blob);
      if (disposed) {
        safeCloseBitmap(bitmap);
        return rect;
      }
      inFlightBitmaps.add(bitmap);
      return {
        kind: 'bitmap',
        x: rect.x,
        y: rect.y,
        width: rect.width,
        height: rect.height,
        bitmap,
      };
    } catch {
      // Fall back to transferring raw JPEG bytes if worker-side decode fails.
      return rect;
    }
  };

  const handleFrame = (rects: readonly RfbRect[]): void => {
    if (disposed) return;
    const canDecodeJpeg = typeof globalThis.createImageBitmap === 'function';
    const hasJpeg = canDecodeJpeg && rects.some((r) => r.kind === 'jpeg');

    if (!hasJpeg && pendingAsyncFrames === 0) {
      postFrame(rects);
      return;
    }

    pendingAsyncFrames++;
    const decodedPromise: Promise<readonly RfbWorkerRect[]> = hasJpeg
      ? Promise.all(rects.map((r) => decodeRect(r)))
      : Promise.resolve(rects);

    frameChain = frameChain.then(async () => {
      try {
        const outRects = await decodedPromise;
        if (disposed) {
          closeTrackedBitmaps(outRects);
          return;
        }
        postFrame(outRects);
      } catch (err: unknown) {
        if (!disposed) {
          scope.postMessage({
            type: 'error',
            message: err instanceof Error ? err.message : String(err),
            authFailed: false,
          });
        }
      } finally {
        pendingAsyncFrames--;
      }
    });
  };

  const feedIncomingBytes = (bytes: Uint8Array): void => {
    if (disposed || !client || bytes.byteLength === 0) return;
    if (tlsUpgradePaused) {
      pendingTlsChunks.push(bytes);
      return;
    }
    client.feed(bytes);
    emitStatsIfChanged();
  };

  const handleCaptureSnapshot = async (requestId: number, maxWidth: number): Promise<void> => {
    if (disposed) return;
    const canvas = offscreenCanvas;
    if (!canvas || canvas.width <= 0 || canvas.height <= 0) {
      scope.postMessage({ type: 'snapshot', requestId, dataUrl: null });
      return;
    }
    let scratch: OffscreenCanvas | null = null;
    try {
      const k = Math.min(1, maxWidth > 0 ? maxWidth / canvas.width : 1);
      const w = Math.max(1, Math.round(canvas.width * k));
      const h = Math.max(1, Math.round(canvas.height * k));

      let target: OffscreenCanvas = canvas;
      if (typeof OffscreenCanvas === 'function') {
        scratch = new OffscreenCanvas(w, h);
        const sctx = scratch.getContext('2d', { alpha: false });
        if (sctx) {
          sctx.fillStyle = '#000';
          sctx.fillRect(0, 0, w, h);
          sctx.drawImage(canvas, 0, 0, w, h);
          target = scratch;
        }
      }

      if (typeof target.convertToBlob !== 'function') {
        scope.postMessage({ type: 'snapshot', requestId, dataUrl: null });
        return;
      }
      const blob = await target.convertToBlob({ type: 'image/jpeg', quality: 0.72 });
      if (disposed) return;
      const ab = await blob.arrayBuffer();
      if (disposed) return;
      const dataUrl = `data:image/jpeg;base64,${bytesToBase64(new Uint8Array(ab))}`;
      scope.postMessage({ type: 'snapshot', requestId, dataUrl });
    } catch {
      if (!disposed) {
        scope.postMessage({ type: 'snapshot', requestId, dataUrl: null });
      }
    } finally {
      if (scratch) {
        scratch.width = 0;
        scratch.height = 0;
      }
    }
  };

  scope.onmessage = (ev: { readonly data: RfbWorkerCommand }) => {
    const msg = ev.data;
    if (!msg || disposed) return;

    switch (msg.type) {
      case 'init': {
        lastStatsKey = '';
        tlsUpgradePaused = false;
        pendingTlsChunks = [];
        client = new RfbClient({
          ...(msg.username !== undefined ? { username: msg.username } : {}),
          ...(msg.password !== undefined ? { password: msg.password } : {}),
          ...(msg.tlsUpgradeSupported !== undefined
            ? { tlsUpgradeSupported: msg.tlsUpgradeSupported }
            : {}),
          ...(msg.jpegQuality !== undefined ? { jpegQuality: msg.jpegQuality } : {}),
          ...(msg.compressionLevel !== undefined ? { compressionLevel: msg.compressionLevel } : {}),
          callbacks: {
            sendBytes: (bytes) => {
              emitOutboundBytes(bytes);
            },
            onReady: ({ width, height, name }) => {
              if (disposed) return;
              if (offscreenCanvas && offscreenCtx && width > 0 && height > 0) {
                resizeOffscreenCanvas(width, height, false);
              }
              scope.postMessage({ type: 'ready', width, height, name });
              emitStatsIfChanged();
            },
            onFrame: (rects) => {
              handleFrame(rects);
            },
            onClipboard: (text) => {
              if (disposed) return;
              scope.postMessage({ type: 'clipboard', text });
            },
            onDesktopName: (name) => {
              if (disposed) return;
              scope.postMessage({ type: 'desktopName', name });
            },
            onFence: (flags, payload) => {
              if (disposed) return;
              const buf = toOwnedArrayBuffer(payload);
              scope.postMessage({ type: 'fence', flags, payload: buf }, [buf]);
              emitStatsIfChanged();
            },
            onTlsUpgrade: (allowSelfSigned) => {
              if (disposed) return;
              // Ensure VeNCrypt subtype bytes reach the loopback socket before native starts TLS.
              flushLoopbackOutboundNow();
              tlsUpgradePaused = true;
              scope.postMessage({ type: 'tlsUpgrade', allowSelfSigned });
            },
            onError: (message, authFailed = false) => {
              if (disposed) return;
              scope.postMessage({ type: 'error', message, authFailed });
            },
          },
        });
        return;
      }

      case 'connectLoopback': {
        closeLoopbackSocket();
        let ws: LoopbackWebSocketLike;
        try {
          ws = createWs(msg.url, [msg.subprotocol]);
        } catch (err: unknown) {
          scope.postMessage({
            type: 'loopbackFailed',
            reason: err instanceof Error ? err.message : String(err),
          });
          return;
        }
        ws.binaryType = 'arraybuffer';
        loopbackWs = ws;
        loopbackOpen = false;

        loopbackTimer = setTimeout(() => {
          if (disposed || loopbackWs !== ws || loopbackOpen) return;
          closeLoopbackSocket();
          scope.postMessage({
            type: 'loopbackFailed',
            reason: `Loopback WebSocket connect timed out after ${loopbackTimeoutMs} ms`,
          });
        }, loopbackTimeoutMs);

        ws.onopen = () => {
          if (disposed || loopbackWs !== ws) {
            try {
              ws.close(1000);
            } catch {
              // ignore
            }
            return;
          }
          clearLoopbackTimer();
          loopbackOpen = true;
          flushLoopbackOutboundNow();
          scope.postMessage({ type: 'loopbackOpen' });
        };

        ws.onmessage = (wsEv) => {
          if (disposed || loopbackWs !== ws || !client) return;
          const data = wsEv.data;
          if (data instanceof ArrayBuffer) {
            feedIncomingBytes(new Uint8Array(data));
          } else if (ArrayBuffer.isView(data)) {
            feedIncomingBytes(new Uint8Array(data.buffer, data.byteOffset, data.byteLength));
          } else if (typeof Blob !== 'undefined' && data instanceof Blob) {
            void data.arrayBuffer().then((buf) => {
              if (!disposed && loopbackWs === ws) {
                feedIncomingBytes(new Uint8Array(buf));
              }
            });
          }
        };

        ws.onerror = () => {
          if (disposed || loopbackWs !== ws || loopbackOpen) return;
          closeLoopbackSocket();
          scope.postMessage({
            type: 'loopbackFailed',
            reason: 'Loopback WebSocket failed before opening',
          });
        };

        ws.onclose = (closeEv) => {
          if (disposed || loopbackWs !== ws) return;
          const wasOpen = loopbackOpen;
          clearLoopbackTimer();
          loopbackWs = null;
          loopbackOpen = false;
          loopbackOutboundQueue = [];
          loopbackFlushScheduled = false;
          if (!wasOpen) {
            scope.postMessage({
              type: 'loopbackFailed',
              reason: closeEv?.reason || 'Loopback WebSocket closed before opening',
            });
          } else {
            scope.postMessage({
              type: 'loopbackClosed',
              code: typeof closeEv?.code === 'number' ? closeEv.code : 1006,
              reason: typeof closeEv?.reason === 'string' ? closeEv.reason : '',
            });
          }
        };
        return;
      }

      case 'disconnectLoopback': {
        closeLoopbackSocket();
        return;
      }

      case 'attachCanvas': {
        releaseOffscreenCanvas();
        const candidate = msg.canvas;
        let ctx: OffscreenCanvasRenderingContext2D | null;
        try {
          if (msg.width > 0 && msg.height > 0) {
            candidate.width = msg.width;
            candidate.height = msg.height;
          }
          ctx =
            (candidate.getContext('2d', {
              alpha: false,
            }) as OffscreenCanvasRenderingContext2D | null) ??
            (candidate.getContext('2d') as OffscreenCanvasRenderingContext2D | null);
        } catch {
          ctx = null;
        }
        if (!ctx) {
          try {
            candidate.width = 0;
            candidate.height = 0;
          } catch {
            // ignore
          }
          scope.postMessage({
            type: 'offscreenFailed',
            reason: 'OffscreenCanvas 2D context is unavailable in RFB worker',
          });
          return;
        }
        offscreenCanvas = candidate;
        offscreenCtx = ctx;
        if (client && client.framebufferWidth > 0 && client.framebufferHeight > 0) {
          resizeOffscreenCanvas(client.framebufferWidth, client.framebufferHeight, false);
        }
        scope.postMessage({ type: 'offscreenReady' });
        return;
      }

      case 'releaseCanvas': {
        releaseOffscreenCanvas();
        return;
      }

      case 'captureSnapshot': {
        void handleCaptureSnapshot(msg.requestId, msg.maxWidth);
        return;
      }

      case 'feed': {
        if (!client) return;
        client.feed(new Uint8Array(msg.bytes));
        emitStatsIfChanged();
        if (pendingAsyncFrames >= 2) {
          // End-to-end TCP backpressure: wait for in-flight ImageBitmap decode queue to drain before ACKing native TCP!
          void frameChain.then(() => {
            if (!disposed) scope.postMessage({ type: 'chunkAck' });
          });
        } else {
          scope.postMessage({ type: 'chunkAck' });
        }
        return;
      }

      case 'requestUpdate': {
        client?.requestUpdate(msg.incremental, msg.x, msg.y, msg.width, msg.height);
        return;
      }

      case 'sendPointer': {
        client?.sendPointerEvent(msg.x, msg.y, msg.buttonMask);
        return;
      }

      case 'sendKey': {
        client?.sendKeyEvent(msg.keysym, msg.pressed);
        return;
      }

      case 'sendRaw': {
        if (msg.bytes.byteLength > 0) {
          emitOutboundBytes(new Uint8Array(msg.bytes));
        }
        return;
      }

      case 'sendClipboard': {
        client?.sendClipboard(msg.text);
        return;
      }

      case 'sendSetDesktopSize': {
        client?.sendSetDesktopSize(msg.width, msg.height);
        return;
      }

      case 'sendFence': {
        client?.sendFence(msg.flags, msg.payload ? new Uint8Array(msg.payload) : new Uint8Array(0));
        return;
      }

      case 'setEncodings': {
        client?.setEncodings(msg.jpegQuality, msg.compressionLevel, msg.losslessOnly);
        emitStatsIfChanged();
        return;
      }

      case 'resumeAfterTlsUpgrade': {
        tlsUpgradePaused = false;
        client?.resumeAfterTlsUpgrade();
        if (pendingTlsChunks.length > 0 && client) {
          const queued = pendingTlsChunks;
          pendingTlsChunks = [];
          for (let i = 0; i < queued.length; i++) {
            const c = queued[i];
            if (c) client.feed(c);
          }
        }
        emitStatsIfChanged();
        return;
      }

      case 'dispose': {
        disposed = true;
        closeLoopbackSocket();
        client = null;
        releaseOffscreenCanvas();
        for (const bmp of inFlightBitmaps) {
          safeCloseBitmap(bmp);
        }
        inFlightBitmaps.clear();
        return;
      }
    }
  };
}

// Auto-initialize only when executing inside an actual DedicatedWorkerGlobalScope.
const g = globalThis as unknown as {
  self?: RfbWorkerScopeLike;
  document?: unknown;
};
if (typeof g.document === 'undefined' && g.self && typeof g.self.postMessage === 'function') {
  attachRfbWorkerScope(g.self);
}
