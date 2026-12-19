/**
 * Pure TypeScript RFB 3.8 (RFC 6143) binary wire protocol state machine (v2.1 Direct VNC).
 *
 * Handles arbitrary TCP/WebSocket chunk fragmentation, RFB 3.3/3.7/3.8 handshake, None (1)
 * and VNC Auth DES (2) security, ServerInit, SetPixelFormat (32-bit BGRA little-endian for
 * zero-swizzle BMP output!), SetEncodings (CopyRect, Raw, DesktopSize, ExtendedDesktopSize,
 * LastRect), FramebufferUpdate decoding, ServerCutText, and outbound Pointer/Key/Resize/Clipboard.
 */

import { vncDesEncryptChallenge } from './vncDes.ts';

export const RFB_ENCODING = {
  RAW: 0,
  COPY_RECT: 1,
  DESKTOP_SIZE: -223,
  LAST_RECT: -224,
  EXTENDED_DESKTOP_SIZE: -308,
} as const;

export const RFB_SECURITY = {
  INVALID: 0,
  NONE: 1,
  VNC_AUTH: 2,
} as const;

export interface RfbRawRect {
  readonly kind: 'raw';
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
  /** 32-bit BGRA little-endian pixels (`width * height * 4` bytes, matches BMP directly). */
  readonly bgra: Uint8Array<ArrayBuffer>;
}

export interface RfbCopyRect {
  readonly kind: 'copy';
  readonly srcX: number;
  readonly srcY: number;
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
}

export interface RfbDesktopSize {
  readonly kind: 'desktopSize';
  readonly width: number;
  readonly height: number;
  readonly extended: boolean;
}

export type RfbRect = RfbRawRect | RfbCopyRect | RfbDesktopSize;

export interface RfbCallbacks {
  readonly sendBytes: (bytes: Uint8Array<ArrayBuffer>) => void;
  readonly onReady: (info: {
    readonly width: number;
    readonly height: number;
    readonly name: string;
  }) => void;
  readonly onFrame: (rects: readonly RfbRect[]) => void;
  readonly onClipboard: (text: string) => void;
  readonly onError: (message: string, authFailed?: boolean) => void;
}

type RfbState =
  | 'version'
  | 'securityTypes'
  | 'securityType33'
  | 'securityReasonLen'
  | 'securityReason'
  | 'vncChallenge'
  | 'securityResult'
  | 'serverInit'
  | 'serverInitName'
  | 'running'
  | 'error';

const MAX_BUFFER_BYTES = 32 * 1024 * 1024;
const MAX_RECT_PIXELS = 4096 * 4096;

/**
 * Encodes a 32-bit BGRA pixel rectangle into a valid uncompressed Windows DIB/BMP image
 * (`image/bmp`) in O(N) time with zero compression CPU cost. Native `createImageBitmap` on
 * iOS WKWebView, Chrome, and Safari decodes 32-bit top-down BMP directly in C++.
 */
export function encodeBgraToBmp(
  bgra: Uint8Array,
  width: number,
  height: number,
): Uint8Array<ArrayBuffer> {
  const pixelBytes = width * height * 4;
  const total = 54 + pixelBytes;
  const out = new Uint8Array(total);
  const dv = new DataView(out.buffer);
  // BITMAPFILEHEADER (14 bytes)
  out[0] = 0x42; // 'B'
  out[1] = 0x4d; // 'M'
  dv.setUint32(2, total, true);
  dv.setUint32(10, 54, true); // pixel array offset
  // BITMAPINFOHEADER (40 bytes)
  dv.setUint32(14, 40, true);
  dv.setInt32(18, width, true);
  // Negative height = top-down DIB (row 0 is top, no vertical flip needed!).
  dv.setInt32(22, -height, true);
  dv.setUint16(26, 1, true); // planes
  dv.setUint16(28, 32, true); // 32 bpp BGRA
  dv.setUint32(30, 0, true); // BI_RGB (uncompressed)
  dv.setUint32(34, pixelBytes, true);
  // Copy BGRA pixels and ensure opaque alpha=0xff so VNC unused padding byte stays visible.
  out.set(bgra.subarray(0, pixelBytes), 54);
  for (let i = 57; i < total; i += 4) out[i] = 0xff;
  return out;
}

export class RfbClient {
  private readonly password: string;
  private readonly cb: RfbCallbacks;

  private buf = new Uint8Array(0);
  private offset = 0;
  private state: RfbState = 'version';
  private minorVersion = 8;
  private reasonLen = 0;
  private pendingNameLen = 0;
  private width = 0;
  private height = 0;
  private extendedDesktopSize = false;
  private lastScreenId = 0;

  // FramebufferUpdate incremental parse state
  private inFrame = false;
  private remainingRects = 0;
  private currentFrameRects: RfbRect[] = [];

  constructor(options: { readonly password?: string; readonly callbacks: RfbCallbacks }) {
    this.password = options.password ?? '';
    this.cb = options.callbacks;
  }

  get framebufferWidth(): number {
    return this.width;
  }

  get framebufferHeight(): number {
    return this.height;
  }

  get supportsExtendedDesktopSize(): boolean {
    return this.extendedDesktopSize;
  }

  feed(chunk: Uint8Array): void {
    if (this.state === 'error' || chunk.byteLength === 0) return;
    this.append(chunk);
    this.drain();
    this.compact();
  }

  requestUpdate(incremental: boolean, x = 0, y = 0, w = this.width, h = this.height): void {
    if (this.state !== 'running' || w <= 0 || h <= 0) return;
    const msg = new Uint8Array(10);
    const dv = new DataView(msg.buffer);
    msg[0] = 3; // FramebufferUpdateRequest
    msg[1] = incremental ? 1 : 0;
    dv.setUint16(2, x, false);
    dv.setUint16(4, y, false);
    dv.setUint16(6, w, false);
    dv.setUint16(8, h, false);
    this.cb.sendBytes(msg);
  }

  sendPointerEvent(x: number, y: number, buttonMask: number): void {
    if (this.state !== 'running') return;
    const msg = new Uint8Array(6);
    const dv = new DataView(msg.buffer);
    msg[0] = 5; // PointerEvent
    msg[1] = buttonMask & 0xff;
    dv.setUint16(2, Math.max(0, Math.min(65535, Math.round(x))), false);
    dv.setUint16(4, Math.max(0, Math.min(65535, Math.round(y))), false);
    this.cb.sendBytes(msg);
  }

  sendKeyEvent(keysym: number, pressed: boolean): void {
    if (this.state !== 'running') return;
    const msg = new Uint8Array(8);
    const dv = new DataView(msg.buffer);
    msg[0] = 4; // KeyEvent
    msg[1] = pressed ? 1 : 0;
    dv.setUint32(4, keysym >>> 0, false);
    this.cb.sendBytes(msg);
  }

  sendClipboard(text: string): void {
    if (this.state !== 'running') return;
    // RFC 6143 §7.5.6 ClientCutText uses ISO-8859-1 bytes.
    const bytes = new Uint8Array(text.length);
    for (let i = 0; i < text.length; i++) {
      const c = text.charCodeAt(i);
      bytes[i] = c <= 0xff ? c : 0x3f;
    }
    const msg = new Uint8Array(8 + bytes.length);
    const dv = new DataView(msg.buffer);
    msg[0] = 6; // ClientCutText
    dv.setUint32(4, bytes.length, false);
    msg.set(bytes, 8);
    this.cb.sendBytes(msg);
  }

  sendSetDesktopSize(width: number, height: number): void {
    if (this.state !== 'running' || !this.extendedDesktopSize) return;
    const w = Math.max(64, Math.min(8192, Math.round(width)));
    const h = Math.max(64, Math.min(8192, Math.round(height)));
    const msg = new Uint8Array(24);
    const dv = new DataView(msg.buffer);
    msg[0] = 251; // SetDesktopSize
    dv.setUint16(2, w, false);
    dv.setUint16(4, h, false);
    msg[6] = 1; // number of screens
    dv.setUint32(8, this.lastScreenId, false);
    dv.setUint16(12, 0, false);
    dv.setUint16(14, 0, false);
    dv.setUint16(16, w, false);
    dv.setUint16(18, h, false);
    dv.setUint32(20, 0, false);
    this.cb.sendBytes(msg);
  }

  private avail(): number {
    return this.buf.byteLength - this.offset;
  }

  private append(chunk: Uint8Array): void {
    const unread = this.avail();
    if (unread + chunk.byteLength > MAX_BUFFER_BYTES) {
      this.fail('RFB receive buffer limit exceeded');
      return;
    }
    const next = new Uint8Array(unread + chunk.byteLength);
    if (unread > 0) next.set(this.buf.subarray(this.offset), 0);
    next.set(chunk, unread);
    this.buf = next;
    this.offset = 0;
  }

  private compact(): void {
    if (this.offset === 0) return;
    if (this.offset >= this.buf.byteLength) {
      this.buf = new Uint8Array(0);
      this.offset = 0;
    } else if (this.offset > 65536) {
      this.buf = this.buf.slice(this.offset);
      this.offset = 0;
    }
  }

  private view(): DataView {
    return new DataView(this.buf.buffer, this.buf.byteOffset + this.offset, this.avail());
  }

  private fail(message: string, authFailed = false): void {
    if (this.state === 'error') return;
    this.state = 'error';
    this.cb.onError(message, authFailed);
  }

  private drain(): void {
    while (this.state !== 'error') {
      switch (this.state) {
        case 'version': {
          if (this.avail() < 12) return;
          const ver = new TextDecoder('ascii').decode(
            this.buf.subarray(this.offset, this.offset + 12),
          );
          this.offset += 12;
          const match = /^RFB (\d{3})\.(\d{3})\n$/.exec(ver);
          if (!match) {
            this.fail(`Invalid RFB server banner: ${ver.slice(0, 12)}`);
            return;
          }
          const minor = Number(match[2]);
          this.minorVersion = minor >= 8 ? 8 : minor >= 7 ? 7 : 3;
          const reply = `RFB 003.00${this.minorVersion}\n`;
          this.cb.sendBytes(new TextEncoder().encode(reply) as Uint8Array<ArrayBuffer>);
          this.state = this.minorVersion === 3 ? 'securityType33' : 'securityTypes';
          continue;
        }

        case 'securityType33': {
          if (this.avail() < 4) return;
          const sec = this.view().getUint32(0, false);
          this.offset += 4;
          if (sec === RFB_SECURITY.INVALID) {
            this.state = 'securityReasonLen';
          } else if (sec === RFB_SECURITY.NONE) {
            this.sendClientInit();
            this.state = 'serverInit';
          } else if (sec === RFB_SECURITY.VNC_AUTH) {
            this.state = 'vncChallenge';
          } else {
            this.fail(`Unsupported RFB 3.3 security type ${sec}`);
            return;
          }
          continue;
        }

        case 'securityTypes': {
          if (this.avail() < 1) return;
          const count = this.buf[this.offset] ?? 0;
          if (count === 0) {
            this.offset += 1;
            this.state = 'securityReasonLen';
            continue;
          }
          if (this.avail() < 1 + count) return;
          const types = this.buf.subarray(this.offset + 1, this.offset + 1 + count);
          this.offset += 1 + count;
          const hasNone = types.includes(RFB_SECURITY.NONE);
          const hasVnc = types.includes(RFB_SECURITY.VNC_AUTH);
          if (hasNone && (!this.password || !hasVnc)) {
            this.cb.sendBytes(new Uint8Array([RFB_SECURITY.NONE]));
            if (this.minorVersion >= 8) {
              this.state = 'securityResult';
            } else {
              this.sendClientInit();
              this.state = 'serverInit';
            }
          } else if (hasVnc) {
            this.cb.sendBytes(new Uint8Array([RFB_SECURITY.VNC_AUTH]));
            this.state = 'vncChallenge';
          } else {
            this.fail(`Server requires unsupported VNC security type(s): ${[...types].join(', ')}`);
            return;
          }
          continue;
        }

        case 'securityReasonLen': {
          if (this.avail() < 4) return;
          this.reasonLen = Math.min(4096, this.view().getUint32(0, false));
          this.offset += 4;
          this.state = 'securityReason';
          continue;
        }

        case 'securityReason': {
          if (this.avail() < this.reasonLen) return;
          const reason = new TextDecoder('utf-8').decode(
            this.buf.subarray(this.offset, this.offset + this.reasonLen),
          );
          this.offset += this.reasonLen;
          this.fail(reason || 'VNC server rejected connection', true);
          return;
        }

        case 'vncChallenge': {
          if (this.avail() < 16) return;
          const challenge = this.buf.slice(this.offset, this.offset + 16);
          this.offset += 16;
          const encrypted = vncDesEncryptChallenge(challenge, this.password);
          this.cb.sendBytes(encrypted);
          this.state = 'securityResult';
          continue;
        }

        case 'securityResult': {
          if (this.avail() < 4) return;
          const res = this.view().getUint32(0, false);
          this.offset += 4;
          if (res !== 0) {
            if (this.minorVersion >= 8 && this.avail() >= 4) {
              this.state = 'securityReasonLen';
              continue;
            }
            this.fail('VNC authentication failed (check password)', true);
            return;
          }
          this.sendClientInit();
          this.state = 'serverInit';
          continue;
        }

        case 'serverInit': {
          if (this.avail() < 24) return;
          const dv = this.view();
          this.width = dv.getUint16(0, false);
          this.height = dv.getUint16(2, false);
          this.pendingNameLen = Math.min(4096, dv.getUint32(20, false));
          this.offset += 24;
          this.state = 'serverInitName';
          continue;
        }

        case 'serverInitName': {
          if (this.avail() < this.pendingNameLen) return;
          const name = new TextDecoder('utf-8').decode(
            this.buf.subarray(this.offset, this.offset + this.pendingNameLen),
          );
          this.offset += this.pendingNameLen;
          this.state = 'running';
          this.sendPixelFormatAndEncodings();
          this.cb.onReady({ width: this.width, height: this.height, name });
          this.requestUpdate(false);
          continue;
        }

        case 'running': {
          if (!this.drainRunningMessage()) return;
          continue;
        }
      }
    }
  }

  private sendClientInit(): void {
    // Shared = 1 so we don't kick existing desktop sessions.
    this.cb.sendBytes(new Uint8Array([1]));
  }

  private sendPixelFormatAndEncodings(): void {
    // SetPixelFormat: 32 bpp, depth 24, little-endian BGRA (blue=0, green=8, red=16)
    // matches Windows DIB/BMP byte order directly for zero-swizzle encoding!
    const pf = new Uint8Array(20);
    const dv = new DataView(pf.buffer);
    pf[0] = 0; // SetPixelFormat
    pf[4] = 32; // bits-per-pixel
    pf[5] = 24; // depth
    pf[6] = 0; // big-endian-flag = 0 (little endian)
    pf[7] = 1; // true-colour-flag = 1
    dv.setUint16(8, 255, false); // red-max
    dv.setUint16(10, 255, false); // green-max
    dv.setUint16(12, 255, false); // blue-max
    pf[14] = 16; // red-shift
    pf[15] = 8; // green-shift
    pf[16] = 0; // blue-shift
    this.cb.sendBytes(pf);

    const encodings = [
      RFB_ENCODING.COPY_RECT,
      RFB_ENCODING.RAW,
      RFB_ENCODING.EXTENDED_DESKTOP_SIZE,
      RFB_ENCODING.DESKTOP_SIZE,
      RFB_ENCODING.LAST_RECT,
    ];
    const enc = new Uint8Array(4 + encodings.length * 4);
    const edv = new DataView(enc.buffer);
    enc[0] = 2; // SetEncodings
    edv.setUint16(2, encodings.length, false);
    for (let i = 0; i < encodings.length; i++) {
      edv.setInt32(4 + i * 4, encodings[i] ?? 0, false);
    }
    this.cb.sendBytes(enc);
  }

  private drainRunningMessage(): boolean {
    if (this.inFrame) {
      return this.drainFramebufferRects();
    }
    if (this.avail() < 1) return false;
    const msgType = this.buf[this.offset] ?? 0;

    switch (msgType) {
      case 0: {
        // FramebufferUpdate: [0, padding, count(u16)]
        if (this.avail() < 4) return false;
        this.remainingRects = this.view().getUint16(2, false);
        this.offset += 4;
        this.currentFrameRects = [];
        this.inFrame = true;
        return this.drainFramebufferRects();
      }
      case 1: {
        // SetColourMapEntries: [1, pad, first(u16), num(u16), num*6 bytes]
        if (this.avail() < 6) return false;
        const num = this.view().getUint16(4, false);
        const total = 6 + num * 6;
        if (this.avail() < total) return false;
        this.offset += total;
        return true;
      }
      case 2: {
        // Bell
        this.offset += 1;
        return true;
      }
      case 3: {
        // ServerCutText: [3, pad3, len(u32), latin1 bytes]
        if (this.avail() < 8) return false;
        const len = this.view().getUint32(4, false);
        if (len > 1024 * 1024) {
          this.fail('RFB ServerCutText exceeds 1 MiB limit');
          return false;
        }
        if (this.avail() < 8 + len) return false;
        const raw = this.buf.subarray(this.offset + 8, this.offset + 8 + len);
        this.offset += 8 + len;
        let text = '';
        for (let i = 0; i < raw.length; i++) text += String.fromCharCode(raw[i] ?? 0);
        this.cb.onClipboard(text);
        return true;
      }
      default: {
        this.fail(`Unsupported RFB server message type ${msgType}`);
        return false;
      }
    }
  }

  private drainFramebufferRects(): boolean {
    while (this.remainingRects > 0) {
      if (this.avail() < 12) return false;
      const dv = this.view();
      const x = dv.getUint16(0, false);
      const y = dv.getUint16(2, false);
      const w = dv.getUint16(4, false);
      const h = dv.getUint16(6, false);
      const encoding = dv.getInt32(8, false);

      if (encoding === RFB_ENCODING.LAST_RECT) {
        this.offset += 12;
        this.remainingRects = 0;
        break;
      }

      if (encoding === RFB_ENCODING.DESKTOP_SIZE) {
        this.offset += 12;
        this.width = w;
        this.height = h;
        this.currentFrameRects.push({ kind: 'desktopSize', width: w, height: h, extended: false });
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.EXTENDED_DESKTOP_SIZE) {
        if (this.avail() < 16) return false;
        const numScreens = this.buf[this.offset + 12] ?? 0;
        const total = 16 + numScreens * 16;
        if (this.avail() < total) return false;
        if (numScreens > 0) {
          this.lastScreenId = this.view().getUint32(16, false);
        }
        this.offset += total;
        this.extendedDesktopSize = true;
        this.width = w;
        this.height = h;
        this.currentFrameRects.push({ kind: 'desktopSize', width: w, height: h, extended: true });
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.COPY_RECT) {
        if (this.avail() < 16) return false;
        const srcX = dv.getUint16(12, false);
        const srcY = dv.getUint16(14, false);
        this.offset += 16;
        this.currentFrameRects.push({ kind: 'copy', srcX, srcY, x, y, width: w, height: h });
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.RAW) {
        const pixels = w * h;
        if (pixels > MAX_RECT_PIXELS) {
          this.fail(`RFB Raw rectangle too large (${w}x${h})`);
          return false;
        }
        const byteLen = pixels * 4;
        if (this.avail() < 12 + byteLen) return false;
        const bgra = this.buf.slice(this.offset + 12, this.offset + 12 + byteLen);
        this.offset += 12 + byteLen;
        this.currentFrameRects.push({ kind: 'raw', x, y, width: w, height: h, bgra });
        this.remainingRects--;
        continue;
      }

      this.fail(`Unsupported RFB rectangle encoding ${encoding}`);
      return false;
    }

    this.inFrame = false;
    const finished = this.currentFrameRects;
    this.currentFrameRects = [];
    this.cb.onFrame(finished);
    return true;
  }
}
