/**
 * DirectVncTunnel (v2.2.1): Guacamole `TunnelLike` implementation speaking RFB 3.8 directly to
 * a LAN/Tailscale VNC server (via native TCP `PinnedTls.openTcp` with `TCP_NODELAY`, or
 * WebSocket RFB `ws://` / `wss://`), completely bypassing Apache Guacamole (`guacd`)!
 *
 * Performance & reliability features:
 * - Zero-copy `DirectVncDisplaySink` (`putImageData`, `fillRect`, GPU `copyRect`, Worker
 *   `decodeBytes` TightJPEG, and 0 ms 120 Hz local `RichCursor`).
 * - Microtask outbound byte coalescing: joins rapid 120 Hz pointer/key bursts into a single
 *   native `sendTcp` / WebSocket write (5–10× fewer bridge calls).
 * - Single 500 ms dead-link watchdog + universal RTT probe (RFB `Fence -312` when supported,
 *   else 10-byte 1×1 non-incremental probe) feeding live ms RTT directly into `SyncGovernor`
 *   and the Live Telemetry HUD, with clean `UNSTABLE` / `UPSTREAM_TIMEOUT` auto-reconnect.
 * - Full VeNCrypt (19) STARTTLS upgrade (in-place on Android `SSLSocket`, transparent
 *   `URLSessionStreamTask` upgrade on iOS) + macOS Screen Sharing ARD (30) + UTF-8 clipboard.
 */

import type { PluginListenerHandle } from '@capacitor/core';
import { base64ToBytes, bytesToBase64 } from '../../session/transfer/savedFiles.ts';
import type { NativeTcpEvent, PinnedTlsPlugin } from '../tls/plugin.ts';
import { TunnelState, type StatusLike, type TunnelLike } from '../transport/TunnelLike.ts';
import type { DirectVncTarget } from './directVncUrl.ts';
import { encodeRgbaToBmp, RfbClient, type RfbRect } from './RfbProtocol.ts';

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
  setCursor(
    hotspotX: number,
    hotspotY: number,
    width: number,
    height: number,
    rgba: Uint8ClampedArray<ArrayBuffer>,
  ): void;
  /** Live wire RTT measurement (ms) from RFB Fence or 1×1 liveness probe. */
  onRttSample?(rttMs: number): void;
}

export interface DirectVncTunnelOptions {
  readonly target: DirectVncTarget;
  readonly username?: string;
  readonly password?: string;
  /** Tight JPEG quality level 0..9 (default 6). */
  readonly jpegQuality?: number;
  /** Tight zlib compression level 0..9 (default 2). */
  readonly compressionLevel?: number;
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
  private readonly nativePlugin: PinnedTlsPlugin | undefined;
  private readonly makeStatus: (code: number, message?: string) => StatusLike;
  private readonly createWebSocket: ((url: string) => WebSocket) | undefined;

  private rfb: RfbClient | null = null;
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
    this.nativePlugin = options.nativePlugin;
    this.makeStatus = options.makeStatus;
    this.createWebSocket = options.createWebSocket;
  }

  /** Attach or detach the zero-copy canvas sink (wired by `SessionController`). */
  attachDisplaySink(sink: DirectVncDisplaySink | null): void {
    this.displaySink = sink;
  }

  /** Dynamically adjust TightJPEG quality mid-session (0..9) without reconnecting. */
  setJpegQuality(quality: number): void {
    this.rfb?.setEncodings(quality);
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
      zeroCopyActive: this.displaySink !== null,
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
        // Avoid duplicate initial request before first frame arrives; skip polling once ContinuousUpdates is active.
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
    this.cleanupTransport();
    this.firstFrameReceived = false;
    this.lastRxAt = performance.now();
    this.probeSentAt = 0;
    this.lastProbeAt = 0;
    this.setState(TunnelState.CONNECTING);
    this.setUUID(`direct-vnc-${Date.now()}`);

    const canUpgradeTls =
      this.target.scheme === 'tcp' && typeof this.nativePlugin?.upgradeTcpTls === 'function';

    const rfb = new RfbClient({
      username: this.username,
      password: this.password,
      tlsUpgradeSupported: canUpgradeTls,
      ...(this.jpegQuality !== undefined ? { jpegQuality: this.jpegQuality } : {}),
      ...(this.compressionLevel !== undefined ? { compressionLevel: this.compressionLevel } : {}),
      callbacks: {
        sendBytes: (bytes) => this.enqueueOutbound(bytes),
        onReady: ({ width, height, name }) => {
          this.lastRxAt = performance.now();
          this.setState(TunnelState.OPEN);
          this.startWatchdog();
          this.oninstruction?.('size', ['0', String(width), String(height)]);
          if (name) this.oninstruction?.('name', [name]);
          this.oninstruction?.('sync', [String(Date.now()), '1']);
        },
        onFrame: (rects) => {
          this.firstFrameReceived = true;
          this.recordProbeReplyIfPending();
          this.emitFrame(rects);
        },
        onClipboard: (text) => {
          const sid = String(this.nextStreamId++);
          this.oninstruction?.('clipboard', [sid, 'text/plain']);
          if (text.length > 0) {
            this.oninstruction?.('blob', [sid, bytesToBase64(new TextEncoder().encode(text))]);
          }
          this.oninstruction?.('end', [sid]);
        },
        onDesktopName: (name) => {
          this.oninstruction?.('name', [name]);
        },
        onFence: (_flags, payload) => {
          if (payload.byteLength >= 8) {
            const sentAt = new DataView(
              payload.buffer,
              payload.byteOffset,
              payload.byteLength,
            ).getFloat64(0, false);
            const rtt = Math.max(0.5, Math.min(10_000, performance.now() - sentAt));
            this.probeSentAt = 0;
            this.lastRttMs = rtt;
            this.displaySink?.onRttSample?.(rtt);
          } else {
            this.recordProbeReplyIfPending();
          }
        },
        onTlsUpgrade: (allowSelfSigned) => {
          this.handleTlsUpgrade(rfb, allowSelfSigned);
        },
        onError: (msg, authFailed) => {
          this.closeWithStatus(
            this.makeStatus(authFailed ? Code.CLIENT_UNAUTHORIZED : Code.SERVER_ERROR, msg),
          );
        },
      },
    });
    this.rfb = rfb;

    if (this.target.scheme === 'tcp') {
      this.connectNativeTcp(rfb, tlsUpgradeCapable);
    } else {
      this.connectWebSocket(rfb);
    }
  }

  private handleTlsUpgrade(rfb: RfbClient, allowSelfSigned: boolean): void {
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

  private connectNativeTcp(rfb: RfbClient, tlsUpgradeCapable: boolean): void {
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
    const addTcpListener = plugin.addListener as unknown as (
      this: PinnedTlsPlugin,
      eventName: 'tcp',
      listener: (ev: NativeTcpEvent) => void,
    ) => Promise<PluginListenerHandle>;
    void addTcpListener
      .call(plugin, 'tcp', (ev: NativeTcpEvent) => {
        if (ev.id !== id || this.tcpId !== id) return;
        if (ev.type === 'data') {
          this.onWireActivity();
          try {
            rfb.feed(base64ToBytes(ev.data));
          } finally {
            void plugin.ackTcp?.({ id }).catch(() => undefined);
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
          return;
        }
        this.tcpListener = handle;
        return plugin.openTcp?.({
          id,
          host: this.target.host,
          port: this.target.port,
          timeoutMs: 12_000,
          ...(tlsUpgradeCapable ? { tlsUpgradeCapable: true } : {}),
        });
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

  private connectWebSocket(rfb: RfbClient): void {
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
    this.displaySink?.onRttSample?.(rtt);
  }

  private startWatchdog(): void {
    this.stopWatchdog();
    this.watchdogTimer = setInterval(() => {
      if (!this.isConnected() || !this.rfb) return;
      const now = performance.now();

      // If a probe is awaiting a reply, check unstable / dead thresholds cleanly.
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

      // Send a lightweight keepalive & RTT probe every PROBE_INTERVAL_MS.
      if (now - this.lastProbeAt >= PROBE_INTERVAL_MS) {
        this.lastProbeAt = now;
        this.probeSentAt = now;
        if (this.rfb.supportsFence) {
          const payload = new Uint8Array(8);
          new DataView(payload.buffer).setFloat64(0, now, false);
          this.rfb.sendFence(FENCE_FLAG_REQUEST, payload);
        } else if (now - this.lastRxAt >= PROBE_INTERVAL_MS) {
          // Universal 1x1 non-incremental probe works on EVERY VNC server (10 B out, ~16 B back)
          this.rfb.requestUpdate(false, 0, 0, 1, 1);
        } else {
          // Active traffic already arriving on non-Fence server: wait for quiet window before probing.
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
    // During pre-running handshake, send immediately to keep handshake RTT minimal;
    // once running, coalesce same-tick bursts (120 Hz pointer/key events) in 1 microtask.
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

  private emitFrame(rects: readonly RfbRect[]): void {
    if (this.state === TunnelState.CLOSED) return;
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
        // Zero-copy fast path directly into SafeDisplayAdapter!
        if (r.kind === 'raw' && r.width > 0 && r.height > 0) {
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
      if (r.kind === 'copy') {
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
    this.outboundQueue = [];
    this.flushScheduled = false;
    this.rfb = null;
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
