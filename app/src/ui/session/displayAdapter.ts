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

import { getV2Flags } from '../../core/v2Flags.ts';
import type { DamageRect } from '../../session/precision/DamageTracker.ts';
import { base64ToBytes } from '../../session/transfer/savedFiles.ts';
import { getSharedTileDecodePool, type TileDecodePool } from './TileDecodePool.ts';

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
  getElement?: () => HTMLElement;
  drawImage?: (x: number, y: number, image: unknown) => void;
  setChannelMask?: (mask: number) => void;
  copy?: (
    srcLayer: LayerLike,
    srcx: number,
    srcy: number,
    srcw: number,
    srch: number,
    x: number,
    y: number,
  ) => void;
  rect?: (x: number, y: number, w: number, h: number) => void;
  fillColor?: (r: number, g: number, b: number, a: number) => void;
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
  /**
   * Opt-3 override: direct settled layer flush, per-layer `channelMask` deduplication, and
   * BufferSource `ImageDecoder` bypass (skipping per-tile `ReadableStream` allocation).
   * Defaults to `getV2Flags().directLayerFlush`.
   */
  readonly directLayerFlush?: boolean;
  /**
   * Opt-7 (v2.1) override: off-main-thread Web Worker Base64 + `createImageBitmap` pool.
   * Pass `null` to disable or inject a custom `TileDecodePool` for deterministic tests.
   */
  readonly tileDecodePool?: TileDecodePool | null;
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
  directOps: DirectOp[] | null;
  decodes: PendingDecode[];
  damage: DamageRect[];
  callback: (() => void) | undefined;
  timestamp: number;
  logicalFrames: number;
  cancelled: boolean;
  acked: boolean;
}

type DirectOp =
  | {
      readonly kind: 'drawSlot';
      readonly layer: LayerLike;
      readonly x: number;
      readonly y: number;
      readonly slot: PendingDecode;
    }
  | {
      readonly kind: 'drawImg';
      readonly layer: LayerLike;
      readonly x: number;
      readonly y: number;
      readonly image: unknown;
    }
  | { readonly kind: 'mask'; readonly layer: LayerLike; readonly mask: number }
  | {
      readonly kind: 'copy';
      readonly src: LayerLike;
      readonly sx: number;
      readonly sy: number;
      readonly sw: number;
      readonly sh: number;
      readonly dst: LayerLike;
      readonly dx: number;
      readonly dy: number;
    }
  | {
      readonly kind: 'rect';
      readonly layer: LayerLike;
      readonly x: number;
      readonly y: number;
      readonly w: number;
      readonly h: number;
    }
  | {
      readonly kind: 'fillColor';
      readonly layer: LayerLike;
      readonly r: number;
      readonly g: number;
      readonly b: number;
      readonly a: number;
    }
  | {
      readonly kind: 'blitRgba';
      readonly layer: LayerLike;
      readonly x: number;
      readonly y: number;
      readonly w: number;
      readonly h: number;
      readonly rgba: Uint8ClampedArray<ArrayBuffer>;
    }
  | {
      readonly kind: 'fillRgb';
      readonly layer: LayerLike;
      readonly x: number;
      readonly y: number;
      readonly w: number;
      readonly h: number;
      readonly r: number;
      readonly g: number;
      readonly b: number;
    };

const MASK_INVALIDATING_OPS = new Set(['push', 'pop', 'reset', 'resize', 'dispose']);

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
  // Opt-10: when a worker owns an OffscreenCanvas overlay on layer 0, reading layer 0's fallback
  // canvas would either return a blank surface or throw InvalidStateError on a transferred canvas.
  const layerEl = typeof def.getElement === 'function' ? def.getElement() : null;
  if (
    layerEl &&
    typeof layerEl.querySelector === 'function' &&
    layerEl.querySelector('canvas[data-omg-offscreen="1"]') !== null
  ) {
    return null;
  }
  const hasChildren = def.children !== undefined && Object.keys(def.children).length > 0;
  if (!hasChildren && typeof def.getCanvas === 'function') {
    const canvas = def.getCanvas();
    if (canvas.width > 0 && canvas.height > 0) {
      return { canvas, disposable: false };
    }
  }
  try {
    const flat = display.flatten();
    if (flat.width <= 0 || flat.height <= 0) return null;
    return { canvas: flat, disposable: true };
  } catch {
    return null;
  }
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
  private openDirectOps: DirectOp[] | null = [];
  private openDecodes: PendingDecode[] = [];
  private openDamage: DamageRect[] = [];
  private frames: QueuedFrame[] = [];
  private channelMaskCache = new WeakMap<LayerLike, number>();
  private disposed = false;

  /** Metrics exposed for diagnostics & chaos testing. */
  decodeErrors = 0;
  decodedFrames = 0;
  closedResources = 0;
  skippedChannelMasks = 0;
  directLayerFlushes = 0;
  directImageDecodes = 0;
  workerTileDecodes = 0;
  zeroCopyBlits = 0;

  private isDirectFlushEnabled(): boolean {
    return this.opts.directLayerFlush ?? getV2Flags().directLayerFlush;
  }

  private taintDirectOps(): void {
    if (this.openDirectOps === null) return;
    // Replay any already-recorded direct ops into `openOps` so ordering stays exact.
    const existing = this.openDirectOps;
    this.openDirectOps = null;
    for (const op of existing) {
      this.openOps.push(() => this.runDirectOpViaDisplay(op));
    }
  }

  private runDirectOpViaDisplay(op: DirectOp): void {
    switch (op.kind) {
      case 'drawSlot':
        if (op.slot.image) this.origDrawImage(op.layer, op.x, op.y, op.slot.image);
        return;
      case 'drawImg':
        this.origDrawImage(op.layer, op.x, op.y, op.image);
        return;
      case 'mask':
        this.origOps.get('setChannelMask')?.(op.layer, op.mask);
        return;
      case 'copy':
        this.origOps.get('copy')?.(op.src, op.sx, op.sy, op.sw, op.sh, op.dst, op.dx, op.dy);
        return;
      case 'rect':
        this.origOps.get('rect')?.(op.layer, op.x, op.y, op.w, op.h);
        return;
      case 'fillColor':
        this.origOps.get('fillColor')?.(op.layer, op.r, op.g, op.b, op.a);
        return;
      case 'blitRgba':
        // Flush any queued Display tasks (e.g. `resize` / `drawImage`) first to preserve exact painter's order.
        this.origFlush();
        this.execBlitRgba(op.layer, op.x, op.y, op.w, op.h, op.rgba);
        return;
      case 'fillRgb':
        this.origFlush();
        this.execFillRgb(op.layer, op.x, op.y, op.w, op.h, op.r, op.g, op.b);
        return;
    }
  }

  private execBlitRgba(
    layer: LayerLike,
    x: number,
    y: number,
    w: number,
    h: number,
    rgba: Uint8ClampedArray<ArrayBuffer>,
  ): void {
    const canvas = layer.getCanvas?.();
    const ctx = canvas?.getContext('2d');
    if (!ctx) return;
    if (typeof ImageData === 'function') {
      ctx.putImageData(new ImageData(rgba, w, h), x, y);
    } else if (typeof ctx.createImageData === 'function') {
      const img = ctx.createImageData(w, h);
      img.data.set(rgba);
      ctx.putImageData(img, x, y);
    }
  }

  private execFillRgb(
    layer: LayerLike,
    x: number,
    y: number,
    w: number,
    h: number,
    r: number,
    g: number,
    b: number,
  ): void {
    const canvas = layer.getCanvas?.();
    const ctx = canvas?.getContext('2d');
    if (!ctx) return;
    ctx.save();
    ctx.globalCompositeOperation = 'source-over';
    ctx.fillStyle = `rgb(${r},${g},${b})`;
    ctx.fillRect(x, y, w, h);
    ctx.restore();
  }

  private runDirectOpOnLayer(op: DirectOp): void {
    switch (op.kind) {
      case 'drawSlot':
        if (op.slot.image) op.layer.drawImage?.(op.x, op.y, op.slot.image);
        return;
      case 'drawImg':
        op.layer.drawImage?.(op.x, op.y, op.image);
        return;
      case 'mask':
        op.layer.setChannelMask?.(op.mask);
        return;
      case 'copy':
        op.dst.copy?.(op.src, op.sx, op.sy, op.sw, op.sh, op.dx, op.dy);
        return;
      case 'rect':
        op.layer.rect?.(op.x, op.y, op.w, op.h);
        return;
      case 'fillColor':
        op.layer.fillColor?.(op.r, op.g, op.b, op.a);
        return;
      case 'blitRgba':
        // Flush any queued Display tasks (e.g. `resize` / `drawImage`) first to preserve exact painter's order.
        this.origFlush();
        this.execBlitRgba(op.layer, op.x, op.y, op.w, op.h, op.rgba);
        return;
      case 'fillRgb':
        this.origFlush();
        this.execFillRgb(op.layer, op.x, op.y, op.w, op.h, op.r, op.g, op.b);
        return;
    }
  }

  private pushDrawSlotOp(layer: LayerLike, x: number, y: number, slot: PendingDecode): void {
    if (
      this.isDirectFlushEnabled() &&
      this.openDirectOps !== null &&
      typeof layer.drawImage === 'function'
    ) {
      this.openDirectOps.push({ kind: 'drawSlot', layer, x, y, slot });
      return;
    }
    this.taintDirectOps();
    this.openOps.push(() => {
      if (slot.image) {
        this.origDrawImage(layer, x, y, slot.image);
      }
    });
  }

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

  /**
   * Opt-10 (v2.4): records damage rectangles painted externally on a worker `OffscreenCanvas`
   * so `onFrameFlushed` receives accurate localized damage for `smartDamageFollow` & `PredictiveEcho`.
   */
  recordExternalDamage(
    rects: readonly {
      readonly x: number;
      readonly y: number;
      readonly width: number;
      readonly height: number;
    }[],
  ): void {
    if (this.disposed || rects.length === 0) return;
    for (let i = 0; i < rects.length; i++) {
      const r = rects[i];
      if (r && r.width > 0 && r.height > 0) {
        this.openDamage.push({ x: r.x, y: r.y, w: r.width, h: r.height });
      }
    }
  }

  /**
   * Zero-copy Direct VNC RGBA blit (v2.2): skips BMP encoding, Base64, and Blob allocation,
   * queuing a direct `putImageData` onto layer 0 in exact frame painter's order.
   */
  enqueueDirectRgba(
    x: number,
    y: number,
    width: number,
    height: number,
    rgba: Uint8ClampedArray<ArrayBuffer>,
  ): void {
    if (this.disposed || width <= 0 || height <= 0) return;
    const layer = this.display.getDefaultLayer();
    this.zeroCopyBlits++;
    this.openDamage.push({ x, y, w: width, h: height });
    if (this.isDirectFlushEnabled() && this.openDirectOps !== null) {
      this.openDirectOps.push({ kind: 'blitRgba', layer, x, y, w: width, h: height, rgba });
    } else {
      this.taintDirectOps();
      this.openOps.push(() => {
        this.origFlush();
        this.execBlitRgba(layer, x, y, width, height, rgba);
      });
    }
  }

  /** Zero-copy Direct VNC solid fill (Tight FillCompression) onto layer 0. */
  enqueueDirectFill(
    x: number,
    y: number,
    width: number,
    height: number,
    r: number,
    g: number,
    b: number,
  ): void {
    if (this.disposed || width <= 0 || height <= 0) return;
    const layer = this.display.getDefaultLayer();
    this.zeroCopyBlits++;
    this.openDamage.push({ x, y, w: width, h: height });
    if (this.isDirectFlushEnabled() && this.openDirectOps !== null) {
      this.openDirectOps.push({ kind: 'fillRgb', layer, x, y, w: width, h: height, r, g, b });
    } else {
      this.taintDirectOps();
      this.openOps.push(() => {
        this.origFlush();
        this.execFillRgb(layer, x, y, width, height, r, g, b);
      });
    }
  }

  /** Zero-copy Direct VNC CopyRect onto layer 0. */
  enqueueDirectCopy(
    srcX: number,
    srcY: number,
    width: number,
    height: number,
    dstX: number,
    dstY: number,
  ): void {
    if (this.disposed || width <= 0 || height <= 0) return;
    const layer = this.display.getDefaultLayer();
    this.zeroCopyBlits++;
    this.openDamage.push({ x: dstX, y: dstY, w: width, h: height });
    if (
      this.isDirectFlushEnabled() &&
      this.openDirectOps !== null &&
      typeof layer.copy === 'function'
    ) {
      this.openDirectOps.push({
        kind: 'copy',
        src: layer,
        sx: srcX,
        sy: srcY,
        sw: width,
        sh: height,
        dst: layer,
        dx: dstX,
        dy: dstY,
      });
    } else {
      this.taintDirectOps();
      this.openOps.push(() => {
        this.origFlush();
        if (typeof layer.copy === 'function') {
          layer.copy(layer, srcX, srcY, width, height, dstX, dstY);
        } else {
          const canvas = layer.getCanvas?.();
          const ctx = canvas?.getContext('2d');
          if (canvas && ctx)
            ctx.drawImage(canvas, srcX, srcY, width, height, dstX, dstY, width, height);
        }
      });
    }
  }

  /**
   * Zero-copy Direct VNC pre-decoded ImageBitmap blit (v2.3 RFB Worker): queues an already
   * decoded `ImageBitmap` from `rfbWorker.ts` in exact painter's order and guarantees
   * `bitmap.close()` in `finally` (or immediately if disposed) so zero GPU textures leak.
   */
  enqueueDirectBitmap(
    x: number,
    y: number,
    width: number,
    height: number,
    bitmap: CloseableImage,
  ): void {
    if (this.disposed || width <= 0 || height <= 0) {
      safeCloseResource(bitmap);
      this.closedResources++;
      return;
    }
    const layer = this.display.getDefaultLayer();
    this.zeroCopyBlits++;
    this.decodedFrames++;
    this.workerTileDecodes++;
    this.openDamage.push({ x, y, w: width, h: height });

    const slot: PendingDecode = {
      settled: true,
      wireComplete: true,
      cancelled: false,
      image: bitmap,
      closeImage: () => {
        if (slot.image) {
          const img = slot.image;
          slot.image = null;
          safeCloseResource(img);
          this.closedResources++;
        }
      },
    };
    this.openDecodes.push(slot);
    this.pushDrawSlotOp(layer, x, y, slot);
  }

  /**
   * Zero-copy Direct VNC TightJPEG decode (v2.2): transfers raw JPEG bytes straight to the
   * off-main-thread Web Worker (or `createImageBitmap` fallback) with zero Base64 overhead.
   */
  enqueueDirectJpeg(
    x: number,
    y: number,
    width: number,
    height: number,
    jpeg: Uint8Array<ArrayBuffer>,
  ): void {
    if (this.disposed || width <= 0 || height <= 0 || jpeg.byteLength === 0) return;
    const layer = this.display.getDefaultLayer();
    this.zeroCopyBlits++;
    this.openDamage.push({ x, y, w: width, h: height });

    const slot: PendingDecode = {
      settled: false,
      wireComplete: true,
      cancelled: false,
      image: null,
      closeImage: () => {
        if (slot.image) {
          const img = slot.image;
          slot.image = null;
          safeCloseResource(img);
          this.closedResources++;
        }
      },
    };
    this.openDecodes.push(slot);
    this.pushDrawSlotOp(layer, x, y, slot);

    const workerPool = this.getTileDecodePool();
    if (workerPool && workerPool.available) {
      const job = workerPool.decodeBytes('image/jpeg', jpeg);
      slot.cancel = job.cancel;
      void job.promise
        .then((bitmap) => {
          if (slot.cancelled || this.disposed) {
            safeCloseResource(bitmap);
            this.closedResources++;
            return;
          }
          slot.image = bitmap;
          this.decodedFrames++;
          this.workerTileDecodes++;
        })
        .catch((err) => {
          if (slot.cancelled || this.disposed) return;
          this.decodeErrors++;
          this.opts.onDecodeError?.('image/jpeg', err);
        })
        .finally(() => {
          slot.settled = true;
          this.tryFlush();
        });
      return;
    }

    const createBitmap = this.getCreateImageBitmap();
    if (createBitmap) {
      const blob = new Blob([jpeg], { type: 'image/jpeg' });
      void createBitmap(blob)
        .then((bitmap) => {
          if (slot.cancelled || this.disposed) {
            safeCloseResource(bitmap);
            this.closedResources++;
            return;
          }
          slot.image = bitmap;
          this.decodedFrames++;
        })
        .catch((err) => {
          if (slot.cancelled || this.disposed) return;
          this.decodeErrors++;
          this.opts.onDecodeError?.('image/jpeg', err);
        })
        .finally(() => {
          slot.settled = true;
          this.tryFlush();
        });
      return;
    }

    // Environment without `createImageBitmap` (e.g., pure Node unit tests)
    slot.settled = true;
    this.tryFlush();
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
        const direct = this.isDirectFlushEnabled();
        if (direct && name === 'setChannelMask') {
          const layer = args[0] as LayerLike | undefined;
          const mask = Number(args[1]);
          if (layer) {
            if (this.channelMaskCache.get(layer) === mask) {
              this.skippedChannelMasks++;
              return;
            }
            this.channelMaskCache.set(layer, mask);
            if (this.openDirectOps !== null && typeof layer.setChannelMask === 'function') {
              this.openDirectOps.push({ kind: 'mask', layer, mask });
              return;
            }
          }
        } else if (MASK_INVALIDATING_OPS.has(name)) {
          const layer = args[0] as LayerLike | undefined;
          if (layer) this.channelMaskCache.delete(layer);
        }

        this.recordOpDamage(name, args);

        if (direct && this.openDirectOps !== null) {
          if (name === 'copy') {
            const dst = args[5] as LayerLike | undefined;
            if (dst && typeof dst.copy === 'function') {
              this.openDirectOps.push({
                kind: 'copy',
                src: args[0] as LayerLike,
                sx: Number(args[1]),
                sy: Number(args[2]),
                sw: Number(args[3]),
                sh: Number(args[4]),
                dst,
                dx: Number(args[6]),
                dy: Number(args[7]),
              });
              return;
            }
          } else if (name === 'rect') {
            const layer = args[0] as LayerLike | undefined;
            if (layer && typeof layer.rect === 'function') {
              this.openDirectOps.push({
                kind: 'rect',
                layer,
                x: Number(args[1]),
                y: Number(args[2]),
                w: Number(args[3]),
                h: Number(args[4]),
              });
              return;
            }
          } else if (name === 'fillColor') {
            const layer = args[0] as LayerLike | undefined;
            if (layer && typeof layer.fillColor === 'function') {
              this.openDirectOps.push({
                kind: 'fillColor',
                layer,
                r: Number(args[1]),
                g: Number(args[2]),
                b: Number(args[3]),
                a: Number(args[4]),
              });
              return;
            }
          }
        }

        this.taintDirectOps();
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
      if (
        this.isDirectFlushEnabled() &&
        this.openDirectOps !== null &&
        typeof layer.drawImage === 'function'
      ) {
        this.openDirectOps.push({ kind: 'drawImg', layer, x, y, image });
        return;
      }
      this.taintDirectOps();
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
        directOps: this.openDirectOps,
        decodes: this.openDecodes,
        damage: this.openDamage,
        callback,
        timestamp: timestamp ?? Date.now(),
        logicalFrames: logicalFrames ?? 0,
        cancelled: false,
        acked: false,
      };
      this.openOps = [];
      this.openDirectOps = [];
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

  private getTileDecodePool(): TileDecodePool | null {
    if (this.opts.tileDecodePool !== undefined) return this.opts.tileDecodePool;
    // Respect explicit unit-test decoder overrides (`imageDecoderCtor` / `createImageBitmapFn`).
    if (this.opts.imageDecoderCtor !== undefined || this.opts.createImageBitmapFn !== undefined) {
      return null;
    }
    if (!getV2Flags().offMainThreadTileDecode) return null;
    const pool = getSharedTileDecodePool();
    return pool && pool.available ? pool : null;
  }

  private decodeStreamIntoLayer(
    layer: LayerLike,
    x: number,
    y: number,
    stream: StreamLike,
    mimetype: string,
  ): void {
    const visible = isVisibleLayer(this.display, layer);
    const workerPool = visible ? this.getTileDecodePool() : null;

    if (workerPool) {
      // Opt-7 (v2.1): offload Base64 decoding + Blob + createImageBitmap completely off the
      // UI thread into a dedicated module Worker, transferring zero-copy ImageBitmaps back.
      const slot = this.createPendingSlot(false);
      const targetDamage = this.openDamage;
      this.pushDrawSlotOp(layer, x, y, slot);

      const b64Chunks: string[] = [];
      slot.cancel = () => {
        stream.onblob = null;
        stream.onend = null;
        b64Chunks.length = 0;
      };
      stream.onblob = (b64) => {
        if (!slot.cancelled && !this.disposed && b64.length > 0) b64Chunks.push(b64);
      };
      stream.onend = () => {
        stream.onblob = null;
        stream.onend = null;
        slot.wireComplete = true;
        if (slot.cancelled || this.disposed || b64Chunks.length === 0) {
          b64Chunks.length = 0;
          slot.settled = true;
          this.tryFlush();
          return;
        }
        const payload = b64Chunks.slice();
        b64Chunks.length = 0;
        const job = workerPool.decode(mimetype, payload);
        slot.cancel = job.cancel;
        this.workerTileDecodes++;
        this.tryEarlyAck();

        void job.promise
          .then((bitmap) => {
            if (slot.cancelled || this.disposed) {
              safeCloseResource(bitmap);
              this.closedResources++;
              return;
            }
            slot.image = bitmap;
            this.decodedFrames++;
            const { w, h } = imageDimensions(bitmap);
            if (w > 0 && h > 0) {
              const off = layerOffset(layer);
              targetDamage.push({ x: x + off.x, y: y + off.y, w, h });
            }
          })
          .catch((err) => {
            if (!slot.cancelled) {
              this.decodeErrors++;
              this.opts.onDecodeError?.(mimetype, err);
            }
          })
          .finally(() => {
            slot.settled = true;
            this.tryFlush();
          });
      };
      return;
    }

    const DecoderCtor = this.getImageDecoderCtor();
    const createBitmap = this.getCreateImageBitmap();

    if (DecoderCtor && this.isDirectFlushEnabled()) {
      // Opt-3: avoid constructing a WHATWG `ReadableStream` + controller for every VNC tile.
      // Buffer chunks on `onblob` and hand a single `Uint8Array` BufferSource to `ImageDecoder`
      // on `onend` (zero-copy when the tile fits in 1 chunk, which is >75% of VNC tiles).
      const slot = this.createPendingSlot(false);
      const targetDamage = this.openDamage;
      this.pushDrawSlotOp(layer, x, y, slot);

      const chunks: Uint8Array<ArrayBuffer>[] = [];
      let totalBytes = 0;
      let badChunk = false;
      let activeDecoder: ImageDecoderLike | null = null;
      let decoderClosed = false;
      const closeDecoderOnce = () => {
        if (decoderClosed || !activeDecoder) return;
        decoderClosed = true;
        safeCloseResource(activeDecoder);
        this.closedResources++;
      };

      slot.cancel = () => {
        stream.onblob = null;
        stream.onend = null;
        chunks.length = 0;
        closeDecoderOnce();
      };

      stream.onblob = (b64) => {
        if (badChunk || slot.cancelled || this.disposed) return;
        try {
          const bytes = base64ToBytes(b64);
          if (bytes.byteLength > 0) {
            chunks.push(bytes);
            totalBytes += bytes.byteLength;
          }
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
        if (badChunk || slot.cancelled || this.disposed || totalBytes === 0) {
          chunks.length = 0;
          slot.settled = true;
          this.tryFlush();
          return;
        }
        let data: Uint8Array<ArrayBuffer>;
        if (chunks.length === 1) {
          data = chunks[0] ?? new Uint8Array(0);
        } else {
          data = new Uint8Array(totalBytes);
          let off = 0;
          for (const c of chunks) {
            data.set(c, off);
            off += c.byteLength;
          }
        }
        chunks.length = 0;

        try {
          activeDecoder = new DecoderCtor({ type: mimetype, data });
          this.directImageDecodes++;
        } catch (err) {
          this.decodeErrors++;
          this.opts.onDecodeError?.(mimetype, err);
          slot.settled = true;
          this.tryFlush();
          return;
        }

        this.tryEarlyAck();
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
            closeDecoderOnce();
            slot.settled = true;
            this.tryFlush();
          });
      };
      return;
    }

    if (DecoderCtor && typeof ReadableStream === 'function') {
      const slot = this.createPendingSlot(false);
      const targetDamage = this.openDamage;
      this.pushDrawSlotOp(layer, x, y, slot);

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
    this.pushDrawSlotOp(layer, x, y, slot);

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
    this.pushDrawSlotOp(layer, x, y, slot);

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

      const statsWindow = this.display['statisticWindow'];
      const statsActive = typeof statsWindow === 'number' && statsWindow > 0;
      const canRunDirect =
        this.isDirectFlushEnabled() &&
        head.directOps !== null &&
        head.ops.length === 0 &&
        !statsActive;

      try {
        if (canRunDirect && head.directOps !== null) {
          for (const op of head.directOps) this.runDirectOpOnLayer(op);
          this.directLayerFlushes++;
          deliverFlush();
        } else if (
          this.isDirectFlushEnabled() &&
          head.directOps !== null &&
          head.ops.length === 0 &&
          statsActive
        ) {
          // Preserve exact direct painter's order even while InfoSheet polls `statisticWindow`.
          for (const op of head.directOps) this.runDirectOpOnLayer(op);
          this.directLayerFlushes++;
          this.origFlush(deliverFlush, ts, lf);
        } else {
          if (head.directOps !== null) {
            for (const op of head.directOps) this.runDirectOpViaDisplay(op);
          }
          for (const op of head.ops) op();
          this.origFlush(deliverFlush, ts, lf);
        }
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
    this.openDirectOps = [];
    this.openDecodes = [];
    this.openDamage = [];
    this.channelMaskCache = new WeakMap<LayerLike, number>();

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
