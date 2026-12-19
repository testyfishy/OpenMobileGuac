/**
 * FastWebSocketTunnel (v2 Opt-1): drop-in high-throughput replacement for vendored
 * `Guacamole.WebSocketTunnel` (`Tunnel.js`) for unpinned `ws://` and system-trusted `wss://`
 * connections (including direct LAN / Telnet / reverse-proxied Guacamole servers).
 *
 * Three concrete wins over vendored `Guacamole.WebSocketTunnel`:
 * 1. **Zero-regex streaming parser**: uses `FastGuacParser` + `fastToInstruction` instead of
 *    `Guacamole.Parser` (`str.substring()` + per-element surrogate regex `.match()` on every
 *    6 KB Base64 `blob` chunk).
 * 2. **Zero per-message timer thrash**: replaces 3x `clearTimeout` + 3x `setTimeout` on EVERY
 *    inbound WebSocket frame with an O(1) `lastActivityMs = Date.now()` timestamp write and a
 *    single 500 ms interval watchdog (identical timeout/unstable/ping thresholds).
 * 3. **Microtask outbound instruction coalescing**: joins same-tick outbound instructions
 *    (e.g., modifier key + keydown + keyup or mouse move + sync ACK) into a single WebSocket
 *    text frame (Guacamole instructions are self-delimiting by `;`), cutting kernel syscalls
 *    and WS frame overhead while flushing synchronously on `disconnect()`.
 */

import { createFastGuacParser, fastToInstruction } from './FastGuacParser.ts';
import type { GuacamoleProtocolDeps } from './NativeBridgeTunnel.ts';
import {
  INTERNAL_DATA_OPCODE,
  TunnelState,
  type StatusLike,
  type TunnelLike,
} from './TunnelLike.ts';

const Code = {
  SUCCESS: 0x0000,
  SERVER_ERROR: 0x0200,
  UPSTREAM_TIMEOUT: 0x0202,
  UPSTREAM_NOT_FOUND: 0x0207,
} as const;

/** Same 500 ms cadence as vendored `Guacamole.WebSocketTunnel.PING_FREQUENCY`. */
const PING_FREQUENCY_MS = 500;
/** Watchdog tick granularity (ms). */
const WATCHDOG_INTERVAL_MS = 250;

/** Minimal WebSocket surface needed by `FastWebSocketTunnel` (allows deterministic mock injection). */
export interface WebSocketLike {
  readonly readyState: number;
  binaryType: string;
  onopen: ((ev: unknown) => void) | null;
  onmessage: ((ev: { readonly data: unknown }) => void) | null;
  onclose: ((ev: { readonly code: number; readonly reason: string }) => void) | null;
  onerror: ((ev: unknown) => void) | null;
  send(data: string): void;
  close(code?: number, reason?: string): void;
}

const WS_OPEN = 1;

export interface FastWebSocketTunnelOptions {
  /** Absolute `ws://` or `wss://` URL (typically ending in `/websocket-tunnel`). */
  readonly url: string;
  /** Protocol status helpers (`fromWebSocketCode`, `makeStatus`) and optional overrides. */
  readonly deps: GuacamoleProtocolDeps;
  /** Coalesce same-tick outbound instructions into a single WebSocket text frame. Default true. */
  readonly coalesceOutbound?: boolean;
  /** Injectable WebSocket constructor for unit tests and A/B benchmarks. */
  readonly createSocket?: (url: string, protocol: string) => WebSocketLike;
  /** Injectable clock for deterministic tests. Default `Date.now`. */
  readonly now?: () => number;
}

/**
 * High-speed WebSocket Guacamole tunnel matching `Guacamole.WebSocketTunnel` 1.6.0 state
 * machine, UUID handling, close-reason status mapping, and ping/unstable/receive timeouts.
 */
export class FastWebSocketTunnel implements TunnelLike {
  state: number = TunnelState.CLOSED;
  uuid: string | null = null;
  receiveTimeout = 15000;
  unstableThreshold = 1500;

  onuuid: ((uuid: string) => void) | null = null;
  onerror: ((status: StatusLike) => void) | null = null;
  onstatechange: ((state: number) => void) | null = null;
  oninstruction: ((opcode: string, args: string[]) => void) | null = null;

  private readonly url: string;
  private readonly deps: GuacamoleProtocolDeps;
  private readonly coalesceOutbound: boolean;
  private readonly createSocket: (url: string, protocol: string) => WebSocketLike;
  private readonly now: () => number;

  private socket: WebSocketLike | null = null;
  private watchdog: ReturnType<typeof setInterval> | null = null;
  private lastActivityMs = 0;
  private lastSentPingMs = 0;
  private outbox: string[] = [];
  private flushScheduled = false;
  private connectGen = 0;

  /** Telemetry counters useful for diagnostics and A/B verification. */
  sentFrames = 0;
  sentInstructions = 0;
  receivedFrames = 0;

  constructor(options: FastWebSocketTunnelOptions) {
    this.url = options.url;
    this.deps = options.deps;
    this.coalesceOutbound = options.coalesceOutbound ?? true;
    this.createSocket =
      options.createSocket ??
      ((wsUrl, protocol) => new WebSocket(wsUrl, protocol) as unknown as WebSocketLike);
    this.now = options.now ?? (() => Date.now());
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
    if (!this.isConnected() || elements.length === 0 || !this.socket) return;
    const encode = this.deps.toInstruction ?? fastToInstruction;
    const wire = encode(elements);
    this.sentInstructions++;

    if (!this.coalesceOutbound) {
      if (this.socket.readyState === WS_OPEN) {
        this.socket.send(wire);
        this.sentFrames++;
      }
      return;
    }

    this.outbox.push(wire);
    if (!this.flushScheduled) {
      this.flushScheduled = true;
      const gen = this.connectGen;
      queueMicrotask(() => {
        if (this.connectGen !== gen) return;
        this.flushOutboxSync();
      });
    }
  }

  connect(data?: string): void {
    this.stopWatchdog();
    this.detachSocket();
    this.connectGen++;
    const gen = this.connectGen;

    this.uuid = null;
    this.outbox = [];
    this.flushScheduled = false;
    this.lastSentPingMs = 0;
    this.lastActivityMs = this.now();
    this.setState(TunnelState.CONNECTING);

    const parser = this.deps.createParser ? this.deps.createParser() : createFastGuacParser();
    parser.oninstruction = (opcode, args) => {
      if (this.connectGen !== gen) return;
      if (this.uuid === null) {
        if (opcode === INTERNAL_DATA_OPCODE && args.length === 1) {
          this.setUUID(args[0] ?? '');
        }
        this.setState(TunnelState.OPEN);
      }
      if (opcode !== INTERNAL_DATA_OPCODE) {
        this.oninstruction?.(opcode, args);
      }
    };

    const wsUrl = data && data.length > 0 ? `${this.url}?${data}` : this.url;
    let ws: WebSocketLike;
    try {
      ws = this.createSocket(wsUrl, 'guacamole');
    } catch (err) {
      this.closeTunnel(
        this.deps.makeStatus(
          Code.UPSTREAM_NOT_FOUND,
          err instanceof Error ? err.message : 'WebSocket open failed',
        ),
      );
      return;
    }
    this.socket = ws;

    ws.onopen = () => {
      if (this.connectGen !== gen) return;
      this.lastActivityMs = this.now();
      this.startWatchdog(gen);
    };

    ws.onmessage = (event) => {
      if (this.connectGen !== gen) return;
      this.receivedFrames++;
      this.lastActivityMs = this.now();
      if (this.state === TunnelState.UNSTABLE) {
        this.setState(TunnelState.OPEN);
      }
      const raw = event.data;
      try {
        if (typeof raw === 'string') {
          parser.receive(raw);
        } else if (raw instanceof ArrayBuffer) {
          const text = new TextDecoder('utf-8').decode(new Uint8Array(raw));
          parser.receive(text);
        } else if (ArrayBuffer.isView(raw)) {
          const text = new TextDecoder('utf-8').decode(
            new Uint8Array(raw.buffer, raw.byteOffset, raw.byteLength),
          );
          parser.receive(text);
        }
      } catch (err) {
        this.closeTunnel(
          this.deps.makeStatus(Code.SERVER_ERROR, err instanceof Error ? err.message : ''),
        );
      }
    };

    ws.onclose = (event) => {
      if (this.connectGen !== gen) return;
      if (event.reason) {
        const parsed = parseInt(event.reason, 10);
        this.closeTunnel(
          this.deps.makeStatus(Number.isFinite(parsed) ? parsed : Code.SERVER_ERROR, event.reason),
        );
      } else if (event.code) {
        this.closeTunnel(this.deps.makeStatus(this.deps.fromWebSocketCode(event.code)));
      } else {
        this.closeTunnel(this.deps.makeStatus(Code.UPSTREAM_NOT_FOUND));
      }
    };

    ws.onerror = () => {
      // Browsers always follow `onerror` with `onclose`; let `onclose` report the status code.
    };

    // Start watchdog immediately so connect-phase receiveTimeout matches Guacamole.WebSocketTunnel.
    this.startWatchdog(gen);
  }

  disconnect(): void {
    this.closeTunnel(this.deps.makeStatus(Code.SUCCESS, 'Manually closed.'));
  }

  private flushOutboxSync(): void {
    this.flushScheduled = false;
    if (this.outbox.length === 0) return;
    const ws = this.socket;
    const batch = this.outbox.length === 1 ? (this.outbox[0] ?? '') : this.outbox.join('');
    this.outbox.length = 0;
    if (ws && ws.readyState === WS_OPEN && batch.length > 0) {
      ws.send(batch);
      this.sentFrames++;
    }
  }

  private closeTunnel(status: StatusLike): void {
    this.stopWatchdog();
    if (this.state === TunnelState.CLOSED) return;
    if (status.code === Code.SUCCESS) {
      // Flush any queued key-up / mouse-up / `disconnect` instructions before closing.
      this.flushOutboxSync();
    } else {
      this.outbox.length = 0;
      this.flushScheduled = false;
      this.onerror?.(status);
    }
    this.setState(TunnelState.CLOSED);
    this.detachSocket();
  }

  private detachSocket(): void {
    const ws = this.socket;
    this.socket = null;
    if (!ws) return;
    ws.onopen = null;
    ws.onmessage = null;
    ws.onclose = null;
    ws.onerror = null;
    try {
      ws.close(1000);
    } catch {
      // Socket may already be closed or closing.
    }
  }

  private startWatchdog(gen: number): void {
    if (this.watchdog !== null) return;
    this.watchdog = setInterval(() => {
      if (this.connectGen !== gen || this.state === TunnelState.CLOSED) {
        this.stopWatchdog();
        return;
      }
      const now = this.now();
      const idleMs = now - this.lastActivityMs;
      if (idleMs >= this.receiveTimeout) {
        this.closeTunnel(this.deps.makeStatus(Code.UPSTREAM_TIMEOUT, 'Server timeout.'));
        return;
      }
      if (this.state === TunnelState.OPEN && idleMs >= this.unstableThreshold) {
        this.setState(TunnelState.UNSTABLE);
      }
      if (this.isConnected() && now - this.lastSentPingMs >= PING_FREQUENCY_MS) {
        this.lastSentPingMs = now;
        this.sendMessage(INTERNAL_DATA_OPCODE, 'ping', now);
      }
    }, WATCHDOG_INTERVAL_MS);
  }

  private stopWatchdog(): void {
    if (this.watchdog !== null) {
      clearInterval(this.watchdog);
      this.watchdog = null;
    }
  }
}
