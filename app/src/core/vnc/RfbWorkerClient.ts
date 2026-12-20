/**
 * Main-thread bridge for the dedicated RFB protocol Web Worker (`rfbWorker.ts`, v2.3).
 *
 * Transfers inbound wire chunks zero-copy into the worker (`feed(chunk)`), mirrors every
 * `RfbClient` control method, caches live telemetry counters, and delivers decoded frames
 * (including zero-copy `ImageBitmap` rects from worker-side TightJPEG decoding) back to the
 * display sink while guaranteeing zero `ImageBitmap` GPU texture leaks on or after `dispose()`.
 */

import {
  closeWorkerRectBitmaps,
  type RfbBitmapRect,
  type RfbDamageRect,
  type RfbWorkerCommand,
  type RfbWorkerCursorPayload,
  type RfbWorkerEvent,
  type RfbWorkerRect,
  type RfbWorkerStats,
} from './rfbWorker.ts';

export type {
  RfbBitmapRect,
  RfbDamageRect,
  RfbWorkerCommand,
  RfbWorkerCursorPayload,
  RfbWorkerEvent,
  RfbWorkerRect,
  RfbWorkerStats,
};

export interface RfbFramePaintedInfo {
  readonly width: number;
  readonly height: number;
  readonly damagedPixels: number;
  readonly rectsCount: number;
  readonly rects: readonly RfbDamageRect[];
  readonly jpegBounds?: RfbDamageRect;
  readonly desktopSizeChanged?: boolean;
  readonly cursor?: RfbWorkerCursorPayload;
}

export interface RfbWorkerLike {
  onmessage: ((ev: { readonly data: RfbWorkerEvent }) => void) | null;
  onerror: ((ev: unknown) => void) | null;
  postMessage(message: RfbWorkerCommand, transfer?: Transferable[]): void;
  terminate(): void;
}

export interface RfbWorkerCallbacks {
  readonly sendBytes: (bytes: Uint8Array<ArrayBuffer>) => void;
  readonly onReady: (info: {
    readonly width: number;
    readonly height: number;
    readonly name: string;
  }) => void;
  readonly onFrame: (rects: readonly RfbWorkerRect[]) => void;
  readonly onClipboard: (text: string) => void;
  readonly onError: (message: string, authFailed?: boolean) => void;
  readonly onTlsUpgrade?: (allowSelfSigned: boolean) => void;
  readonly onFence?: (flags: number, payload: Uint8Array<ArrayBuffer>) => void;
  readonly onDesktopName?: (name: string) => void;
  readonly onStats?: (stats: RfbWorkerStats) => void;
  /** Called once the worker has processed (and applied backpressure for) a fed TCP chunk. */
  readonly onChunkProcessed?: () => void;
  /** Called if the worker fails to start before delivering any message (allows in-thread fallback). */
  readonly onWorkerStartupError?: (message: string) => void;
  /** Opt-9: direct loopback binary WebSocket opened inside the RFB worker. */
  readonly onLoopbackOpen?: () => void;
  /** Opt-9: direct loopback binary WebSocket failed/timed out before opening (caller should fall back to `ackTcp`). */
  readonly onLoopbackFailed?: (reason: string) => void;
  /** Opt-9: direct loopback binary WebSocket closed after opening. */
  readonly onLoopbackClosed?: (code: number, reason: string) => void;
  /** Opt-10: worker painted one frame directly onto its transferred `OffscreenCanvas`. */
  readonly onFramePainted?: (info: RfbFramePaintedInfo) => void;
  /** Opt-10: worker acquired a valid 2D `OffscreenCanvas` context and is painting directly. */
  readonly onOffscreenReady?: () => void;
  /** Opt-10: worker could not acquire a 2D `OffscreenCanvas` context (caller should fall back). */
  readonly onOffscreenFailed?: (reason: string) => void;
}

export interface RfbWorkerClientOptions {
  readonly username?: string;
  readonly password?: string;
  readonly tlsUpgradeSupported?: boolean;
  readonly jpegQuality?: number;
  readonly compressionLevel?: number;
  /** Optional injected worker (for deterministic tests or custom worker creation). */
  readonly worker?: RfbWorkerLike;
  readonly callbacks: RfbWorkerCallbacks;
}

const INITIAL_STATS: RfbWorkerStats = {
  rawRects: 0,
  copyRects: 0,
  zrleRects: 0,
  tightFillRects: 0,
  tightJpegRects: 0,
  tightBasicRects: 0,
  cursorRects: 0,
  fenceReplies: 0,
  continuousUpdates: false,
  extendedClipboard: false,
  extendedDesktopSize: false,
  supportsFence: false,
  jpegQuality: 6,
  losslessOnly: false,
  framebufferWidth: 0,
  framebufferHeight: 0,
};

function toOwnedArrayBuffer(chunk: Uint8Array): ArrayBuffer {
  if (
    chunk.buffer instanceof ArrayBuffer &&
    chunk.byteOffset === 0 &&
    chunk.byteLength === chunk.buffer.byteLength
  ) {
    return chunk.buffer;
  }
  const copy = new Uint8Array(chunk.byteLength);
  copy.set(chunk);
  return copy.buffer;
}

/**
 * Lazily creates the dedicated ES module RFB Web Worker when supported by the runtime.
 * Returns `null` when `Worker` is unavailable (e.g. Node tests) or blocked by CSP/sandbox.
 */
export function tryCreateRfbWorker(): RfbWorkerLike | null {
  if (typeof Worker !== 'function') return null;
  try {
    return new Worker(new URL('./rfbWorker.ts', import.meta.url), {
      type: 'module',
    }) as unknown as RfbWorkerLike;
  } catch {
    return null;
  }
}

export class RfbWorkerClient {
  private worker: RfbWorkerLike | null;
  private readonly cb: RfbWorkerCallbacks;
  private disposed = false;
  private receivedAnyMessage = false;
  private stats: RfbWorkerStats;
  private nextSnapshotId = 1;
  private readonly pendingSnapshots = new Map<
    number,
    {
      readonly resolve: (dataUrl: string | null) => void;
      readonly timer: ReturnType<typeof setTimeout>;
    }
  >();

  constructor(options: RfbWorkerClientOptions) {
    this.cb = options.callbacks;
    this.stats = {
      ...INITIAL_STATS,
      jpegQuality: Math.max(0, Math.min(9, Math.round(options.jpegQuality ?? 6))),
    };

    const worker = options.worker ?? tryCreateRfbWorker();
    this.worker = worker;
    if (!worker) {
      this.disposed = true;
      return;
    }

    worker.onmessage = (ev) => this.handleMessage(ev.data);
    worker.onerror = (ev) => {
      if (this.disposed) return;
      const message =
        ev &&
        typeof ev === 'object' &&
        'message' in ev &&
        typeof ev.message === 'string' &&
        ev.message.length > 0
          ? ev.message
          : 'RFB worker failed';
      const isStartup = !this.receivedAnyMessage;
      this.dispose();
      if (isStartup && this.cb.onWorkerStartupError) {
        this.cb.onWorkerStartupError(message);
      } else {
        this.cb.onError(message, false);
      }
    };

    this.post({
      type: 'init',
      ...(options.username !== undefined ? { username: options.username } : {}),
      ...(options.password !== undefined ? { password: options.password } : {}),
      ...(options.tlsUpgradeSupported !== undefined
        ? { tlsUpgradeSupported: options.tlsUpgradeSupported }
        : {}),
      ...(options.jpegQuality !== undefined ? { jpegQuality: options.jpegQuality } : {}),
      ...(options.compressionLevel !== undefined
        ? { compressionLevel: options.compressionLevel }
        : {}),
    });
  }

  get available(): boolean {
    return !this.disposed && this.worker !== null;
  }

  get isDisposed(): boolean {
    return this.disposed;
  }

  get framebufferWidth(): number {
    return this.stats.framebufferWidth;
  }

  get framebufferHeight(): number {
    return this.stats.framebufferHeight;
  }

  get supportsExtendedDesktopSize(): boolean {
    return this.stats.extendedDesktopSize;
  }

  get continuousUpdatesActive(): boolean {
    return this.stats.continuousUpdates;
  }

  get supportsFence(): boolean {
    return this.stats.supportsFence;
  }

  get supportsExtendedClipboard(): boolean {
    return this.stats.extendedClipboard;
  }

  get currentJpegQuality(): number {
    return this.stats.jpegQuality;
  }

  get isLosslessOnly(): boolean {
    return this.stats.losslessOnly;
  }

  get rawRects(): number {
    return this.stats.rawRects;
  }

  get copyRects(): number {
    return this.stats.copyRects;
  }

  get zrleRects(): number {
    return this.stats.zrleRects;
  }

  get tightFillRects(): number {
    return this.stats.tightFillRects;
  }

  get tightJpegRects(): number {
    return this.stats.tightJpegRects;
  }

  get tightBasicRects(): number {
    return this.stats.tightBasicRects;
  }

  get cursorRects(): number {
    return this.stats.cursorRects;
  }

  get fenceReplies(): number {
    return this.stats.fenceReplies;
  }

  getStats(): RfbWorkerStats {
    return this.stats;
  }

  /** Transfers an incoming RFB byte chunk into the worker with zero-copy buffer ownership. */
  feed(chunk: Uint8Array): void {
    if (this.disposed || !this.worker || chunk.byteLength === 0) return;
    const buf = toOwnedArrayBuffer(chunk);
    this.post({ type: 'feed', bytes: buf }, [buf]);
  }

  requestUpdate(incremental: boolean, x?: number, y?: number, w?: number, h?: number): void {
    this.post({
      type: 'requestUpdate',
      incremental,
      ...(x !== undefined ? { x } : {}),
      ...(y !== undefined ? { y } : {}),
      ...(w !== undefined ? { width: w } : {}),
      ...(h !== undefined ? { height: h } : {}),
    });
  }

  sendPointerEvent(x: number, y: number, buttonMask: number): void {
    this.post({ type: 'sendPointer', x, y, buttonMask });
  }

  sendKeyEvent(keysym: number, pressed: boolean): void {
    this.post({ type: 'sendKey', keysym, pressed });
  }

  /** Transfers pre-encoded raw RFB wire bytes through the worker in strict command order. */
  sendRawBytes(bytes: Uint8Array): void {
    if (this.disposed || !this.worker || bytes.byteLength === 0) return;
    const buf = toOwnedArrayBuffer(bytes);
    this.post({ type: 'sendRaw', bytes: buf }, [buf]);
  }

  sendClipboard(text: string): void {
    this.post({ type: 'sendClipboard', text });
  }

  sendSetDesktopSize(width: number, height: number): void {
    this.post({ type: 'sendSetDesktopSize', width, height });
  }

  sendFence(flags: number, payload?: Uint8Array): void {
    if (payload && payload.byteLength > 0) {
      // Copy payload so callers' buffers are never detached unexpectedly.
      const buf = payload.slice().buffer;
      this.post({ type: 'sendFence', flags, payload: buf }, [buf]);
      return;
    }
    this.post({ type: 'sendFence', flags });
  }

  setEncodings(jpegQuality?: number, compressionLevel?: number, losslessOnly?: boolean): void {
    if (jpegQuality !== undefined || losslessOnly !== undefined) {
      this.stats = {
        ...this.stats,
        ...(jpegQuality !== undefined
          ? { jpegQuality: Math.max(0, Math.min(9, Math.round(jpegQuality))) }
          : {}),
        ...(losslessOnly !== undefined ? { losslessOnly } : {}),
      };
    }
    this.post({
      type: 'setEncodings',
      ...(jpegQuality !== undefined ? { jpegQuality } : {}),
      ...(compressionLevel !== undefined ? { compressionLevel } : {}),
      ...(losslessOnly !== undefined ? { losslessOnly } : {}),
    });
  }

  resumeAfterTlsUpgrade(): void {
    this.post({ type: 'resumeAfterTlsUpgrade' });
  }

  /** Opt-9: open the native loopback binary WebSocket directly inside the worker. */
  connectLoopback(url: string, subprotocol: string): void {
    this.post({ type: 'connectLoopback', url, subprotocol });
  }

  /** Opt-9: close any active worker loopback WebSocket. */
  disconnectLoopback(): void {
    this.post({ type: 'disconnectLoopback' });
  }

  /** Opt-10: transfer ownership of an `OffscreenCanvas` into the worker for direct painting. */
  attachCanvas(canvas: OffscreenCanvas, width: number, height: number): void {
    this.post({ type: 'attachCanvas', canvas, width, height }, [canvas as unknown as Transferable]);
  }

  /** Opt-10: zero and release the worker's `OffscreenCanvas` VRAM (e.g., on canvas hibernation). */
  releaseCanvas(): void {
    this.post({ type: 'releaseCanvas' });
  }

  /** Opt-10: capture a JPEG data-URL snapshot directly from the worker's `OffscreenCanvas`. */
  captureSnapshot(maxWidth: number): Promise<string | null> {
    if (this.disposed || !this.worker) return Promise.resolve(null);
    const requestId = this.nextSnapshotId++;
    return new Promise<string | null>((resolve) => {
      const timer = setTimeout(() => {
        if (this.pendingSnapshots.delete(requestId)) {
          resolve(null);
        }
      }, 2000);
      this.pendingSnapshots.set(requestId, { resolve, timer });
      this.post({ type: 'captureSnapshot', requestId, maxWidth });
    });
  }

  /**
   * Disposes the worker bridge and terminates the worker. Installs a lightweight post-dispose
   * message sink so any already-queued late `frame` events immediately `.close()` transferred
   * `ImageBitmap`s with zero GPU texture leaks.
   */
  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    for (const entry of this.pendingSnapshots.values()) {
      clearTimeout(entry.timer);
      entry.resolve(null);
    }
    this.pendingSnapshots.clear();
    const w = this.worker;
    this.worker = null;
    if (!w) return;

    w.onerror = null;
    w.onmessage = (ev) => {
      if (ev.data && ev.data.type === 'frame') {
        closeWorkerRectBitmaps(ev.data.rects);
      }
    };
    try {
      w.postMessage({ type: 'dispose' });
    } catch {
      // Worker may already be closed.
    }
    try {
      w.terminate();
    } catch {
      // Ignore terminate errors on already-closed workers.
    }
  }

  private post(cmd: RfbWorkerCommand, transfer?: Transferable[]): void {
    if (this.disposed || !this.worker) return;
    try {
      if (transfer && transfer.length > 0) {
        this.worker.postMessage(cmd, transfer);
      } else {
        this.worker.postMessage(cmd);
      }
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      this.dispose();
      this.cb.onError(`RFB worker postMessage failed: ${message}`, false);
    }
  }

  private handleMessage(msg: RfbWorkerEvent | undefined): void {
    if (!msg) return;
    if (this.disposed) {
      if (msg.type === 'frame') {
        closeWorkerRectBitmaps(msg.rects);
      }
      return;
    }

    this.receivedAnyMessage = true;
    switch (msg.type) {
      case 'sendBytes': {
        this.cb.sendBytes(new Uint8Array(msg.bytes));
        return;
      }
      case 'ready': {
        this.stats = {
          ...this.stats,
          framebufferWidth: msg.width,
          framebufferHeight: msg.height,
        };
        this.cb.onReady({ width: msg.width, height: msg.height, name: msg.name });
        return;
      }
      case 'frame': {
        this.cb.onFrame(msg.rects);
        return;
      }
      case 'framePainted': {
        this.cb.onFramePainted?.({
          width: msg.width,
          height: msg.height,
          damagedPixels: msg.damagedPixels,
          rectsCount: msg.rectsCount,
          rects: msg.rects,
          ...(msg.jpegBounds ? { jpegBounds: msg.jpegBounds } : {}),
          ...(msg.desktopSizeChanged ? { desktopSizeChanged: true } : {}),
          ...(msg.cursor ? { cursor: msg.cursor } : {}),
        });
        return;
      }
      case 'offscreenReady': {
        this.cb.onOffscreenReady?.();
        return;
      }
      case 'offscreenFailed': {
        this.cb.onOffscreenFailed?.(msg.reason);
        return;
      }
      case 'snapshot': {
        const entry = this.pendingSnapshots.get(msg.requestId);
        if (entry) {
          this.pendingSnapshots.delete(msg.requestId);
          clearTimeout(entry.timer);
          entry.resolve(msg.dataUrl);
        }
        return;
      }
      case 'loopbackOpen': {
        this.cb.onLoopbackOpen?.();
        return;
      }
      case 'loopbackFailed': {
        this.cb.onLoopbackFailed?.(msg.reason);
        return;
      }
      case 'loopbackClosed': {
        this.cb.onLoopbackClosed?.(msg.code, msg.reason);
        return;
      }
      case 'clipboard': {
        this.cb.onClipboard(msg.text);
        return;
      }
      case 'desktopName': {
        this.cb.onDesktopName?.(msg.name);
        return;
      }
      case 'fence': {
        this.cb.onFence?.(msg.flags, new Uint8Array(msg.payload));
        return;
      }
      case 'tlsUpgrade': {
        this.cb.onTlsUpgrade?.(msg.allowSelfSigned);
        return;
      }
      case 'error': {
        this.cb.onError(msg.message, msg.authFailed);
        return;
      }
      case 'stats': {
        this.stats = msg.stats;
        this.cb.onStats?.(msg.stats);
        return;
      }
      case 'chunkAck': {
        this.cb.onChunkProcessed?.();
        return;
      }
    }
  }
}
