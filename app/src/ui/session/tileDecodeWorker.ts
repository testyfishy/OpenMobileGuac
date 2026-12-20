/**
 * Dedicated Web Worker for off-main-thread VNC tile Base64 decoding and `createImageBitmap`
 * decompression (v2.1 Opt-7).
 *
 * Moves both Base64-to-Uint8Array conversion (using native SIMD `Uint8Array.fromBase64` when
 * available on iOS 18.2+/WKWebView & modern Chromium, else C++-backed `atob`) AND JPEG/PNG/WebP
 * image decoding completely off the UI thread, transferring the decoded `ImageBitmap` back with
 * zero-copy ownership transfer.
 */

export type TileWorkerRequest =
  | {
      readonly type: 'decode';
      readonly id: number;
      readonly mimetype: string;
      readonly chunks: readonly string[];
    }
  | {
      readonly type: 'decodeBytes';
      readonly id: number;
      readonly mimetype: string;
      readonly bytes: ArrayBuffer;
    }
  | {
      readonly type: 'cancel';
      readonly id: number;
    };

export type TileWorkerResponse =
  | {
      readonly type: 'ok';
      readonly id: number;
      readonly bitmap: ImageBitmap;
    }
  | {
      readonly type: 'error';
      readonly id: number;
      readonly message: string;
    };

const nativeFromBase64: ((input: string) => Uint8Array<ArrayBuffer>) | null =
  typeof (Uint8Array as unknown as { fromBase64?: unknown }).fromBase64 === 'function'
    ? (s: string) =>
        (
          Uint8Array as unknown as { fromBase64: (input: string) => Uint8Array<ArrayBuffer> }
        ).fromBase64(s)
    : null;

function decodeBase64InWorker(data: string): Uint8Array<ArrayBuffer> {
  if (data.length === 0) return new Uint8Array(0);
  if (nativeFromBase64 !== null) return nativeFromBase64(data);
  const bin = atob(data);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

interface WorkerGlobalLike {
  onmessage: ((ev: MessageEvent<TileWorkerRequest>) => void) | null;
  postMessage(message: TileWorkerResponse, transfer?: Transferable[]): void;
}

const cancelledIds = new Set<number>();

function initTileWorker(scope: WorkerGlobalLike): void {
  scope.onmessage = (ev: MessageEvent<TileWorkerRequest>) => {
    const msg = ev.data;
    if (!msg) return;

    if (msg.type === 'cancel') {
      cancelledIds.add(msg.id);
      if (cancelledIds.size > 512) {
        // Bound set size in case cancel arrived after completion.
        const oldest = cancelledIds.values().next().value;
        if (typeof oldest === 'number') cancelledIds.delete(oldest);
      }
      return;
    }

    const { id, mimetype } = msg;
    if (cancelledIds.delete(id)) return;

    void (async () => {
      try {
        let blob: Blob;
        if (msg.type === 'decodeBytes') {
          blob = new Blob([msg.bytes], { type: mimetype });
        } else {
          const parts: Uint8Array<ArrayBuffer>[] = [];
          for (let i = 0; i < msg.chunks.length; i++) {
            const b64 = msg.chunks[i];
            if (b64 && b64.length > 0) parts.push(decodeBase64InWorker(b64));
          }
          if (cancelledIds.delete(id)) return;
          blob = new Blob(parts, { type: mimetype });
        }
        const bitmap = await createImageBitmap(blob);
        if (cancelledIds.delete(id)) {
          bitmap.close();
          return;
        }
        scope.postMessage({ type: 'ok', id, bitmap }, [bitmap]);
      } catch (err) {
        cancelledIds.delete(id);
        scope.postMessage({
          type: 'error',
          id,
          message: err instanceof Error ? err.message : String(err),
        });
      }
    })();
  };
}

// Auto-initialize only when executing inside an actual DedicatedWorkerGlobalScope.
const g = globalThis as unknown as {
  self?: WorkerGlobalLike;
  document?: unknown;
};
if (typeof g.document === 'undefined' && g.self && typeof g.self.postMessage === 'function') {
  initTileWorker(g.self);
}
