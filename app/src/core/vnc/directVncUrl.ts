/**
 * Direct LAN VNC target parser & bookmark model (v2.1).
 *
 * Accepts:
 * - `192.168.1.50` or `192.168.1.50:5900` or `192.168.1.50:1` (VNC display number `:0`..`:99` -> `5900 + N`)
 * - `vnc://192.168.1.50:5900` (native raw TCP RFB socket with TCP_NODELAY)
 * - `ws://192.168.1.50:6080` or `wss://host:6080/websockify` (WebSocket RFB)
 */

export type DirectVncScheme = 'tcp' | 'ws' | 'wss';

export interface DirectVncTarget {
  readonly scheme: DirectVncScheme;
  readonly host: string;
  readonly port: number;
  /** Full WebSocket URL when `scheme` is `ws` or `wss`; canonical `vnc://host:port` for TCP. */
  readonly url: string;
}

export interface DirectVncBookmark {
  readonly id: string;
  readonly name: string;
  readonly address: string;
  /** Optional username for macOS Screen Sharing (ARD) or VeNCrypt Plain auth. */
  readonly username?: string;
  /** Optional MAC address (`AA:BB:CC:DD:EE:FF`) for Wake-on-LAN magic packets. */
  readonly macAddress?: string;
  /** True when the user opted to store this bookmark's VNC password in Keychain/Keystore. */
  readonly hasSavedPassword?: boolean;
}

export const DIRECT_VNC_SERVER_ID = '__direct_vnc__';

export function isDirectVncServerId(id: string): boolean {
  return id === DIRECT_VNC_SERVER_ID;
}

export function parseDirectVncTarget(input: string): DirectVncTarget | null {
  const trimmed = input.trim();
  if (!trimmed) return null;

  if (/^wss?:\/\//i.test(trimmed)) {
    try {
      const u = new URL(trimmed);
      if (!u.hostname) return null;
      const scheme: DirectVncScheme = u.protocol.toLowerCase() === 'wss:' ? 'wss' : 'ws';
      const port = u.port ? Number(u.port) : scheme === 'wss' ? 443 : 80;
      if (!Number.isInteger(port) || port < 1 || port > 65535) return null;
      return { scheme, host: u.hostname, port, url: u.toString() };
    } catch {
      return null;
    }
  }

  const stripped = trimmed.replace(/^vnc:\/\//i, '').replace(/\/.*$/, '');
  if (!stripped) return null;

  let host: string;
  let port = 5900;

  if (stripped.startsWith('[')) {
    const close = stripped.indexOf(']');
    if (close < 2) return null;
    host = stripped.slice(1, close);
    const rest = stripped.slice(close + 1);
    if (rest.startsWith(':')) {
      const rawPort = Number(rest.slice(1));
      if (!Number.isInteger(rawPort) || rawPort < 0 || rawPort > 65535) return null;
      port = rawPort < 100 ? 5900 + rawPort : rawPort;
    } else if (rest.length > 0) {
      return null;
    }
  } else {
    const colon = stripped.lastIndexOf(':');
    if (colon > 0) {
      host = stripped.slice(0, colon);
      const rawPort = Number(stripped.slice(colon + 1));
      if (!Number.isInteger(rawPort) || rawPort < 0 || rawPort > 65535) return null;
      port = rawPort < 100 ? 5900 + rawPort : rawPort;
    } else {
      host = stripped;
    }
  }

  if (!host || /\s/.test(host)) return null;
  const hostFmt = host.includes(':') ? `[${host}]` : host;
  return {
    scheme: 'tcp',
    host,
    port,
    url: `vnc://${hostFmt}:${port}`,
  };
}
