import type { PluginListenerHandle } from '@capacitor/core';

/**
 * The JavaScript face of the app's own native plugin `PinnedTls` (SRV-8, docs/tls.md),
 * source in `app/plugins/omg-pinned-tls`. `request` and the sockets are used **only** for
 * servers whose certificate the user pinned. `systemRequest` (iOS) carries the other REST
 * requests with the system's trust, to keep connections alive (`PooledNativeHttpClient`);
 * the WebView keeps the tunnel to unpinned servers.
 *
 * Native code accepts a TLS connection only when the SHA-256 of the leaf certificate's DER
 * is one of `pins` (host-name and chain checks are replaced by that exact match; JS binds
 * the pins to one scheme/host/port). It never follows redirects. Without pins it refuses.
 */

/** Machine-readable failure codes (`err.code` on rejections, `error` on close events). */
export type NativeTlsErrorCode =
  | 'PIN_MISMATCH' // the server presented another certificate; `der` carries it
  | 'TLS' // handshake failed for another reason
  | 'TIMEOUT'
  | 'UNREACHABLE'
  | 'BAD_REQUEST'; // invalid arguments (a bug in the caller)

export interface NativeTlsRequest {
  readonly url: string;
  readonly method: string;
  readonly headers: Readonly<Record<string, string>>;
  /** Pre-encoded body; its `Content-Type` is in `headers`. */
  readonly data?: string;
  readonly timeoutMs: number;
  /** Fingerprints (64 lower-case hex digits). Must not be empty. */
  readonly pins: readonly string[];
}

/** Connection facts native code may add to a response (iOS `URLSessionTaskMetrics`). */
export interface NativeConnectionMetrics {
  /** The request went over an already open connection (keep-alive). */
  readonly reused?: boolean;
  /** `h2`, `http/1.1`, ... */
  readonly protocol?: string;
  readonly dnsMs?: number;
  readonly connectMs?: number;
  readonly tlsMs?: number;
}

export interface NativeTlsResponse extends NativeConnectionMetrics {
  readonly status: number;
  readonly headers: Readonly<Record<string, string>>;
  /** Body as UTF-8 text ('' when empty). */
  readonly data: string;
}

/** `systemRequest`: like `NativeTlsRequest` without pins (the operating system's trust). */
export interface NativeSystemRequest {
  readonly url: string;
  readonly method: string;
  readonly headers: Readonly<Record<string, string>>;
  /** Pre-encoded body; its `Content-Type` is in `headers`. */
  readonly data?: string;
  readonly timeoutMs: number;
}

export interface NativeSocketOpen {
  /** Chosen by JS, unique per socket. Every event carries it. */
  readonly id: string;
  /** `wss://…` */
  readonly url: string;
  readonly protocols: readonly string[];
  readonly pins: readonly string[];
  readonly timeoutMs: number;
}

/**
 * Events on the `socket` listener, in order per socket.
 * - `messages`: received text frames (binary frames are decoded as UTF-8; Guacamole sends
 *   text only). Native sends no further `messages` for that socket until JS calls `ack`,
 *   and stops reading from the network while too much is waiting (backpressure).
 * - `close`: always the last event. `error` is set when the connection failed rather than
 *   being closed by either side; such a close is never reported with code 1000.
 */
export type NativeSocketEvent =
  | { readonly id: string; readonly type: 'open'; readonly protocol?: string }
  | {
      readonly id: string;
      readonly type: 'messages';
      readonly messages?: readonly string[];
      /** Opt-6: single concatenated Guacamole instruction payload (self-delimiting by `;`). */
      readonly payload?: string;
    }
  | {
      readonly id: string;
      readonly type: 'close';
      readonly code: number;
      readonly reason: string;
      readonly error?: NativeTlsErrorCode;
      /** With `PIN_MISMATCH`: the presented leaf certificate, base64 DER. */
      readonly der?: string;
    };

export type NativeTcpEvent =
  | { readonly id: string; readonly type: 'open' }
  | { readonly id: string; readonly type: 'data'; readonly data: string }
  | { readonly id: string; readonly type: 'close'; readonly error?: string };

export interface DiscoveredVncHost {
  readonly name: string;
  readonly host: string;
  readonly port: number;
}

export interface OpenTcpResult {
  /** Ephemeral local loopback binary WebSocket URL (`ws://127.0.0.1:<port>/rfb`) when `loopback: true` is supported. */
  readonly wsUrl?: string;
  /** Single-use 256-bit hex token passed via WebSocket subprotocol `omg.<wsToken>` (never in URL). */
  readonly wsToken?: string;
}

export interface PinnedTlsPlugin {
  /**
   * Connects to the URL's host and port, completes as much of a TLS handshake as needed to
   * read the server's leaf certificate, and aborts the handshake. No HTTP request and no
   * application data is ever sent. Resolves with the certificate as base64 DER.
   */
  inspect(options: { url: string; timeoutMs: number }): Promise<{ der: string }>;
  request(options: NativeTlsRequest): Promise<NativeTlsResponse>;
  /**
   * iOS: an http(s) request with the operating system's trust, on one long-lived URLSession
   * per origin (connections are reused), never following a redirect. Android and native
   * builds from before 1.0.1 reject with `UNIMPLEMENTED` (Capacitor's code).
   */
  systemRequest(options: NativeSystemRequest): Promise<NativeTlsResponse>;
  openSocket(options: NativeSocketOpen): Promise<void>;
  /** Sends each message as its own text frame, in order. */
  send(options: { id: string; messages: readonly string[] }): Promise<void>;
  /** The last `messages` event for this socket has been processed. */
  ack(options: { id: string }): Promise<void>;
  closeSocket(options: { id: string; code: number; reason: string }): Promise<void>;
  /** v2.1–v2.4 Direct LAN VNC: native raw TCP socket with TCP_NODELAY (bypasses guacd). */
  openTcp?(options: {
    id: string;
    host: string;
    port: number;
    timeoutMs: number;
    tlsUpgradeCapable?: boolean;
    /** Opt-9 (v2.4): bind a single-use authenticated `127.0.0.1` binary WebSocket proxy straight to this TCP socket. */
    loopback?: boolean;
  }): Promise<OpenTcpResult | undefined>;
  sendTcp?(options: { id: string; data: string }): Promise<void>;
  ackTcp?(options: { id: string }): Promise<void>;
  upgradeTcpTls?(options: { id: string; host: string; allowSelfSigned?: boolean }): Promise<void>;
  closeTcp?(options: { id: string }): Promise<void>;
  /** v2.3 Wake-on-LAN: broadcasts a 102-byte UDP magic packet on the local network. */
  sendWol?(options: { mac: string; broadcast?: string; port?: number }): Promise<void>;
  /** v2.3 LAN VNC Discovery: browses local `_rfb._tcp` services via Bonjour/NSD. */
  discoverVncHosts?(options?: {
    timeoutMs?: number;
  }): Promise<{ readonly hosts: readonly DiscoveredVncHost[] }>;
  addListener(
    eventName: 'socket',
    listener: (event: NativeSocketEvent) => void,
  ): Promise<PluginListenerHandle>;
}

/** Error code of a plugin rejection, if it is one of ours. */
export function nativeErrorCode(err: unknown): NativeTlsErrorCode | undefined {
  const code = (err as { code?: unknown } | null)?.code;
  switch (code) {
    case 'PIN_MISMATCH':
    case 'TLS':
    case 'TIMEOUT':
    case 'UNREACHABLE':
    case 'BAD_REQUEST':
      return code;
    default:
      return undefined;
  }
}

/** The presented certificate (base64 DER) attached to a `PIN_MISMATCH` rejection. */
export function nativeErrorDer(err: unknown): string | undefined {
  const data = (err as { data?: unknown } | null)?.data;
  const der = (data as { der?: unknown } | null | undefined)?.der;
  return typeof der === 'string' && der.length > 0 ? der : undefined;
}
