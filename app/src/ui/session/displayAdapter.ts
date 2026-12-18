/**
 * SafeDisplayAdapter: resource-safe wrapper around a live `Guacamole.Display` instance.
 *
 * Never mutates upstream files in `app/src/vendor/guacamole-common-js/`. Instead, installs
 * method wrappers on the live `Display` instance to guarantee:
 * 1. `VideoFrame.close()`, `ImageDecoder.close()`, and `ImageBitmap.close()` ALWAYS execute
 *    in `finally` (including on draw errors or mid-decode cancellation/disconnect).
 * 2. Every async decode (`ImageDecoder.decode()`, `createImageBitmap()`) attaches `.catch()`
 *    so corrupt/truncated/aborted PNG/JPEG/WebP blobs NEVER deadlock `frames[]` or produce
 *    unhandled promise rejections.
 * 3. Exact protocol-ordered frame execution with real-time localized damage rect reporting
 *    for `DamageTracker` (`img`, `rect`, `copy`, `put`, `transfer`).
 * 4. Optional `sync` presentation hook (`onSyncReady`) so `SyncGovernor` can gate/pace ACKs.
 * 5. Fast-path canvas snapshot (`captureDisplayCanvas`) that reads `default_layer.getCanvas()`
 *    directly when no child layers exist, skipping full-resolution `display.flatten()`.
 */

import type { DamageRect } from '../../session/precision/DamageTracker.ts';
import { base64ToBytes } from '../../session/transfer/savedFiles.ts';

export interface CloseableImage {
  readonly width?: number;
  readonly height?: number;
  readonly displayWidth?: number;
  readonly displayHeight?: number;
  readonly codedWidth?: number;
  readonly codedHeight?: number;
  close?: () => void;
}

export interface StreamLike {
  onblob: ((data: string) => void) | null;
  onend: (() => void) | null;
  sendAck?: (message: string, code: number) => void;
}

export interface LayerLike {
  width: number;
  height: number;
  x?: number;
  y?: number;
  children?: Record<string, unknown>;
  getCanvas?: () => HTMLCanvasElement;
  drawImage?: (x: number, y: number, image: unknown) => void;
}

export interface DisplayLike {
  getDefaultLayer(): LayerLike;
  getWidth(): number;
  getHeight(): number;
  flatten(): HTMLCanvasElement;
  drawStream(layer: LayerLike, x: number, y: number, stream: StreamLike, mimetype: string): void;
  drawBlob(layer: LayerLike, x: number, y: number, blob: Blob): void;
  draw(layer: LayerLike, x: number, y: number, url: string): void;
  drawImage(layer: LayerLike, x: number, y: number, image: unknown): void;
  flush(callback?: () => void, timestamp?: number, logicalFrames?: number): void;
  cancel(): void;
  [key: string]: unknown;
}

export interface ImageDecoderLike {
  decode(options?: { completeFramesOnly?: boolean }): Promise<{ image: CloseableImage }>;
  close(): void;
}

export type ImageDecoderCtor = new (init: {
  type: string;
  data: ReadableStream<Uint8Array> | BufferSource;
}) => ImageDecoderLike;

export interface SafeDisplayAdapterOptions {
  /** Called once per flushed frame with all collected visible-layer damage rects. */
  readonly onFrameFlushed?: (timestamp: number, rects: readonly DamageRect[]) => void;
  /**
   * Optional hook replacing immediate `sync` ACK invocation. When provided, receives the
   * original `Client.js` `displaySyncComplete` callback and the remote `timestamp`.
   */
  readonly onSyncReady?: (sendAck: () => void, timestamp: number, logicalFrames: number) => void;
  /** Injectable decoder overrides for deterministic unit & chaos testing. */
  readonly imageDecoderCtor?: ImageDecoderCtor | null;
  readonly createImageBitmapFn?: ((blob: Blob) => Promise<CloseableImage>) | null;
  /** Optional diagnostic counter hook for tests/telemetry. */
  readonly onDecodeError?: (mimetype: string, error: unknown) => void;
  /**
   * Speculative early-`sync` pipelining: once all image stream bytes for a frame have arrived
   * on the wire and at most 1 frame is queued (`pendingFrameCount <= 1`), invoke `onSyncReady`
   * immediately in parallel with GPU bitmap decode so `guacd` starts encoding frame N+1 without
   * waiting for decode completion. Automatically pauses if >= 2 frames back up. Default false.
   */
  readonly earlySyncPipeline?: boolean;
  /** Optional runtime guard to pause early-`sync` pipelining (e.g. while remote audio plays). */
  readonly shouldEarlyAck?: () => boolean;
}

interface PendingDecode {
  settled: boolean;
  wireComplete: boolean;
  cancelled: boolean;
  image: CloseableImage | null;
  closeImage(): void;
  cancel?: () => void;
}

interface QueuedFrame {
  ops: (() => void)[];
  decodes: PendingDecode[];
  damage: DamageRect[];
  callback: (() => void) | undefined;
  timestamp: number;
  logicalFrames: number;
  cancelled: boolean;
  acked: boolean;
}

const QUEUED_DISPLAY_OPS = [
  'arc',
  'clip',
  'close',
  'copy',
  'curveTo',
  'dispose',
  'distort',
  'fillColor',
  'fillLayer',
  'lineTo',
  'move',
  'moveTo',
  'pop',
  'push',
  'put',
  'rect',
  'reset',
  'resize',
  'setChannelMask',
  'setCursor',
  'setMiterLimit',
  'setTransform',
  'shade',
  'strokeColor',
  'strokeLayer',
  'transfer',
  'transform',
] as const;

function safeCloseResource(resource: { close?: () => void } | null | undefined): void {
  if (!resource || typeof resource.close !== 'function') return;
  try {
    resource.close();
  } catch {
    // Closing an already-closed or broken VideoFrame/ImageDecoder/ImageBitmap must never throw.
  }
}

function imageDimensions(img: CloseableImage): { w: number; h: number } {
  const w = img.displayWidth ?? img.codedWidth ?? img.width ?? 0;
  const h = img.displayHeight ?? img.codedHeight ?? img.height ?? 0;
  return { w: Number.isFinite(w) ? w : 0, h: Number.isFinite(h) ? h : 0 };
}

function layerOffset(layer: LayerLike): { x: number; y: number } {
  return {
    x: typeof layer.x === 'number' && Number.isFinite(layer.x) ? layer.x : 0,
    y: typeof layer.y === 'number' && Number.isFinite(layer.y) ? layer.y : 0,
  };
}

function isVisibleLayer(display: DisplayLike, layer: LayerLike): boolean {
  const def = display.getDefaultLayer();
  return layer === def || typeof layer.x === 'number';
}

/**
 * Returns the display's pixel canvas without allocating a full-screen `flatten()` copy when
 * no visible child layers exist. `disposable` is `true` only when `flatten()` allocated a new
 * temporary canvas that the caller should release (`width = 0; height = 0`) after use.
 */
export function captureDisplayCanvas(display: DisplayLike): {
  readonly canvas: HTMLCanvasElement;
  readonly disposable: boolean;
} | null {
  if (display.getWidth() <= 0 || display.getHeight() <= 0) return null;
  const def = display.getDefaultLayer();
  const hasChildren = def.children !== undefined && Object.keys(def.children).length > 0;
  if (!hasChildren && typeof def.getCanvas === 'function') {
    const canvas = def.getCanvas();
    if (canvas.width > 0 && canvas.height > 0) {
      return { canvas, disposable: false };
    }
  }
  const flat = display.flatten();
  if (flat.width <= 0 || flat.height <= 0) return null;
  return { canvas: flat, disposable: true };
}

export class SafeDisplayAdapter {
  private readonly display: DisplayLike;
  private readonly opts: SafeDisplayAdapterOptions;
  private readonly origDrawImage: DisplayLike['drawImage'];
  private readonly origDraw: DisplayLike['draw'];
  private readonly origFlush: DisplayLike['flush'];
  private readonly origCancel: DisplayLike['cancel'];
  private readonly origOps = new Map<string, (...args: unknown[]) => unknown>();

  private openOps: (() => void)[] = [];
  private openDecodes: PendingDecode[] = [];
  private openDamage: DamageRect[] = [];
  private frames: QueuedFrame[] = [];
  private disposed = false;

  /** Metrics exposed for diagnostics & chaos testing. */
  decodeErrors = 0;
  decodedFrames = 0;
  closedResources = 0;

  constructor(display: DisplayLike, options: SafeDisplayAdapterOptions = {}) {
    this.display = display;
    this.opts = options;
    this.origDrawImage = display.drawImage.bind(display);
    this.origDraw = display.draw.bind(display);
    this.origFlush = display.flush.bind(display);
    this.origCancel = display.cancel.bind(display);
    this.install();
  }

  /** Number of frames currently queued awaiting async image decode completion. */
  get pendingFrameCount(): number {
    return this.frames.length;
  }

  /** Cancel all pending frames and release any buffered resources cleanly. */
  dispose(): void {
    this.disposed = true;
    this.cancelPending();
  }

  private install(): void {
    const d = this.display;

    for (const name of QUEUED_DISPLAY_OPS) {
      const fn = d[name];
      if (typeof fn !== 'function') continue;
      const bound = (fn as (...args: unknown[]) => unknown).bind(d);
      this.origOps.set(name, bound);
      d[name] = (...args: unknown[]) => {
        if (this.disposed) return;
        this.recordOpDamage(name, args);
        this.openOps.push(() => {
          bound(...args);
        });
      };
    }

    d.drawImage = (layer: LayerLike, x: number, y: number, image: unknown) => {
      if (this.disposed) return;
      if (isVisibleLayer(d, layer) && image && typeof image === 'object') {
        const { w, h } = imageDimensions(image as CloseableImage);
        if (w > 0 && h > 0) {
          const off = layerOffset(layer);
          this.openDamage.push({ x: x + off.x, y: y + off.y, w, h });
        }
      }
      this.openOps.push(() => {
        this.origDrawImage(layer, x, y, image);
      });
    };

    d.draw = (layer: LayerLike, x: number, y: number, url: string) => {
      if (this.disposed) return;
      const slot = this.createPendingSlot();
      const targetDamage = this.openDamage;
      this.openOps.push(() => {
        if (slot.image) {
          this.origDrawImage(layer, x, y, slot.image);
        }
      });
      if (typeof Image === 'function') {
        const img = new Image();
        slot.cancel = () => {
          img.onload = null;
          img.onerror = null;
        };
        const finish = (ok: boolean) => {
          img.onload = null;
          img.onerror = null;
          if (ok && !slot.cancelled && img.width > 0 && img.height > 0) {
            slot.image = img as unknown as CloseableImage;
            this.decodedFrames++;
            if (isVisibleLayer(d, layer)) {
              const off = layerOffset(layer);
              targetDamage.push({ x: x + off.x, y: y + off.y, w: img.width, h: img.height });
            }
          } else if (!ok && !slot.cancelled) {
            this.decodeErrors++;
            this.opts.onDecodeError?.('data-uri', new Error('Image load failed'));
          }
          slot.settled = true;
          this.tryFlush();
        };
        img.onload = () => finish(true);
        img.onerror = () => finish(false);
        img.src = url;
      } else {
        this.openOps.push(() => this.origDraw(layer, x, y, url));
        slot.settled = true;
      }
    };

    d.drawBlob = (layer: LayerLike, x: number, y: number, blob: Blob) => {
      if (this.disposed) return;
      this.decodeBlobIntoLayer(layer, x, y, blob, blob.type || 'application/octet-stream');
    };

    d.drawStream = (
      layer: LayerLike,
      x: number,
      y: number,
      stream: StreamLike,
      mimetype: string,
    ) => {
      if (this.disposed) return;
      this.decodeStreamIntoLayer(layer, x, y, stream, mimetype);
    };

    d.flush = (callback?: () => void, timestamp?: number, logicalFrames?: number) => {
      if (this.disposed) return;
      const frame: QueuedFrame = {
        ops: this.openOps,
        decodes: this.openDecodes,
        damage: this.openDamage,
        callback,
        timestamp: timestamp ?? Date.now(),
        logicalFrames: logicalFrames ?? 0,
        cancelled: false,
        acked: false,
      };
      this.openOps = [];
      this.openDecodes = [];
      this.openDamage = [];
      this.frames.push(frame);
      this.tryFlush();
      this.tryEarlyAck();
    };

    d.cancel = () => {
      this.cancelPending();
      this.origCancel();
    };
  }

  private createPendingSlot(wireComplete = true): PendingDecode {
    const slot: PendingDecode = {
      settled: false,
      wireComplete,
      cancelled: false,
      image: null,
      closeImage: () => {
        const img = slot.image;
        slot.image = null;
        if (img && typeof img.close === 'function') {
          safeCloseResource(img);
          this.closedResources++;
        }
      },
    };
    this.openDecodes.push(slot);
    return slot;
  }

  private getImageDecoderCtor(): ImageDecoderCtor | null {
    if (this.opts.imageDecoderCtor !== undefined) return this.opts.imageDecoderCtor;
    const g = globalThis as unknown as { ImageDecoder?: ImageDecoderCtor };
    return typeof g.ImageDecoder === 'function' ? g.ImageDecoder : null;
  }

  private getCreateImageBitmap(): ((blob: Blob) => Promise<CloseableImage>) | null {
    if (this.opts.createImageBitmapFn !== undefined) return this.opts.createImageBitmapFn;
    const g = globalThis as unknown as {
      createImageBitmap?: (blob: Blob) => Promise<CloseableImage>;
    };
    return typeof g.createImageBitmap === 'function' ? g.createImageBitmap.bind(g) : null;
  }

  private decodeStreamIntoLayer(
    layer: LayerLike,
    x: number,
    y: number,
    stream: StreamLike,
    mimetype: string,
  ): void {
    const DecoderCtor = this.getImageDecoderCtor();
    const createBitmap = this.getCreateImageBitmap();

    if (DecoderCtor && typeof ReadableStream === 'function') {
      const slot = this.createPendingSlot(false);
      const targetDamage = this.openDamage;
      this.openOps.push(() => {
        if (slot.image) {
          this.origDrawImage(layer, x, y, slot.image);
        }
      });

      let streamController: ReadableStreamDefaultController<Uint8Array> | null = null;
      let streamClosed = false;
      const closeStreamOnce = (err?: unknown) => {
        if (streamClosed) return;
        streamClosed = true;
        stream.onblob = null;
        stream.onend = null;
        const ctrl = streamController;
        streamController = null;
        if (!ctrl) return;
        try {
          if (err !== undefined) ctrl.error(err);
          else ctrl.close();
        } catch {
          // ignore already closed/errored stream
        }
      };

      const readable = new ReadableStream<Uint8Array>({
        start: (controller) => {
          streamController = controller;
          stream.onblob = (b64) => {
            if (streamClosed || slot.cancelled || this.disposed) return;
            try {
              const bytes = base64ToBytes(b64);
              if (bytes.byteLength > 0) controller.enqueue(bytes);
            } catch (err) {
              closeStreamOnce(err);
            }
          };
          stream.onend = () => {
            slot.wireComplete = true;
            closeStreamOnce();
            this.tryEarlyAck();
          };
        },
        cancel: () => {
          streamClosed = true;
          streamController = null;
          stream.onblob = null;
          stream.onend = null;
        },
      });

      let activeDecoder: ImageDecoderLike;
      try {
        activeDecoder = new DecoderCtor({ type: mimetype, data: readable });
      } catch (err) {
        closeStreamOnce();
        this.decodeErrors++;
        this.opts.onDecodeError?.(mimetype, err);
        slot.settled = true;
        this.tryFlush();
        return;
      }

      let decoderClosed = false;
      const closeDecoderOnce = () => {
        if (decoderClosed) return;
        decoderClosed = true;
        safeCloseResource(activeDecoder);
        this.closedResources++;
      };

      slot.cancel = () => {
        closeStreamOnce();
        closeDecoderOnce();
      };

      void activeDecoder
        .decode({ completeFramesOnly: true })
        .then((result) => {
          const img = result.image;
          if (slot.cancelled || this.disposed) {
            safeCloseResource(img);
            this.closedResources++;
            return;
          }
          slot.image = img;
          this.decodedFrames++;
          if (isVisibleLayer(this.display, layer)) {
            const { w, h } = imageDimensions(img);
            if (w > 0 && h > 0) {
              const off = layerOffset(layer);
              targetDamage.push({ x: x + off.x, y: y + off.y, w, h });
            }
          }
        })
        .catch((err) => {
          if (!slot.cancelled) {
            this.decodeErrors++;
            this.opts.onDecodeError?.(mimetype, err);
          }
        })
        .finally(() => {
          closeStreamOnce();
          closeDecoderOnce();
          slot.settled = true;
          this.tryFlush();
        });
      return;
    }

    // Fallback when ImageDecoder is absent (iOS WKWebView / Node tests):
    // collect chunks cleanly and decode via createImageBitmap (or data-URI Image).
    const slot = this.createPendingSlot(false);
    const targetDamage = this.openDamage;
    this.openOps.push(() => {
      if (slot.image) {
        this.origDrawImage(layer, x, y, slot.image);
      }
    });

    // Offscreen buffer PNGs (Guacamole cursor/icon sprites on negative layer indices) decode
    // via HTMLImageElement to avoid iOS WebKit's `createImageBitmap` + `copy`-composite alpha
    // matte bug (which turns transparent indexed/RGBA PNG backgrounds into opaque black boxes).
    // Visible display tiles keep the zero-copy `createImageBitmap` fast path.
    const useImageElement =
      !isVisibleLayer(this.display, layer) &&
      mimetype === 'image/png' &&
      typeof Image === 'function' &&
      !this.opts.createImageBitmapFn;

    if (createBitmap && typeof Blob === 'function' && !useImageElement) {
      const chunks: Uint8Array<ArrayBuffer>[] = [];
      let badChunk = false;
      slot.cancel = () => {
        stream.onblob = null;
        stream.onend = null;
        chunks.length = 0;
      };
      stream.onblob = (b64) => {
        if (badChunk || slot.cancelled) return;
        try {
          // `base64ToBytes` already allocates a fresh Uint8Array backed by an ArrayBuffer;
          // avoid a redundant copy per VNC/RDP image tile chunk on iOS WKWebView.
          const decoded = base64ToBytes(b64) as Uint8Array<ArrayBuffer>;
          chunks.push(decoded);
        } catch (err) {
          badChunk = true;
          this.decodeErrors++;
          this.opts.onDecodeError?.(mimetype, err);
        }
      };
      stream.onend = () => {
        stream.onblob = null;
        stream.onend = null;
        slot.wireComplete = true;
        if (badChunk || slot.cancelled || this.disposed) {
          slot.settled = true;
          this.tryFlush();
          return;
        }
        const blob = new Blob(chunks, { type: mimetype });
        chunks.length = 0;
        slot.cancel = undefined;
        this.runBitmapDecode(slot, layer, x, y, blob, mimetype, targetDamage, createBitmap);
        this.tryEarlyAck();
      };
      return;
    }

    // Data-URI fallback (e.g. older WebViews without createImageBitmap).
    const parts: string[] = [];
    slot.cancel = () => {
      stream.onblob = null;
      stream.onend = null;
      parts.length = 0;
    };
    stream.onblob = (b64) => {
      if (!slot.cancelled) parts.push(b64);
    };
    stream.onend = () => {
      stream.onblob = null;
      stream.onend = null;
      slot.wireComplete = true;
      if (slot.cancelled || this.disposed || typeof Image !== 'function') {
        slot.settled = true;
        this.tryFlush();
        return;
      }
      const img = new Image();
      slot.cancel = () => {
        img.onload = null;
        img.onerror = null;
      };
      const finish = (ok: boolean) => {
        img.onload = null;
        img.onerror = null;
        if (ok && !slot.cancelled && img.width > 0 && img.height > 0) {
          slot.image = img as unknown as CloseableImage;
          this.decodedFrames++;
          if (isVisibleLayer(this.display, layer)) {
            const off = layerOffset(layer);
            targetDamage.push({ x: x + off.x, y: y + off.y, w: img.width, h: img.height });
          }
        } else if (!ok && !slot.cancelled) {
          this.decodeErrors++;
          this.opts.onDecodeError?.(mimetype, new Error('Data-URI image decode failed'));
        }
        slot.settled = true;
        this.tryFlush();
      };
      img.onload = () => finish(true);
      img.onerror = () => finish(false);
      img.src = `data:${mimetype};base64,${parts.join('')}`;
      this.tryEarlyAck();
    };
  }

  private decodeBlobIntoLayer(
    layer: LayerLike,
    x: number,
    y: number,
    blob: Blob,
    mimetype: string,
  ): void {
    const createBitmap = this.getCreateImageBitmap();
    const slot = this.createPendingSlot();
    const targetDamage = this.openDamage;
    this.openOps.push(() => {
      if (slot.image) {
        this.origDrawImage(layer, x, y, slot.image);
      }
    });

    if (createBitmap) {
      this.runBitmapDecode(slot, layer, x, y, blob, mimetype, targetDamage, createBitmap);
      return;
    }

    if (
      typeof URL !== 'undefined' &&
      typeof URL.createObjectURL === 'function' &&
      typeof Image === 'function'
    ) {
      const url = URL.createObjectURL(blob);
      let revoked = false;
      const revokeOnce = () => {
        if (revoked) return;
        revoked = true;
        URL.revokeObjectURL(url);
      };
      const img = new Image();
      slot.cancel = () => {
        img.onload = null;
        img.onerror = null;
        revokeOnce();
      };
      const finish = (ok: boolean) => {
        img.onload = null;
        img.onerror = null;
        revokeOnce();
        if (ok && !slot.cancelled && img.width > 0 && img.height > 0) {
          slot.image = img as unknown as CloseableImage;
          this.decodedFrames++;
          if (isVisibleLayer(this.display, layer)) {
            const off = layerOffset(layer);
            targetDamage.push({ x: x + off.x, y: y + off.y, w: img.width, h: img.height });
          }
        } else if (!ok && !slot.cancelled) {
          this.decodeErrors++;
          this.opts.onDecodeError?.(mimetype, new Error('Blob image decode failed'));
        }
        slot.settled = true;
        this.tryFlush();
      };
      img.onload = () => finish(true);
      img.onerror = () => finish(false);
      img.src = url;
      return;
    }

    slot.settled = true;
    this.tryFlush();
  }

  private runBitmapDecode(
    slot: PendingDecode,
    layer: LayerLike,
    x: number,
    y: number,
    blob: Blob,
    mimetype: string,
    targetDamage: DamageRect[],
    createBitmap: (blob: Blob) => Promise<CloseableImage>,
  ): void {
    let promise: Promise<CloseableImage>;
    try {
      promise = createBitmap(blob);
    } catch (err) {
      this.decodeErrors++;
      this.opts.onDecodeError?.(mimetype, err);
      slot.settled = true;
      this.tryFlush();
      return;
    }

    void promise
      .then((bitmap) => {
        if (slot.cancelled || this.disposed) {
          safeCloseResource(bitmap);
          this.closedResources++;
          return;
        }
        slot.image = bitmap;
        this.decodedFrames++;
        if (isVisibleLayer(this.display, layer)) {
          const { w, h } = imageDimensions(bitmap);
          if (w > 0 && h > 0) {
            const off = layerOffset(layer);
            targetDamage.push({ x: x + off.x, y: y + off.y, w, h });
          }
        }
      })
      .catch((err) => {
        this.decodeErrors++;
        this.opts.onDecodeError?.(mimetype, err);
      })
      .finally(() => {
        slot.settled = true;
        this.tryFlush();
      });
  }

  private recordOpDamage(name: string, args: readonly unknown[]): void {
    const d = this.display;
    if (name === 'rect') {
      const layer = args[0] as LayerLike | undefined;
      const x = Number(args[1]);
      const y = Number(args[2]);
      const w = Number(args[3]);
      const h = Number(args[4]);
      if (layer && isVisibleLayer(d, layer) && w > 0 && h > 0) {
        const off = layerOffset(layer);
        this.openDamage.push({ x: x + off.x, y: y + off.y, w, h });
      }
      return;
    }
    if (name === 'copy' || name === 'put' || name === 'transfer') {
      // (srcL, srcX, srcY, srcW, srcH, dstL, dstX, dstY, ...)
      const w = Number(args[3]);
      const h = Number(args[4]);
      const dstL = args[5] as LayerLike | undefined;
      const dstX = Number(args[6]);
      const dstY = Number(args[7]);
      if (dstL && isVisibleLayer(d, dstL) && w > 0 && h > 0) {
        const off = layerOffset(dstL);
        this.openDamage.push({ x: dstX + off.x, y: dstY + off.y, w, h });
      }
    }
  }

  /**
   * Speculative early-`sync` pipelining: when `earlySyncPipeline` is enabled, `shouldEarlyAck`
   * allows it (e.g., no active audio stream), and at most 1 frame is in flight, emit the `sync`
   * ACK as soon as all tile bytes for a frame have finished arriving on the wire, overlapping
   * `guacd`'s next frame encode with local GPU decode. Never double-ACKs (`frame.acked`).
   */
  private tryEarlyAck(): void {
    if (!this.opts.earlySyncPipeline || this.disposed || this.frames.length === 0) return;
    if (this.opts.shouldEarlyAck && !this.opts.shouldEarlyAck()) return;
    if (this.frames.length > 1) return;
    for (const frame of this.frames) {
      if (frame.cancelled) continue;
      if (frame.acked) continue;
      if (!frame.callback) {
        frame.acked = true;
        continue;
      }
      let allArrived = true;
      for (const dec of frame.decodes) {
        if (!dec.wireComplete && !dec.settled) {
          allArrived = false;
          break;
        }
      }
      if (!allArrived) break;
      frame.acked = true;
      const cb = frame.callback;
      if (this.opts.onSyncReady) {
        this.opts.onSyncReady(cb, frame.timestamp, frame.logicalFrames);
      } else {
        cb();
      }
    }
  }

  private tryFlush(): void {
    if (this.disposed) return;

    while (this.frames.length > 0) {
      const head = this.frames[0];
      if (!head) break;
      if (head.cancelled) {
        this.frames.shift();
        continue;
      }
      let ready = true;
      for (const dec of head.decodes) {
        if (!dec.settled) {
          ready = false;
          break;
        }
      }
      if (!ready) break;

      this.frames.shift();

      const flushCb = head.callback;
      const ts = head.timestamp;
      const lf = head.logicalFrames;
      const damage = head.damage;

      // Keep decoded VideoFrame/ImageBitmap resources open until `origFlush` executes the
      // queued `layer.drawImage(...)` tasks, then guarantee `.close()` in `finally` even on throw.
      let flushDelivered = false;
      const deliverFlush = () => {
        if (flushDelivered) return;
        flushDelivered = true;
        this.opts.onFrameFlushed?.(ts, damage);
        if (flushCb && !head.acked) {
          head.acked = true;
          if (this.opts.onSyncReady) {
            this.opts.onSyncReady(flushCb, ts, lf);
          } else {
            flushCb();
          }
        }
      };

      try {
        for (const op of head.ops) op();
        this.origFlush(deliverFlush, ts, lf);
      } catch (err) {
        this.decodeErrors++;
        this.opts.onDecodeError?.('draw', err);
        deliverFlush();
      } finally {
        for (const dec of head.decodes) dec.closeImage();
      }
    }
    if (this.frames.length > 0) this.tryEarlyAck();
  }

  private cancelPending(): void {
    for (const dec of this.openDecodes) {
      dec.cancelled = true;
      dec.cancel?.();
      dec.closeImage();
    }
    this.openOps = [];
    this.openDecodes = [];
    this.openDamage = [];

    for (const frame of this.frames) {
      frame.cancelled = true;
      for (const dec of frame.decodes) {
        dec.cancelled = true;
        dec.cancel?.();
        dec.closeImage();
      }
    }
    this.frames = [];
  }
}
