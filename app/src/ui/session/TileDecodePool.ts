/**
 * TileDecodePool (v2.1 Opt-7): manages a lazy dedicated Web Worker that decodes Base64 VNC tile
 * payloads into transferable `ImageBitmap` objects completely off the UI main thread.
 *
 * Gracefully degrades (returns `null` from `getSharedTileDecodePool()`) whenever `Worker` or
 * `createImageBitmap` is unavailable or blocked by environment constraints (e.g. Node unit tests).
 */

import type { CloseableImage } from './displayAdapter.ts';
import type { TileWorkerRequest, TileWorkerResponse } from './tileDecodeWorker.ts';

export interface TileWorkerLike {
  onmessage: ((ev: { readonly data: TileWorkerResponse }) => void) | null;
  onerror: ((ev: unknown) => void) | null;
  postMessage(msg: TileWorkerRequest, transfer?: Transferable[]): void;
  terminate(): void;
}

interface PendingJob {
  readonly resolve: (img: CloseableImage) => void;
  readonly reject: (err: unknown) => void;
  cancelled: boolean;
}

export class TileDecodePool {
  private worker: TileWorkerLike | null;
  private readonly pending = new Map<number, PendingJob>();
  private nextId = 1;
  private broken = false;

  /** Metrics exposed for diagnostics and A/B verification. */
  dispatched = 0;
  completed = 0;
  cancelled = 0;

  constructor(worker: TileWorkerLike) {
    this.worker = worker;
    worker.onmessage = (ev) => this.handleMessage(ev.data);
    worker.onerror = () => this.failAll(new Error('Tile decode worker failed'));
  }

  get available(): boolean {
    return !this.broken && this.worker !== null;
  }

  decode(
    mimetype: string,
    chunks: readonly string[],
  ): { readonly promise: Promise<CloseableImage>; readonly cancel: () => void } {
    if (!this.worker || this.broken) {
      return {
        promise: Promise.reject(new Error('TileDecodePool unavailable')),
        cancel: () => undefined,
      };
    }

    const id = this.nextId++;
    this.dispatched++;
    let jobRef: PendingJob | null = null;

    const promise = new Promise<CloseableImage>((resolve, reject) => {
      jobRef = { resolve, reject, cancelled: false };
      this.pending.set(id, jobRef);
      try {
        this.worker?.postMessage({ type: 'decode', id, mimetype, chunks });
      } catch (err) {
        this.pending.delete(id);
        reject(err);
      }
    });

    const cancel = () => {
      if (!jobRef || jobRef.cancelled) return;
      jobRef.cancelled = true;
      this.cancelled++;
      if (this.pending.delete(id)) {
        try {
          this.worker?.postMessage({ type: 'cancel', id });
        } catch {
          // ignore
        }
        jobRef.reject(new Error('Cancelled'));
      }
    };

    return { promise, cancel };
  }

  /**
   * Zero-copy binary decode (v2.2 Direct VNC TightJPEG): transfers raw JPEG/PNG/WebP bytes
   * directly to the worker with zero Base64 overhead.
   */
  decodeBytes(
    mimetype: string,
    bytes: Uint8Array<ArrayBuffer>,
  ): { readonly promise: Promise<CloseableImage>; readonly cancel: () => void } {
    if (!this.worker || this.broken) {
      return {
        promise: Promise.reject(new Error('TileDecodePool unavailable')),
        cancel: () => undefined,
      };
    }

    const id = this.nextId++;
    this.dispatched++;
    let jobRef: PendingJob | null = null;
    const buf =
      bytes.byteOffset === 0 && bytes.byteLength === bytes.buffer.byteLength
        ? bytes.buffer
        : bytes.slice().buffer;

    const promise = new Promise<CloseableImage>((resolve, reject) => {
      jobRef = { resolve, reject, cancelled: false };
      this.pending.set(id, jobRef);
      try {
        this.worker?.postMessage({ type: 'decodeBytes', id, mimetype, bytes: buf }, [buf]);
      } catch (err) {
        this.pending.delete(id);
        reject(err);
      }
    });

    const cancel = () => {
      if (!jobRef || jobRef.cancelled) return;
      jobRef.cancelled = true;
      this.cancelled++;
      if (this.pending.delete(id)) {
        try {
          this.worker?.postMessage({ type: 'cancel', id });
        } catch {
          // ignore
        }
        jobRef.reject(new Error('Cancelled'));
      }
    };

    return { promise, cancel };
  }

  dispose(): void {
    this.failAll(new Error('TileDecodePool disposed'));
  }

  private handleMessage(msg: TileWorkerResponse | undefined): void {
    if (!msg) return;
    const job = this.pending.get(msg.id);
    if (!job) {
      // Late result for a cancelled job: close transferred bitmap immediately to prevent GPU leaks.
      if (msg.type === 'ok' && msg.bitmap && typeof msg.bitmap.close === 'function') {
        try {
          msg.bitmap.close();
        } catch {
          // ignore
        }
      }
      return;
    }
    this.pending.delete(msg.id);
    if (job.cancelled) {
      if (msg.type === 'ok' && msg.bitmap && typeof msg.bitmap.close === 'function') {
        try {
          msg.bitmap.close();
        } catch {
          // ignore
        }
      }
      return;
    }
    if (msg.type === 'ok') {
      this.completed++;
      job.resolve(msg.bitmap as unknown as CloseableImage);
    } else {
      job.reject(new Error(msg.message));
    }
  }

  private failAll(err: Error): void {
    this.broken = true;
    const w = this.worker;
    this.worker = null;
    if (w) {
      w.onmessage = null;
      w.onerror = null;
      try {
        w.terminate();
      } catch {
        // ignore
      }
    }
    for (const [, job] of this.pending) {
      if (!job.cancelled) job.reject(err);
    }
    this.pending.clear();
  }
}

let sharedPool: TileDecodePool | null | undefined;

/** Returns a lazily created shared module Worker pool when supported by the host WebView. */
export function getSharedTileDecodePool(): TileDecodePool | null {
  if (sharedPool !== undefined) {
    if (sharedPool && !sharedPool.available) sharedPool = null;
    return sharedPool;
  }
  if (typeof Worker !== 'function' || typeof createImageBitmap !== 'function') {
    sharedPool = null;
    return null;
  }
  try {
    const worker = new Worker(new URL('./tileDecodeWorker.ts', import.meta.url), {
      type: 'module',
    }) as unknown as TileWorkerLike;
    sharedPool = new TileDecodePool(worker);
    return sharedPool;
  } catch {
    sharedPool = null;
    return null;
  }
}

/** Resets the shared pool (for unit tests). */
export function resetSharedTileDecodePool(): void {
  sharedPool?.dispose();
  sharedPool = undefined;
}
