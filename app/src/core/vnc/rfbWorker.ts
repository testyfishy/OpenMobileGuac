/**
 * Dedicated ES module Web Worker hosting `RfbClient` completely off the UI main thread (v2.3).
 *
 * Moves RFB binary framing, persistent RFC 1950/1951 `ZlibInflater` streams, `ZRLE`, `Tight`
 * (Fill / Copy / Palette / Gradient), and `TightJPEG` `createImageBitmap` decoding onto a
 * background thread, transferring decoded `ImageBitmap` and RGBA `ArrayBuffer` payloads back
 * to the main thread with zero-copy ownership transfer and strict FIFO frame ordering.
 */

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
    `${s.jpegQuality},${s.framebufferWidth},${s.framebufferHeight}`
  );
}

/**
 * Attaches the RFB worker message handler to a `DedicatedWorkerGlobalScope` (or an in-memory
 * test scope for deterministic unit testing).
 */
export function attachRfbWorkerScope(scope: RfbWorkerScopeLike): void {
  let client: RfbClient | null = null;
  let disposed = false;
  let frameChain: Promise<void> = Promise.resolve();
  let pendingAsyncFrames = 0;
  let lastStatsKey = '';
  const inFlightBitmaps = new Set<ImageBitmap>();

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

  const postFrame = (rects: readonly RfbWorkerRect[]): void => {
    if (disposed) {
      closeTrackedBitmaps(rects);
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

  scope.onmessage = (ev: { readonly data: RfbWorkerCommand }) => {
    const msg = ev.data;
    if (!msg || disposed) return;

    switch (msg.type) {
      case 'init': {
        lastStatsKey = '';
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
              if (disposed) return;
              const buf = toOwnedArrayBuffer(bytes);
              scope.postMessage({ type: 'sendBytes', bytes: buf }, [buf]);
            },
            onReady: ({ width, height, name }) => {
              if (disposed) return;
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
          scope.postMessage({ type: 'sendBytes', bytes: msg.bytes }, [msg.bytes]);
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
        client?.setEncodings(msg.jpegQuality, msg.compressionLevel);
        emitStatsIfChanged();
        return;
      }

      case 'resumeAfterTlsUpgrade': {
        client?.resumeAfterTlsUpgrade();
        emitStatsIfChanged();
        return;
      }

      case 'dispose': {
        disposed = true;
        client = null;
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
