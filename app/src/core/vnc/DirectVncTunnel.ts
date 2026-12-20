/**
 * DirectVncTunnel (v2.3): Guacamole `TunnelLike` implementation speaking RFB 3.8 directly to
 * a LAN/Tailscale VNC server (via native TCP `PinnedTls.openTcp` with `TCP_NODELAY`, or
 * WebSocket RFB `ws://` / `wss://`), completely bypassing Apache Guacamole (`guacd`)!
 *
 * Architecture highlights:
 * - Off-main-thread RFB Web Worker (`RfbWorkerClient` + `rfbWorker.ts`) runs `ZlibInflater`,
 *   `Tight`, `ZRLE`, and `TightJPEG` `createImageBitmap` completely off the UI thread,
 *   transferring decoded `ImageBitmap` and `ArrayBuffer` frames zero-copy back to the canvas
 *   (gracefully falling back to in-thread `RfbClient` when `Worker` is unavailable).
 * - Zero-copy `DirectVncDisplaySink` (`putImageData`, `fillRect`, GPU `copyRect`, worker
 *   `drawBitmap`/`drawJpeg`, and 0 ms 120 Hz local `RichCursor`).
 * - Dynamic mid-session TightJPEG quality adaptation (`AdaptiveVncQuality`) dropping quality
 *   during rapid motion / high RTT and restoring crisp text quality once motion settles.
 * - Microtask outbound coalescing, 500 ms dead-link watchdog + universal Fence / 1×1 RTT
 *   probe, QEMU Extended Key Events (`-258`), VeNCrypt (`19`) STARTTLS, macOS ARD (`30`),
 *   and UTF-8 `ExtendedClipboard (-320)`.
 */

import type { PluginListenerHandle } from '@capacitor/core';
import { base64ToBytes, bytesToBase64 } from '../../session/transfer/savedFiles.ts';
import type { NativeTcpEvent, OpenTcpResult, PinnedTlsPlugin } from '../tls/plugin.ts';
import { TunnelState, type StatusLike, type TunnelLike } from '../transport/TunnelLike.ts';
import { getV2Flags } from '../v2Flags.ts';
import { AdaptiveVncQuality, type AdaptiveQualityPreset } from './adaptiveQuality.ts';
import type { DirectVncTarget } from './directVncUrl.ts';
import { encodeRgbaToBmp, RfbClient } from './RfbProtocol.ts';
import {
  RfbWorkerClient,
  tryCreateRfbWorker,
  type RfbDamageRect,
  type RfbFramePaintedInfo,
  type RfbWorkerLike,
  type RfbWorkerRect,
} from './RfbWorkerClient.ts';

const Code = {
  SUCCESS: 0x0000,
  SERVER_ERROR: 0x0200,
  UPSTREAM_TIMEOUT: 0x0202,
  UPSTREAM_NOT_FOUND: 0x0207,
  CLIENT_UNAUTHORIZED: 0x0301,
} as const;

const FENCE_FLAG_REQUEST = 0x80000000;
const PROBE_INTERVAL_MS = 3_500;
const WATCHDOG_TICK_MS = 500;

/** Process-wide latch: if the host WebView fails to load the module RFB worker, fall back cleanly to in-thread RfbClient. */
let rfbWorkerDisabled = false;

interface RfbEngine {
  readonly rawRects: number;
  readonly copyRects: number;
  readonly zrleRects: number;
  readonly tightFillRects: number;
  readonly tightJpegRects: number;
  readonly tightBasicRects: number;
  readonly cursorRects: number;
  readonly fenceReplies: number;
  readonly continuousUpdatesActive: boolean;
  readonly supportsExtendedClipboard: boolean;
  readonly supportsFence: boolean;
  readonly isLosslessOnly: boolean;
  readonly framebufferWidth: number;
  readonly framebufferHeight: number;
  feed(chunk: Uint8Array): void;
  requestUpdate(incremental: boolean, x?: number, y?: number, w?: number, h?: number): void;
  sendPointerEvent(x: number, y: number, buttonMask: number): void;
  sendKeyEvent(keysym: number, pressed: boolean): void;
  sendClipboard(text: string): void;
  sendSetDesktopSize(width: number, height: number): void;
  sendFence(flags: number, payload?: Uint8Array): void;
  setEncodings(jpegQuality?: number, compressionLevel?: number, losslessOnly?: boolean): void;
  resumeAfterTlsUpgrade(): void;
  dispose?(): void;
}

export interface DirectVncDisplaySink {
  blitRgba(
    x: number,
    y: number,
    width: number,
    height: number,
    rgba: Uint8ClampedArray<ArrayBuffer>,
  ): void;
  fillRect(
    x: number,
    y: number,
    width: number,
    height: number,
    r: number,
    g: number,
    b: number,
  ): void;
  copyRect(
    srcX: number,
    srcY: number,
    width: number,
    height: number,
    dstX: number,
    dstY: number,
  ): void;
  drawJpeg(
    x: number,
    y: number,
    width: number,
    height: number,
    jpeg: Uint8Array<ArrayBuffer>,
  ): void;
  /** Zero-copy pre-decoded ImageBitmap transferred directly from `rfbWorker.ts`. */
  drawBitmap?(x: number, y: number, width: number, height: number, bitmap: ImageBitmap): void;
  setCursor(
    hotspotX: number,
    hotspotY: number,
    width: number,
    height: number,
    rgba: Uint8ClampedArray<ArrayBuffer>,
  ): void;
  /** Live wire RTT measurement (ms) from RFB Fence or 1×1 liveness probe. */
  onRttSample?(rttMs: number): void;
  /** Opt-10: forwards worker-painted damage rectangles into `SafeDisplayAdapter` for `smartDamageFollow` & `PredictiveEcho`. */
  recordDamage?(rects: readonly RfbDamageRect[]): void;
}

export interface DirectVncTunnelOptions {
  readonly target: DirectVncTarget;
  readonly username?: string;
  readonly password?: string;
  /** Tight JPEG quality level 0..9 (default 6). */
  readonly jpegQuality?: number;
  /** Tight zlib compression level 0..9 (default 2). */
  readonly compressionLevel?: number;
  /** Enable dynamic mid-session TightJPEG quality adaptation for this user quality preset. */
  readonly qualityPreset?: AdaptiveQualityPreset;
  /** Run RFB protocol & TightJPEG decoding off-main-thread when Web Workers exist (default true). */
  readonly useWorker?: boolean;
  /** Optional injected RFB worker for deterministic tests. */
  readonly createRfbWorker?: () => RfbWorkerLike | null;
  readonly nativePlugin?: PinnedTlsPlugin;
  readonly makeStatus: (code: number, message?: string) => StatusLike;
  /** Injectable binary WebSocket factory for deterministic tests. */
  readonly createWebSocket?: (url: string) => WebSocket;
}

export class DirectVncTunnel implements TunnelLike {
  state: number = TunnelState.CLOSED;
  uuid: string | null = null;
  receiveTimeout = 15000;
  unstableThreshold = 2500;

  onuuid: ((uuid: string) => void) | null = null;
  onerror: ((status: StatusLike) => void) | null = null;
  onstatechange: ((state: number) => void) | null = null;
  oninstruction: ((opcode: string, args: string[]) => void) | null = null;

  private readonly target: DirectVncTarget;
  private readonly username: string;
  private readonly password: string;
  private readonly jpegQuality: number | undefined;
  private readonly compressionLevel: number | undefined;
  private readonly qualityPreset: AdaptiveQualityPreset | undefined;
  private readonly useWorker: boolean;
  private readonly createRfbWorker: (() => RfbWorkerLike | null) | undefined;
  private readonly nativePlugin: PinnedTlsPlugin | undefined;
  private readonly makeStatus: (code: number, message?: string) => StatusLike;
  private readonly createWebSocket: ((url: string) => WebSocket) | undefined;

  private rfb: RfbEngine | null = null;
  private workerActive = false;
  private loopbackActive = false;
  private loopbackPendingTcpId: string | null = null;
  private offscreenActive = false;
  private pendingOffscreen: {
    readonly canvas: OffscreenCanvas;
    readonly width: number;
    readonly height: number;
  } | null = null;
  private onOffscreenFallback: (() => void) | null = null;
  private onOffscreenReady: (() => void) | null = null;
  private adaptiveQuality: AdaptiveVncQuality | null = null;
  private ws: WebSocket | null = null;
  private tcpId: string | null = null;
  private tcpListener: PluginListenerHandle | null = null;
  private tlsUpgradeAttempted = false;
  private displaySink: DirectVncDisplaySink | null = null;
  private nextStreamId = 1;
  private clipboardStreamId: string | null = null;
  private clipboardChunks: Uint8Array[] = [];
  private firstFrameReceived = false;

  // Microtask outbound coalescing queue (cuts 120 Hz pointer/key bridge calls 5-10x)
  private outboundQueue: Uint8Array<ArrayBuffer>[] = [];
  private flushScheduled = false;

  // Dead-link watchdog & live RTT probe state
  private watchdogTimer: ReturnType<typeof setInterval> | null = null;
  private lastRxAt = 0;
  private probeSentAt = 0;
  private lastProbeAt = 0;

  /** Diagnostic metrics for tests & telemetry. */
  coalescedFlushes = 0;
  lastRttMs: number | null = null;

  constructor(options: DirectVncTunnelOptions) {
    this.target = options.target;
    this.username = options.username ?? '';
    this.password = options.password ?? '';
    this.jpegQuality = options.jpegQuality;
    this.compressionLevel = options.compressionLevel;
    this.qualityPreset = options.qualityPreset;
    this.useWorker = options.useWorker ?? true;
    this.createRfbWorker = options.createRfbWorker;
    this.nativePlugin = options.nativePlugin;
    this.makeStatus = options.makeStatus;
    this.createWebSocket = options.createWebSocket;
  }

  /** Attach or detach the zero-copy canvas sink (wired by `SessionController`). */
  attachDisplaySink(sink: DirectVncDisplaySink | null): void {
    this.displaySink = sink;
  }

  /**
   * Opt-10 (v2.4): transfers an `OffscreenCanvas` into `rfbWorker.ts` for direct worker-thread
   * painting (zero main-thread pixel blits). May be called before or after `connect()`.
   * Returns `true` when the canvas was accepted for worker painting.
   */
  attachOffscreenCanvas(
    canvas: OffscreenCanvas | null,
    width = 0,
    height = 0,
    onFallback?: () => void,
    onReady?: () => void,
  ): boolean {
    if (canvas === null) {
      this.offscreenActive = false;
      this.pendingOffscreen = null;
      this.onOffscreenFallback = null;
      this.onOffscreenReady = null;
      return false;
    }
    if (!getV2Flags().offscreenWorkerCanvas || !this.useWorker || rfbWorkerDisabled) {
      onFallback?.();
      return false;
    }
    this.onOffscreenFallback = onFallback ?? null;
    this.onOffscreenReady = onReady ?? null;
    if (this.rfb instanceof RfbWorkerClient && this.workerActive) {
      this.offscreenActive = true;
      this.pendingOffscreen = null;
      this.rfb.attachCanvas(canvas, width, height);
      return this.offscreenActive;
    }
    if (this.rfb === null) {
      this.pendingOffscreen = { canvas, width, height };
      return true;
    }
    onFallback?.();
    return false;
  }

  /** Opt-10: releases the worker's `OffscreenCanvas` GPU VRAM (e.g., on background hibernation). */
  releaseOffscreenCanvas(): void {
    this.offscreenActive = false;
    this.pendingOffscreen = null;
    if (this.rfb instanceof RfbWorkerClient) {
      this.rfb.releaseCanvas();
    }
  }

  /** Requests a full non-incremental framebuffer refresh (e.g., after canvas hibernation restore). */
  requestFullRefresh(): void {
    if (this.rfb && this.isConnected()) {
      this.rfb.requestUpdate(false);
    }
  }

  /** Returns true when `rfbWorker.ts` is painting frames directly onto an `OffscreenCanvas`. */
  isOffscreenActive(): boolean {
    return this.offscreenActive;
  }

  /** Opt-10: captures a JPEG snapshot data URL directly from the worker's `OffscreenCanvas`. */
  captureSnapshot(maxWidth = 320): Promise<string | null> {
    if (this.offscreenActive && this.rfb instanceof RfbWorkerClient) {
      return this.rfb.captureSnapshot(maxWidth);
    }
    return Promise.resolve(null);
  }

  /** Dynamically adjust TightJPEG quality mid-session (0..9) without reconnecting. */
  setJpegQuality(quality: number): void {
    this.adaptiveQuality?.setManualQuality(quality);
    this.rfb?.setEncodings(quality, undefined, false);
  }

  /** Inspect live RFB encoding & bridge stats (for diagnostics & A/B benchmarks). */
  getRfbStats(): {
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
    readonly zeroCopyActive: boolean;
    readonly workerActive: boolean;
    readonly loopbackActive: boolean;
    readonly offscreenActive: boolean;
    readonly lastRttMs: number | null;
    readonly coalescedFlushes: number;
  } {
    const r = this.rfb;
    return {
      rawRects: r?.rawRects ?? 0,
      copyRects: r?.copyRects ?? 0,
      zrleRects: r?.zrleRects ?? 0,
      tightFillRects: r?.tightFillRects ?? 0,
      tightJpegRects: r?.tightJpegRects ?? 0,
      tightBasicRects: r?.tightBasicRects ?? 0,
      cursorRects: r?.cursorRects ?? 0,
      fenceReplies: r?.fenceReplies ?? 0,
      continuousUpdates: r?.continuousUpdatesActive ?? false,
      extendedClipboard: r?.supportsExtendedClipboard ?? false,
      zeroCopyActive: this.displaySink !== null || this.offscreenActive,
      workerActive: this.workerActive,
      loopbackActive: this.loopbackActive,
      offscreenActive: this.offscreenActive,
      lastRttMs: this.lastRttMs,
      coalescedFlushes: this.coalescedFlushes,
    };
  }

  isConnected(): boolean {
    return this.state === TunnelState.OPEN || this.state === TunnelState.UNSTABLE;
  }

  setState(state: number): void {
    if (state !== this.state) {
      this.state = state;
      this.onstatechange?.(state);
    }
  }

  setUUID(uuid: string): void {
    this.uuid = uuid;
    this.onuuid?.(uuid);
  }

  sendMessage(...elements: unknown[]): void {
    if (!this.isConnected() || !this.rfb || elements.length === 0) return;
    const op = String(elements[0]);
    switch (op) {
      case 'mouse': {
        this.rfb.sendPointerEvent(
          Number(elements[1] ?? 0),
          Number(elements[2] ?? 0),
          Number(elements[3] ?? 0),
        );
        return;
      }
      case 'key': {
        this.rfb.sendKeyEvent(Number(elements[1] ?? 0), Number(elements[2] ?? 0) !== 0);
        return;
      }
      case 'sync': {
        if (this.firstFrameReceived && !this.rfb.continuousUpdatesActive) {
          this.rfb.requestUpdate(true);
        }
        return;
      }
      case 'size': {
        this.rfb.sendSetDesktopSize(Number(elements[1] ?? 0), Number(elements[2] ?? 0));
        return;
      }
      case 'clipboard': {
        this.clipboardStreamId = String(elements[1] ?? '');
        this.clipboardChunks = [];
        return;
      }
      case 'blob': {
        if (
          this.clipboardStreamId !== null &&
          String(elements[1] ?? '') === this.clipboardStreamId
        ) {
          try {
            this.clipboardChunks.push(base64ToBytes(String(elements[2] ?? '')));
          } catch {
            // ignore malformed clipboard chunk
          }
        }
        return;
      }
      case 'end': {
        if (
          this.clipboardStreamId !== null &&
          String(elements[1] ?? '') === this.clipboardStreamId
        ) {
          this.clipboardStreamId = null;
          let total = 0;
          for (const c of this.clipboardChunks) total += c.byteLength;
          const merged = new Uint8Array(total);
          let off = 0;
          for (const c of this.clipboardChunks) {
            merged.set(c, off);
            off += c.byteLength;
          }
          this.clipboardChunks = [];
          this.rfb.sendClipboard(new TextDecoder('utf-8').decode(merged));
        }
        return;
      }
      default:
        return;
    }
  }

  connect(_data?: string): void {
    void _data;
    this.tlsUpgradeAttempted = false;
    this.startConnection(false);
  }

  disconnect(): void {
    this.flushOutboundNow();
    this.closeWithStatus(this.makeStatus(Code.SUCCESS, 'Manually closed.'));
  }

  private startConnection(tlsUpgradeCapable: boolean): void {
    const pendingOffscreen = this.pendingOffscreen;
    const hadOffscreen = this.offscreenActive;
    this.pendingOffscreen = null;
    this.cleanupTransport();
    if (hadOffscreen && !pendingOffscreen) {
      // Previously transferred OffscreenCanvas cannot be reused across a worker restart -> restore fallback layer.
      this.onOffscreenFallback?.();
    }
    this.firstFrameReceived = false;
    this.lastRxAt = performance.now();
    this.probeSentAt = 0;
    this.lastProbeAt = 0;
    this.setState(TunnelState.CONNECTING);
    this.setUUID(`direct-vnc-${Date.now()}`);

    const canUpgradeTls =
      this.target.scheme === 'tcp' && typeof this.nativePlugin?.upgradeTcpTls === 'function';

    let rfbRef: RfbEngine | null = null;
    const callbacks = {
      sendBytes: (bytes: Uint8Array<ArrayBuffer>) => this.enqueueOutbound(bytes),
      onReady: ({ width, height, name }: { width: number; height: number; name: string }) => {
        this.onWireActivity();
        this.setState(TunnelState.OPEN);
        this.startWatchdog();
        this.oninstruction?.('size', ['0', String(width), String(height)]);
        if (name) this.oninstruction?.('name', [name]);
        this.oninstruction?.('sync', [String(Date.now()), '1']);
      },
      onFrame: (rects: readonly RfbWorkerRect[]) => {
        this.firstFrameReceived = true;
        this.onWireActivity();
        // When Fence (-312) is supported, RTT comes strictly from Fence replies so unrelated video frames never emit bogus RTT.
        if (!this.rfb?.supportsFence) {
          this.recordProbeReplyIfPending();
        }
        this.reportFrameMotion(rects);
        this.emitFrame(rects);
      },
      onFramePainted: (info: RfbFramePaintedInfo) => {
        if (this.state === TunnelState.CLOSED) return;
        this.firstFrameReceived = true;
        this.onWireActivity();
        if (!this.rfb?.supportsFence) {
          this.recordProbeReplyIfPending();
        }
        const fbArea = info.width * info.height;
        if (this.adaptiveQuality && fbArea > 0) {
          if (info.jpegBounds) {
            this.adaptiveQuality.onJpegRects([info.jpegBounds], info.width, info.height);
          }
          if (info.damagedPixels > 0) {
            this.adaptiveQuality.onFrameMotion(Math.min(1, info.damagedPixels / fbArea));
          }
        }
        if (info.desktopSizeChanged && info.width > 0 && info.height > 0) {
          this.oninstruction?.('size', ['0', String(info.width), String(info.height)]);
        }
        if (info.cursor) {
          this.displaySink?.setCursor(
            info.cursor.hotspotX,
            info.cursor.hotspotY,
            info.cursor.width,
            info.cursor.height,
            info.cursor.rgba,
          );
        }
        if (info.rects.length > 0) {
          this.displaySink?.recordDamage?.(info.rects);
        }
        this.oninstruction?.('sync', [String(Date.now()), '1']);
      },
      onOffscreenReady: () => {
        if (this.rfb !== rfbRef || this.state === TunnelState.CLOSED) return;
        this.offscreenActive = true;
        this.onOffscreenReady?.();
      },
      onOffscreenFailed: () => {
        if (this.rfb !== rfbRef) return;
        this.offscreenActive = false;
        this.onOffscreenFallback?.();
      },
      onLoopbackOpen: () => {
        if (this.rfb !== rfbRef || this.state === TunnelState.CLOSED) return;
        this.loopbackPendingTcpId = null;
        this.loopbackActive = true;
        this.onWireActivity();
      },
      onLoopbackFailed: () => {
        if (this.rfb !== rfbRef || this.state === TunnelState.CLOSED) return;
        this.loopbackActive = false;
        const fallbackId = this.loopbackPendingTcpId ?? this.tcpId;
        this.loopbackPendingTcpId = null;
        if (fallbackId) {
          // Seamlessly switch native socket to classic Base64 `tcp` event bridge without dropping connection.
          void this.nativePlugin?.ackTcp?.({ id: fallbackId }).catch(() => undefined);
        }
      },
      onLoopbackClosed: (_code: number, reason: string) => {
        if (this.rfb !== rfbRef) return;
        const wasActive = this.loopbackActive;
        this.loopbackActive = false;
        if (wasActive && this.state !== TunnelState.CLOSED) {
          this.closeWithStatus(
            this.makeStatus(Code.UPSTREAM_NOT_FOUND, reason || 'VNC loopback connection closed'),
          );
        }
      },
      onClipboard: (text: string) => {
        this.onWireActivity();
        const sid = String(this.nextStreamId++);
        this.oninstruction?.('clipboard', [sid, 'text/plain']);
        if (text.length > 0) {
          this.oninstruction?.('blob', [sid, bytesToBase64(new TextEncoder().encode(text))]);
        }
        this.oninstruction?.('end', [sid]);
      },
      onDesktopName: (name: string) => {
        this.onWireActivity();
        this.oninstruction?.('name', [name]);
      },
      onFence: (_flags: number, payload: Uint8Array) => {
        this.onWireActivity();
        if (payload.byteLength >= 8) {
          const sentAt = new DataView(
            payload.buffer,
            payload.byteOffset,
            payload.byteLength,
          ).getFloat64(0, false);
          const rtt = Math.max(0.5, Math.min(10_000, performance.now() - sentAt));
          this.probeSentAt = 0;
          this.lastRttMs = rtt;
          this.adaptiveQuality?.onRttSample(rtt);
          this.displaySink?.onRttSample?.(rtt);
        } else {
          this.recordProbeReplyIfPending();
        }
      },
      onTlsUpgrade: (allowSelfSigned: boolean) => {
        if (this.rfb) this.handleTlsUpgrade(this.rfb, allowSelfSigned);
      },
      onError: (msg: string, authFailed?: boolean) => {
        this.closeWithStatus(
          this.makeStatus(authFailed ? Code.CLIENT_UNAUTHORIZED : Code.SERVER_ERROR, msg),
        );
      },
      onChunkProcessed: () => {
        if (this.tcpId && !this.loopbackActive) {
          void this.nativePlugin?.ackTcp?.({ id: this.tcpId }).catch(() => undefined);
        }
      },
      onWorkerStartupError: () => {
        // Host WebView blocked/failed module worker startup -> transparently fall back to in-thread RfbClient!
        rfbWorkerDisabled = true;
        if (this.offscreenActive) {
          this.offscreenActive = false;
          this.onOffscreenFallback?.();
        }
        if (this.state !== TunnelState.CLOSED) {
          this.startConnection(tlsUpgradeCapable);
        }
      },
    };

    const worker =
      this.useWorker && !rfbWorkerDisabled
        ? this.createRfbWorker
          ? this.createRfbWorker()
          : tryCreateRfbWorker()
        : null;

    let rfb: RfbEngine;
    if (worker) {
      this.workerActive = true;
      const workerClient = new RfbWorkerClient({
        worker,
        username: this.username,
        password: this.password,
        tlsUpgradeSupported: canUpgradeTls,
        ...(this.jpegQuality !== undefined ? { jpegQuality: this.jpegQuality } : {}),
        ...(this.compressionLevel !== undefined ? { compressionLevel: this.compressionLevel } : {}),
        callbacks,
      });
      rfb = workerClient;
      rfbRef = workerClient;
      this.rfb = workerClient;
      if (pendingOffscreen && getV2Flags().offscreenWorkerCanvas) {
        this.offscreenActive = true;
        workerClient.attachCanvas(
          pendingOffscreen.canvas,
          pendingOffscreen.width,
          pendingOffscreen.height,
        );
      }
    } else {
      this.workerActive = false;
      if (pendingOffscreen) {
        this.onOffscreenFallback?.();
      }
      rfb = new RfbClient({
        username: this.username,
        password: this.password,
        tlsUpgradeSupported: canUpgradeTls,
        ...(this.jpegQuality !== undefined ? { jpegQuality: this.jpegQuality } : {}),
        ...(this.compressionLevel !== undefined ? { compressionLevel: this.compressionLevel } : {}),
        callbacks,
      });
      rfbRef = rfb;
      this.rfb = rfb;
    }

    if (this.qualityPreset) {
      const aq = new AdaptiveVncQuality({
        basePreset: this.qualityPreset,
        onQualityChange: (q) => {
          if (this.rfb === rfb && this.isConnected()) {
            rfb.setEncodings(q, undefined, aq.isLosslessMode);
          }
        },
        onLosslessModeChange: (lossless) => {
          if (this.rfb === rfb && this.isConnected()) {
            rfb.setEncodings(lossless ? undefined : aq.currentQuality, undefined, lossless);
          }
        },
        onLosslessSettle: (rect) => {
          if (this.rfb === rfb && this.state === TunnelState.OPEN) {
            const fbW = rfb.framebufferWidth;
            const fbH = rfb.framebufferHeight;
            const x0 = Math.max(0, Math.min(fbW, rect.x));
            const y0 = Math.max(0, Math.min(fbH, rect.y));
            const x1 = Math.max(0, Math.min(fbW, rect.x + rect.width));
            const y1 = Math.max(0, Math.min(fbH, rect.y + rect.height));
            const w = x1 - x0;
            const h = y1 - y0;
            if (w > 0 && h > 0) {
              rfb.setEncodings(undefined, undefined, true);
              rfb.requestUpdate(false, x0, y0, w, h);
            }
          }
        },
      });
      this.adaptiveQuality = aq;
    }

    if (this.target.scheme === 'tcp') {
      this.connectNativeTcp(rfb, tlsUpgradeCapable);
    } else {
      this.connectWebSocket(rfb);
    }
  }

  private reportFrameMotion(rects: readonly RfbWorkerRect[]): void {
    const aq = this.adaptiveQuality;
    const rfb = this.rfb;
    if (!aq || !rfb) return;
    const fbW = rfb.framebufferWidth;
    const fbH = rfb.framebufferHeight;
    const fbArea = fbW * fbH;
    if (fbArea <= 0) return;
    let changed = 0;
    let jpegMinX = Infinity;
    let jpegMinY = Infinity;
    let jpegMaxX = -Infinity;
    let jpegMaxY = -Infinity;
    for (const r of rects) {
      if (
        r.kind === 'raw' ||
        r.kind === 'fill' ||
        r.kind === 'jpeg' ||
        r.kind === 'bitmap' ||
        r.kind === 'copy'
      ) {
        changed += r.width * r.height;
        if ((r.kind === 'jpeg' || r.kind === 'bitmap') && r.width > 0 && r.height > 0) {
          if (r.x < jpegMinX) jpegMinX = r.x;
          if (r.y < jpegMinY) jpegMinY = r.y;
          if (r.x + r.width > jpegMaxX) jpegMaxX = r.x + r.width;
          if (r.y + r.height > jpegMaxY) jpegMaxY = r.y + r.height;
        }
      }
    }
    if (Number.isFinite(jpegMinX) && jpegMaxX > jpegMinX && jpegMaxY > jpegMinY) {
      aq.onJpegRects(
        [
          {
            x: jpegMinX,
            y: jpegMinY,
            width: jpegMaxX - jpegMinX,
            height: jpegMaxY - jpegMinY,
          },
        ],
        fbW,
        fbH,
      );
    }
    if (changed > 0) {
      aq.onFrameMotion(Math.min(1, changed / fbArea));
    }
  }

  private handleTlsUpgrade(rfb: RfbEngine, allowSelfSigned: boolean): void {
    const id = this.tcpId;
    const plugin = this.nativePlugin;
    if (!id || !plugin?.upgradeTcpTls) {
      this.closeWithStatus(
        this.makeStatus(Code.SERVER_ERROR, 'VeNCrypt TLS upgrade is unavailable on this transport'),
      );
      return;
    }
    this.flushOutboundNow();
    void plugin
      .upgradeTcpTls({ id, host: this.target.host, allowSelfSigned })
      .then(() => {
        if (this.rfb !== rfb || this.tcpId !== id) return;
        rfb.resumeAfterTlsUpgrade();
      })
      .catch((err: unknown) => {
        if (this.rfb !== rfb || this.tcpId !== id) return;
        const code = (err as { code?: unknown } | null)?.code;
        if (code === 'RECONNECT_TLS_CAPABLE' && !this.tlsUpgradeAttempted) {
          this.tlsUpgradeAttempted = true;
          this.startConnection(true);
          return;
        }
        this.closeWithStatus(
          this.makeStatus(
            Code.SERVER_ERROR,
            err instanceof Error ? err.message : 'VeNCrypt TLS upgrade failed',
          ),
        );
      });
  }

  private connectNativeTcp(rfb: RfbEngine, tlsUpgradeCapable: boolean): void {
    const plugin = this.nativePlugin;
    if (!plugin || typeof plugin.openTcp !== 'function') {
      this.closeWithStatus(
        this.makeStatus(
          Code.UPSTREAM_NOT_FOUND,
          'Direct TCP VNC (vnc://) requires the native iOS or Android app; use ws:// in a browser.',
        ),
      );
      return;
    }

    const id = `vnc-${Date.now()}-${Math.random().toString(36).slice(2, 8)}`;
    this.tcpId = id;
    const wantLoopback =
      getV2Flags().directWorkerLoopback && this.workerActive && rfb instanceof RfbWorkerClient;
    const addTcpListener = plugin.addListener as unknown as (
      this: PinnedTlsPlugin,
      eventName: 'tcp',
      listener: (ev: NativeTcpEvent) => void,
    ) => Promise<PluginListenerHandle>;
    void addTcpListener
      .call(plugin, 'tcp', (ev: NativeTcpEvent) => {
        if (ev.id !== id || this.tcpId !== id) return;
        if (ev.type === 'data') {
          if (this.loopbackActive) return;
          this.onWireActivity();
          if (this.workerActive) {
            // Worker drives end-to-end TCP backpressure via `onChunkProcessed` -> `ackTcp`.
            rfb.feed(base64ToBytes(ev.data));
          } else {
            try {
              rfb.feed(base64ToBytes(ev.data));
            } finally {
              void plugin.ackTcp?.({ id }).catch(() => undefined);
            }
          }
        } else if (ev.type === 'close') {
          if (this.state !== TunnelState.CLOSED) {
            this.closeWithStatus(
              this.makeStatus(Code.UPSTREAM_NOT_FOUND, ev.error || 'VNC TCP connection closed'),
            );
          }
        }
      })
      .then((handle) => {
        if (this.tcpId !== id) {
          void handle.remove();
          return undefined;
        }
        this.tcpListener = handle;
        return plugin.openTcp?.({
          id,
          host: this.target.host,
          port: this.target.port,
          timeoutMs: 12_000,
          ...(tlsUpgradeCapable ? { tlsUpgradeCapable: true } : {}),
          ...(wantLoopback ? { loopback: true } : {}),
        });
      })
      .then((result) => {
        if (this.tcpId !== id || this.rfb !== rfb || !wantLoopback) return;
        const openRes = result as OpenTcpResult | undefined;
        if (
          openRes &&
          typeof openRes.wsUrl === 'string' &&
          openRes.wsUrl.length > 0 &&
          typeof openRes.wsToken === 'string' &&
          openRes.wsToken.length > 0
        ) {
          this.loopbackPendingTcpId = id;
          (rfb as RfbWorkerClient).connectLoopback(openRes.wsUrl, `omg.${openRes.wsToken}`);
        }
      })
      .catch((err: unknown) => {
        if (this.tcpId !== id) return;
        this.closeWithStatus(
          this.makeStatus(
            Code.UPSTREAM_NOT_FOUND,
            err instanceof Error ? err.message : 'Unable to connect to VNC host',
          ),
        );
      });
  }

  private connectWebSocket(rfb: RfbEngine): void {
    let ws: WebSocket;
    try {
      ws = this.createWebSocket
        ? this.createWebSocket(this.target.url)
        : new WebSocket(this.target.url, ['binary']);
    } catch (err) {
      this.closeWithStatus(
        this.makeStatus(
          Code.UPSTREAM_NOT_FOUND,
          err instanceof Error ? err.message : 'WebSocket open failed',
        ),
      );
      return;
    }
    ws.binaryType = 'arraybuffer';
    this.ws = ws;

    ws.onmessage = (ev) => {
      if (this.ws !== ws) return;
      this.onWireActivity();
      if (ev.data instanceof ArrayBuffer) {
        rfb.feed(new Uint8Array(ev.data));
      } else if (ev.data instanceof Blob) {
        void ev.data.arrayBuffer().then((buf) => {
          if (this.ws === ws) rfb.feed(new Uint8Array(buf));
        });
      }
    };

    ws.onclose = () => {
      if (this.ws !== ws) return;
      if (this.state !== TunnelState.CLOSED) {
        this.closeWithStatus(this.makeStatus(Code.UPSTREAM_NOT_FOUND, 'VNC WebSocket closed'));
      }
    };

    ws.onerror = () => {
      // `onclose` follows and reports failure cleanly.
    };
  }

  private onWireActivity(): void {
    this.lastRxAt = performance.now();
    if (this.state === TunnelState.UNSTABLE) {
      this.setState(TunnelState.OPEN);
    }
  }

  private recordProbeReplyIfPending(): void {
    if (this.probeSentAt <= 0) return;
    const rtt = Math.max(0.5, Math.min(10_000, performance.now() - this.probeSentAt));
    this.probeSentAt = 0;
    this.lastRttMs = rtt;
    this.adaptiveQuality?.onRttSample(rtt);
    this.displaySink?.onRttSample?.(rtt);
  }

  private startWatchdog(): void {
    this.stopWatchdog();
    this.watchdogTimer = setInterval(() => {
      if (!this.isConnected() || !this.rfb) return;
      const now = performance.now();

      if (this.probeSentAt > 0) {
        const waitMs = now - this.probeSentAt;
        if (waitMs >= this.receiveTimeout) {
          this.closeWithStatus(
            this.makeStatus(Code.UPSTREAM_TIMEOUT, 'VNC server stopped responding'),
          );
          return;
        }
        if (waitMs >= this.unstableThreshold && this.state === TunnelState.OPEN) {
          this.setState(TunnelState.UNSTABLE);
        }
        return;
      }

      if (now - this.lastProbeAt >= PROBE_INTERVAL_MS) {
        this.lastProbeAt = now;
        this.probeSentAt = now;
        if (this.rfb.supportsFence) {
          const payload = new Uint8Array(8);
          new DataView(payload.buffer).setFloat64(0, now, false);
          this.rfb.sendFence(FENCE_FLAG_REQUEST, payload);
        } else if (now - this.lastRxAt >= PROBE_INTERVAL_MS) {
          this.rfb.requestUpdate(false, 0, 0, 1, 1);
        } else {
          this.probeSentAt = 0;
        }
      }
    }, WATCHDOG_TICK_MS);
  }

  private stopWatchdog(): void {
    if (this.watchdogTimer !== null) {
      clearInterval(this.watchdogTimer);
      this.watchdogTimer = null;
    }
  }

  private enqueueOutbound(bytes: Uint8Array<ArrayBuffer>): void {
    if (bytes.byteLength === 0) return;
    if (!this.isConnected()) {
      this.writeRawNow(bytes);
      return;
    }
    this.outboundQueue.push(bytes);
    if (!this.flushScheduled) {
      this.flushScheduled = true;
      queueMicrotask(() => {
        this.flushScheduled = false;
        this.flushOutboundNow();
      });
    }
  }

  private flushOutboundNow(): void {
    if (this.outboundQueue.length === 0) return;
    const batch = this.outboundQueue;
    this.outboundQueue = [];
    this.coalescedFlushes++;
    if (batch.length === 1 && batch[0]) {
      this.writeRawNow(batch[0]);
      return;
    }
    let total = 0;
    for (const b of batch) total += b.byteLength;
    const merged = new Uint8Array(total);
    let off = 0;
    for (const b of batch) {
      merged.set(b, off);
      off += b.byteLength;
    }
    this.writeRawNow(merged);
  }

  private writeRawNow(bytes: Uint8Array<ArrayBuffer>): void {
    if (this.ws && this.ws.readyState === 1) {
      this.ws.send(bytes);
      return;
    }
    if (this.tcpId && this.nativePlugin?.sendTcp) {
      void this.nativePlugin
        .sendTcp({ id: this.tcpId, data: bytesToBase64(bytes) })
        .catch(() => undefined);
    }
  }

  private emitFrame(rects: readonly RfbWorkerRect[]): void {
    if (this.state === TunnelState.CLOSED) {
      for (const r of rects) {
        if (r.kind === 'bitmap' && typeof r.bitmap.close === 'function') {
          try {
            r.bitmap.close();
          } catch {
            // ignore
          }
        }
      }
      return;
    }
    const sink = this.displaySink;

    for (const r of rects) {
      if (r.kind === 'desktopSize') {
        this.oninstruction?.('size', ['0', String(r.width), String(r.height)]);
        continue;
      }

      if (r.kind === 'cursor') {
        sink?.setCursor(r.hotspotX, r.hotspotY, r.width, r.height, r.rgba);
        continue;
      }

      if (sink) {
        if (r.kind === 'bitmap') {
          if (sink.drawBitmap && r.width > 0 && r.height > 0) {
            sink.drawBitmap(r.x, r.y, r.width, r.height, r.bitmap);
          } else if (typeof r.bitmap.close === 'function') {
            r.bitmap.close();
          }
        } else if (r.kind === 'raw' && r.width > 0 && r.height > 0) {
          sink.blitRgba(r.x, r.y, r.width, r.height, r.rgba);
        } else if (r.kind === 'fill' && r.width > 0 && r.height > 0) {
          sink.fillRect(r.x, r.y, r.width, r.height, r.r, r.g, r.b);
        } else if (r.kind === 'copy' && r.width > 0 && r.height > 0) {
          sink.copyRect(r.srcX, r.srcY, r.width, r.height, r.x, r.y);
        } else if (r.kind === 'jpeg' && r.width > 0 && r.height > 0) {
          sink.drawJpeg(r.x, r.y, r.width, r.height, r.jpeg);
        }
        continue;
      }

      // Fallback Guacamole instruction bridge when no direct display sink is attached.
      if (r.kind === 'bitmap') {
        if (typeof r.bitmap.close === 'function') r.bitmap.close();
      } else if (r.kind === 'copy') {
        this.oninstruction?.('copy', [
          '0',
          String(r.srcX),
          String(r.srcY),
          String(r.width),
          String(r.height),
          '12',
          '0',
          String(r.x),
          String(r.y),
        ]);
      } else if (r.kind === 'fill' && r.width > 0 && r.height > 0) {
        this.oninstruction?.('rect', [
          '0',
          String(r.x),
          String(r.y),
          String(r.width),
          String(r.height),
        ]);
        this.oninstruction?.('cfill', ['12', '0', String(r.r), String(r.g), String(r.b), '255']);
      } else if (r.kind === 'jpeg' && r.width > 0 && r.height > 0) {
        const sid = String(this.nextStreamId++);
        this.oninstruction?.('img', [sid, '12', '0', 'image/jpeg', String(r.x), String(r.y)]);
        this.oninstruction?.('blob', [sid, bytesToBase64(r.jpeg)]);
        this.oninstruction?.('end', [sid]);
      } else if (r.kind === 'raw' && r.width > 0 && r.height > 0) {
        const sid = String(this.nextStreamId++);
        const bmp = encodeRgbaToBmp(r.rgba, r.width, r.height);
        this.oninstruction?.('img', [sid, '12', '0', 'image/bmp', String(r.x), String(r.y)]);
        this.oninstruction?.('blob', [sid, bytesToBase64(bmp)]);
        this.oninstruction?.('end', [sid]);
      }
    }
    this.oninstruction?.('sync', [String(Date.now()), '1']);
  }

  private closeWithStatus(status: StatusLike): void {
    if (this.state === TunnelState.CLOSED) return;
    if (status.code !== Code.SUCCESS) this.onerror?.(status);
    this.setState(TunnelState.CLOSED);
    this.cleanupTransport();
  }

  private cleanupTransport(): void {
    this.stopWatchdog();
    this.adaptiveQuality?.dispose();
    this.adaptiveQuality = null;
    this.outboundQueue = [];
    this.flushScheduled = false;
    const prevRfb = this.rfb;
    this.rfb = null;
    this.workerActive = false;
    this.loopbackActive = false;
    this.loopbackPendingTcpId = null;
    this.offscreenActive = false;
    this.pendingOffscreen = null;
    prevRfb?.dispose?.();
    const ws = this.ws;
    this.ws = null;
    if (ws) {
      ws.onmessage = null;
      ws.onclose = null;
      ws.onerror = null;
      try {
        ws.close(1000);
      } catch {
        // ignore
      }
    }
    const tid = this.tcpId;
    this.tcpId = null;
    if (tid) {
      void this.nativePlugin?.closeTcp?.({ id: tid }).catch(() => undefined);
    }
    const handle = this.tcpListener;
    this.tcpListener = null;
    if (handle) {
      void handle.remove().catch(() => undefined);
    }
  }
}
