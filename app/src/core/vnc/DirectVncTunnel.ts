/**
 * DirectVncTunnel (v2.2): Guacamole `TunnelLike` implementation speaking RFB 3.8 directly to
 * a LAN/Tailscale VNC server (via native TCP `PinnedTls.openTcp` with `TCP_NODELAY`, or
 * WebSocket RFB `ws://` / `wss://`), completely bypassing Apache Guacamole (`guacd`)!
 *
 * When a `DirectVncDisplaySink` is attached (wired automatically by `SessionController` to
 * `SafeDisplayAdapter`), `Raw`/`ZRLE`/`Tight` RGBA rects blit zero-copy via `putImageData`,
 * `Tight Fill` uses `fillRect`, `CopyRect` runs GPU-to-GPU, `TightJPEG` transfers raw JPEG
 * bytes straight to the off-main-thread Web Worker (`createImageBitmap`), and `RichCursor`
 * drives OMG's 120 Hz local cursor overlay with 0 ms pointer latency.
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
  UPSTREAM_NOT_FOUND: 0x0207,
  CLIENT_UNAUTHORIZED: 0x0301,
} as const;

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
}

export interface DirectVncTunnelOptions {
  readonly target: DirectVncTarget;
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
  unstableThreshold = 1500;

  onuuid: ((uuid: string) => void) | null = null;
  onerror: ((status: StatusLike) => void) | null = null;
  onstatechange: ((state: number) => void) | null = null;
  oninstruction: ((opcode: string, args: string[]) => void) | null = null;

  private readonly target: DirectVncTarget;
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
  private displaySink: DirectVncDisplaySink | null = null;
  private nextStreamId = 1;
  private clipboardStreamId: string | null = null;
  private clipboardChunks: Uint8Array[] = [];

  constructor(options: DirectVncTunnelOptions) {
    this.target = options.target;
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

  /** Inspect live RFB encoding stats (for diagnostics & A/B benchmarks). */
  getRfbStats(): {
    readonly rawRects: number;
    readonly copyRects: number;
    readonly zrleRects: number;
    readonly tightFillRects: number;
    readonly tightJpegRects: number;
    readonly tightBasicRects: number;
    readonly cursorRects: number;
    readonly continuousUpdates: boolean;
    readonly zeroCopyActive: boolean;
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
      continuousUpdates: r?.continuousUpdatesActive ?? false,
      zeroCopyActive: this.displaySink !== null,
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
        // Closed-loop pacing when server lacks ContinuousUpdates; otherwise server streams freely.
        if (!this.rfb.continuousUpdatesActive) {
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
    this.cleanupTransport();
    this.setState(TunnelState.CONNECTING);
    this.setUUID(`direct-vnc-${Date.now()}`);

    const rfb = new RfbClient({
      password: this.password,
      ...(this.jpegQuality !== undefined ? { jpegQuality: this.jpegQuality } : {}),
      ...(this.compressionLevel !== undefined ? { compressionLevel: this.compressionLevel } : {}),
      callbacks: {
        sendBytes: (bytes) => this.writeRaw(bytes),
        onReady: ({ width, height, name }) => {
          this.setState(TunnelState.OPEN);
          this.oninstruction?.('size', ['0', String(width), String(height)]);
          if (name) this.oninstruction?.('name', [name]);
          this.oninstruction?.('sync', [String(Date.now()), '1']);
        },
        onFrame: (rects) => this.emitFrame(rects),
        onClipboard: (text) => {
          const sid = String(this.nextStreamId++);
          this.oninstruction?.('clipboard', [sid, 'text/plain']);
          if (text.length > 0) {
            this.oninstruction?.('blob', [sid, bytesToBase64(new TextEncoder().encode(text))]);
          }
          this.oninstruction?.('end', [sid]);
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
      this.connectNativeTcp(rfb);
    } else {
      this.connectWebSocket(rfb);
    }
  }

  disconnect(): void {
    this.closeWithStatus(this.makeStatus(Code.SUCCESS, 'Manually closed.'));
  }

  private connectNativeTcp(rfb: RfbClient): void {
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

  private writeRaw(bytes: Uint8Array<ArrayBuffer>): void {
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
