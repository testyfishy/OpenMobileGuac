/**
 * DirectVncTunnel (v2.1): Guacamole `TunnelLike` implementation speaking RFB 3.8 directly to
 * a LAN VNC server (via native TCP `PinnedTls.openTcp` with `TCP_NODELAY`, or WebSocket RFB
 * `ws://` / `wss://`), completely bypassing Apache Guacamole (`guacd`)!
 *
 * Because it implements `TunnelLike`, the entire OMG SessionController, SafeDisplayAdapter,
 * iPad Air 13" / iPhone Duo layouts, trackpad, keyboard, and Live Telemetry HUD work identically
 * with zero UI duplication.
 */

import type { PluginListenerHandle } from '@capacitor/core';
import { base64ToBytes, bytesToBase64 } from '../../session/transfer/savedFiles.ts';
import type { NativeTcpEvent, PinnedTlsPlugin } from '../tls/plugin.ts';
import { TunnelState, type StatusLike, type TunnelLike } from '../transport/TunnelLike.ts';
import type { DirectVncTarget } from './directVncUrl.ts';
import { encodeBgraToBmp, RfbClient, type RfbRect } from './RfbProtocol.ts';

const Code = {
  SUCCESS: 0x0000,
  SERVER_ERROR: 0x0200,
  UPSTREAM_NOT_FOUND: 0x0207,
  CLIENT_UNAUTHORIZED: 0x0301,
} as const;

export interface DirectVncTunnelOptions {
  readonly target: DirectVncTarget;
  readonly password?: string;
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
  private readonly nativePlugin: PinnedTlsPlugin | undefined;
  private readonly makeStatus: (code: number, message?: string) => StatusLike;
  private readonly createWebSocket: ((url: string) => WebSocket) | undefined;

  private rfb: RfbClient | null = null;
  private ws: WebSocket | null = null;
  private tcpId: string | null = null;
  private tcpListener: PluginListenerHandle | null = null;
  private nextStreamId = 1;
  private clipboardStreamId: string | null = null;
  private clipboardChunks: Uint8Array[] = [];

  constructor(options: DirectVncTunnelOptions) {
    this.target = options.target;
    this.password = options.password ?? '';
    this.nativePlugin = options.nativePlugin;
    this.makeStatus = options.makeStatus;
    this.createWebSocket = options.createWebSocket;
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
        // Closed-loop pacing: ask VNC server for the next incremental update right after presenting!
        this.rfb.requestUpdate(true);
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
            // ignore bad base64
          }
        }
        return;
      }
      case 'end': {
        if (
          this.clipboardStreamId !== null &&
          String(elements[1] ?? '') === this.clipboardStreamId
        ) {
          let total = 0;
          for (const c of this.clipboardChunks) total += c.byteLength;
          const all = new Uint8Array(total);
          let pos = 0;
          for (const c of this.clipboardChunks) {
            all.set(c, pos);
            pos += c.byteLength;
          }
          this.clipboardStreamId = null;
          this.clipboardChunks = [];
          this.rfb.sendClipboard(new TextDecoder('utf-8').decode(all));
        }
        return;
      }
      case 'disconnect': {
        this.disconnect();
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
      .catch((err) => {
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
    for (const r of rects) {
      if (r.kind === 'desktopSize') {
        this.oninstruction?.('size', ['0', String(r.width), String(r.height)]);
      } else if (r.kind === 'copy') {
        // Guacamole `copy`: srcLayer, srcX, srcY, w, h, mask (12 = SRC_OVER), dstLayer, dstX, dstY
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
      } else if (r.kind === 'raw' && r.width > 0 && r.height > 0) {
        const sid = String(this.nextStreamId++);
        const bmp = encodeBgraToBmp(r.bgra, r.width, r.height);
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
