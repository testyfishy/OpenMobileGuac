/**
 * Pure TypeScript RFB 3.8 (RFC 6143) binary wire protocol state machine (v2.2 Direct VNC).
 *
 * Handles arbitrary TCP/WebSocket chunk fragmentation, RFB 3.3/3.7/3.8 handshake, None (1)
 * and VNC Auth DES (2) security, ServerInit, SetPixelFormat (32-bit little-endian RGBA so
 * pixels match Canvas `ImageData` with zero channel swizzling!), SetEncodings:
 *   - Tight (7): Fill, TightJPEG, CopyFilter, PaletteFilter (1-bit & 8-bit), GradientFilter
 *     with 4 persistent resettable zlib streams
 *   - ZRLE (16): 64x64 tiled Raw, Solid, Packed Palette (1/2/4-bit), Plain RLE, Palette RLE
 *     with persistent zlib stream
 *   - CopyRect (1) & Raw (0)
 *   - RichCursor (-239) client-side hardware cursor bitmaps (0 ms local cursor motion)
 *   - ContinuousUpdates (-313) for streaming low-latency updates without per-frame polling RTT
 *   - Tight JPEG Quality (-32..-23) & Compression Level (-256..-247)
 *   - ExtendedDesktopSize (-308), DesktopSize (-223), LastRect (-224)
 */

import { computeArdResponse } from './ardAuth.ts';
import {
  encodeQemuExtendedKeyEvent,
  isUnambiguousNonCharKeysym,
  keysymToRfbScancode,
} from './rfbScancodes.ts';
import { vncDesEncryptChallenge } from './vncDes.ts';
import { deflateStoredZlib, ZlibInflater } from './zlibInflate.ts';

export const RFB_ENCODING = {
  RAW: 0,
  COPY_RECT: 1,
  TIGHT: 7,
  ZRLE: 16,
  /** Tight JPEG quality pseudo-encoding base (-32 = quality 0 .. -23 = quality 9). */
  JPEG_QUALITY_BASE: -32,
  /** Tight compression level pseudo-encoding base (-256 = level 0 .. -247 = level 9). */
  COMPRESS_LEVEL_BASE: -256,
  DESKTOP_SIZE: -223,
  LAST_RECT: -224,
  RICH_CURSOR: -239,
  QEMU_EXTENDED_KEY: -258,
  DESKTOP_NAME: -307,
  EXTENDED_DESKTOP_SIZE: -308,
  FENCE: -312,
  CONTINUOUS_UPDATES: -313,
  EXTENDED_CLIPBOARD: -320,
} as const;

export const RFB_SECURITY = {
  INVALID: 0,
  NONE: 1,
  VNC_AUTH: 2,
  VENCRYPT: 19,
  ARD: 30,
} as const;

export const VENCRYPT_SUBTYPE = {
  PLAIN: 256,
  TLS_NONE: 257,
  TLS_VNC: 258,
  TLS_PLAIN: 259,
  X509_NONE: 260,
  X509_VNC: 261,
  X509_PLAIN: 262,
} as const;

/** ExtendedClipboard (-320) bitflags (TigerVNC / RFB specification). */
const EXT_CLIP = {
  FORMAT_TEXT: 1 << 0,
  ACTION_CAPS: 1 << 24,
  ACTION_REQUEST: 1 << 25,
  ACTION_PEEK: 1 << 26,
  ACTION_NOTIFY: 1 << 27,
  ACTION_PROVIDE: 1 << 28,
} as const;

const FENCE_FLAG_REQUEST = 0x80000000;

export interface RfbRawRect {
  readonly kind: 'raw';
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
  /** 32-bit RGBA pixels (`width * height * 4` bytes, matches Canvas `ImageData` directly). */
  readonly rgba: Uint8ClampedArray<ArrayBuffer>;
}

export interface RfbFillRect {
  readonly kind: 'fill';
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
  readonly r: number;
  readonly g: number;
  readonly b: number;
}

export interface RfbJpegRect {
  readonly kind: 'jpeg';
  readonly x: number;
  readonly y: number;
  readonly width: number;
  readonly height: number;
  /** Raw JPEG bytes from TightJPEG, ready for zero-copy Worker `createImageBitmap`. */
  readonly jpeg: Uint8Array<ArrayBuffer>;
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

export interface RfbCursorRect {
  readonly kind: 'cursor';
  readonly hotspotX: number;
  readonly hotspotY: number;
  readonly width: number;
  readonly height: number;
  /** 32-bit RGBA cursor pixels with alpha mask already applied (`0` transparent, `255` opaque). */
  readonly rgba: Uint8ClampedArray<ArrayBuffer>;
}

export interface RfbDesktopSize {
  readonly kind: 'desktopSize';
  readonly width: number;
  readonly height: number;
  readonly extended: boolean;
}

export type RfbRect =
  RfbRawRect | RfbFillRect | RfbJpegRect | RfbCopyRect | RfbCursorRect | RfbDesktopSize;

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
  /** Called during VeNCrypt handshake when transport must upgrade TCP to TLS; call `resumeAfterTlsUpgrade()`. */
  readonly onTlsUpgrade?: (allowSelfSigned: boolean) => void;
  /** Called when a server Fence reply (matching our client Fence ping) arrives. */
  readonly onFence?: (flags: number, payload: Uint8Array) => void;
  /** Called when the server sends a dynamic DesktopName (-307) update. */
  readonly onDesktopName?: (name: string) => void;
}

export interface RfbClientOptions {
  readonly username?: string;
  readonly password?: string;
  /** True when the underlying transport can perform STARTTLS for VeNCrypt (19). */
  readonly tlsUpgradeSupported?: boolean;
  /** Tight JPEG quality level 0..9 (default 6: crisp desktop UI + ~15x compression). */
  readonly jpegQuality?: number;
  /** Tight zlib compression level 0..9 (default 2: ultra-low server encode latency). */
  readonly compressionLevel?: number;
  readonly callbacks: RfbCallbacks;
}

type RfbState =
  | 'version'
  | 'securityTypes'
  | 'securityType33'
  | 'securityReasonLen'
  | 'securityReason'
  | 'vncChallenge'
  | 'ardParams'
  | 'ardKeys'
  | 'vencryptVersion'
  | 'vencryptVersionStatus'
  | 'vencryptSubtypes'
  | 'vencryptSubtypeStatus'
  | 'vencryptTlsWait'
  | 'securityResult'
  | 'serverInit'
  | 'serverInitName'
  | 'running'
  | 'error';

const MAX_BUFFER_BYTES = 32 * 1024 * 1024;
const MAX_RECT_PIXELS = 4096 * 4096;

/**
 * Encodes a 32-bit BGRA pixel rectangle into a valid uncompressed Windows DIB/BMP image
 * (`image/bmp`) in O(N) time with zero compression CPU cost.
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
  out[0] = 0x42; // 'B'
  out[1] = 0x4d; // 'M'
  dv.setUint32(2, total, true);
  dv.setUint32(10, 54, true);
  dv.setUint32(14, 40, true);
  dv.setInt32(18, width, true);
  dv.setInt32(22, -height, true); // top-down DIB
  dv.setUint16(26, 1, true);
  dv.setUint16(28, 32, true);
  dv.setUint32(30, 0, true);
  dv.setUint32(34, pixelBytes, true);
  out.set(bgra.subarray(0, pixelBytes), 54);
  for (let i = 57; i < total; i += 4) out[i] = 0xff;
  return out;
}

/**
 * Encodes a 32-bit RGBA pixel rectangle into a valid uncompressed top-down 32-bit BMP
 * (used only when no zero-copy Canvas sink is attached to `DirectVncTunnel`).
 */
export function encodeRgbaToBmp(
  rgba: Uint8Array | Uint8ClampedArray,
  width: number,
  height: number,
): Uint8Array<ArrayBuffer> {
  const pixelBytes = width * height * 4;
  const total = 54 + pixelBytes;
  const out = new Uint8Array(total);
  const dv = new DataView(out.buffer);
  out[0] = 0x42;
  out[1] = 0x4d;
  dv.setUint32(2, total, true);
  dv.setUint32(10, 54, true);
  dv.setUint32(14, 40, true);
  dv.setInt32(18, width, true);
  dv.setInt32(22, -height, true);
  dv.setUint16(26, 1, true);
  dv.setUint16(28, 32, true);
  dv.setUint32(30, 0, true);
  dv.setUint32(34, pixelBytes, true);
  for (let s = 0, d = 54; s < pixelBytes; s += 4, d += 4) {
    out[d] = rgba[s + 2] ?? 0; // B
    out[d + 1] = rgba[s + 1] ?? 0; // G
    out[d + 2] = rgba[s] ?? 0; // R
    out[d + 3] = 0xff;
  }
  return out;
}

function readCompactLength(
  buf: Uint8Array,
  pos: number,
  end: number,
): { readonly len: number; readonly nextPos: number } | null {
  if (pos >= end) return null;
  const b0 = buf[pos++] ?? 0;
  let len = b0 & 0x7f;
  if ((b0 & 0x80) !== 0) {
    if (pos >= end) return null;
    const b1 = buf[pos++] ?? 0;
    len |= (b1 & 0x7f) << 7;
    if ((b1 & 0x80) !== 0) {
      if (pos >= end) return null;
      const b2 = buf[pos++] ?? 0;
      len |= b2 << 14;
    }
  }
  return { len, nextPos: pos };
}

/**
 * Decode a decompressed ZRLE payload (RFC 6143 §7.7.6) with 3-byte `[R, G, B]` CPIXELs
 * into a flat `w * h * 4` RGBA buffer ready for zero-copy `putImageData`.
 */
export function decodeZrleTiles(
  data: Uint8Array,
  width: number,
  height: number,
): Uint8ClampedArray<ArrayBuffer> {
  const rgba = new Uint8ClampedArray(width * height * 4);
  let p = 0;
  const end = data.byteLength;
  const palette = new Uint8Array(128 * 3);

  for (let ty = 0; ty < height; ty += 64) {
    const th = Math.min(64, height - ty);
    for (let tx = 0; tx < width; tx += 64) {
      const tw = Math.min(64, width - tx);
      if (p >= end) throw new Error('Truncated ZRLE tile header');
      const sub = data[p++] ?? 0;

      if (sub === 0) {
        // Raw tile: tw * th CPIXELs (3 bytes each: R, G, B).
        const need = tw * th * 3;
        if (p + need > end) throw new Error('Truncated ZRLE raw tile');
        for (let row = 0; row < th; row++) {
          let dst = ((ty + row) * width + tx) * 4;
          for (let col = 0; col < tw; col++) {
            rgba[dst++] = data[p++] ?? 0;
            rgba[dst++] = data[p++] ?? 0;
            rgba[dst++] = data[p++] ?? 0;
            rgba[dst++] = 255;
          }
        }
      } else if (sub === 1) {
        // Solid tile: 1 CPIXEL.
        if (p + 3 > end) throw new Error('Truncated ZRLE solid tile');
        const r = data[p++] ?? 0;
        const g = data[p++] ?? 0;
        const b = data[p++] ?? 0;
        for (let row = 0; row < th; row++) {
          let dst = ((ty + row) * width + tx) * 4;
          for (let col = 0; col < tw; col++) {
            rgba[dst++] = r;
            rgba[dst++] = g;
            rgba[dst++] = b;
            rgba[dst++] = 255;
          }
        }
      } else if (sub >= 2 && sub <= 16) {
        // Packed palette tile (1, 2, or 4 bits per pixel, row-padded to byte boundary).
        const palSize = sub;
        if (p + palSize * 3 > end) throw new Error('Truncated ZRLE packed palette');
        palette.set(data.subarray(p, p + palSize * 3), 0);
        p += palSize * 3;

        const bpp = palSize === 2 ? 1 : palSize <= 4 ? 2 : 4;
        const mask = (1 << bpp) - 1;
        for (let row = 0; row < th; row++) {
          let dst = ((ty + row) * width + tx) * 4;
          let byte = 0;
          let bitsLeft = 0;
          for (let col = 0; col < tw; col++) {
            if (bitsLeft === 0) {
              if (p >= end) throw new Error('Truncated ZRLE packed palette pixels');
              byte = data[p++] ?? 0;
              bitsLeft = 8;
            }
            bitsLeft -= bpp;
            const idx = (byte >>> bitsLeft) & mask;
            if (idx >= palSize) throw new Error('ZRLE packed palette index out of range');
            const po = idx * 3;
            rgba[dst++] = palette[po] ?? 0;
            rgba[dst++] = palette[po + 1] ?? 0;
            rgba[dst++] = palette[po + 2] ?? 0;
            rgba[dst++] = 255;
          }
        }
      } else if (sub === 128) {
        // Plain RLE tile.
        let filled = 0;
        const total = tw * th;
        while (filled < total) {
          if (p + 3 > end) throw new Error('Truncated ZRLE plain RLE pixel');
          const r = data[p++] ?? 0;
          const g = data[p++] ?? 0;
          const b = data[p++] ?? 0;
          let run = 1;
          for (;;) {
            if (p >= end) throw new Error('Truncated ZRLE plain RLE length');
            const lenByte = data[p++] ?? 0;
            run += lenByte;
            if (lenByte !== 255) break;
          }
          if (filled + run > total) throw new Error('ZRLE plain RLE run overflow');
          for (let i = 0; i < run; i++) {
            const row = Math.floor(filled / tw);
            const col = filled - row * tw;
            const dst = ((ty + row) * width + (tx + col)) * 4;
            rgba[dst] = r;
            rgba[dst + 1] = g;
            rgba[dst + 2] = b;
            rgba[dst + 3] = 255;
            filled++;
          }
        }
      } else if (sub >= 130) {
        // Palette RLE tile.
        const palSize = sub - 128;
        if (p + palSize * 3 > end) throw new Error('Truncated ZRLE RLE palette');
        palette.set(data.subarray(p, p + palSize * 3), 0);
        p += palSize * 3;

        let filled = 0;
        const total = tw * th;
        while (filled < total) {
          if (p >= end) throw new Error('Truncated ZRLE palette RLE index');
          const rawIdx = data[p++] ?? 0;
          const idx = rawIdx & 0x7f;
          if (idx >= palSize) throw new Error('ZRLE palette RLE index out of range');
          let run = 1;
          if ((rawIdx & 0x80) !== 0) {
            for (;;) {
              if (p >= end) throw new Error('Truncated ZRLE palette RLE length');
              const lenByte = data[p++] ?? 0;
              run += lenByte;
              if (lenByte !== 255) break;
            }
          }
          if (filled + run > total) throw new Error('ZRLE palette RLE run overflow');
          const po = idx * 3;
          const r = palette[po] ?? 0;
          const g = palette[po + 1] ?? 0;
          const b = palette[po + 2] ?? 0;
          for (let i = 0; i < run; i++) {
            const row = Math.floor(filled / tw);
            const col = filled - row * tw;
            const dst = ((ty + row) * width + (tx + col)) * 4;
            rgba[dst] = r;
            rgba[dst + 1] = g;
            rgba[dst + 2] = b;
            rgba[dst + 3] = 255;
            filled++;
          }
        }
      } else {
        throw new Error(`Unsupported ZRLE tile subencoding ${sub}`);
      }
    }
  }

  return rgba;
}

export class RfbClient {
  private readonly username: string;
  private readonly password: string;
  private readonly tlsUpgradeSupported: boolean;
  private jpegQuality: number;
  private compressionLevel: number;
  private losslessOnly = false;
  private readonly cb: RfbCallbacks;

  private buf = new Uint8Array(0);
  private offset = 0;
  private state: RfbState = 'version';
  private minorVersion = 8;
  private reasonLen = 0;
  private pendingNameLen = 0;
  private ardGenerator = 0;
  private ardKeyLen = 0;
  private vencryptSubtype = 0;
  private width = 0;
  private height = 0;
  private extendedDesktopSize = false;
  private continuousUpdatesSupported = false;
  private fenceSupported = false;
  private extendedClipboardSupported = false;
  private extendedClipboardMaxBytes = 1024 * 1024;
  private qemuExtendedKeySupported = false;
  private lastScreenId = 0;

  // Persistent zlib streams (1 for ZRLE, 4 for Tight)
  private readonly zrleInflater = new ZlibInflater();
  private readonly tightInflaters = [
    new ZlibInflater(),
    new ZlibInflater(),
    new ZlibInflater(),
    new ZlibInflater(),
  ] as const;

  // FramebufferUpdate incremental parse state
  private inFrame = false;
  private remainingRects = 0;
  private currentFrameRects: RfbRect[] = [];

  /** Telemetry counters for diagnostics & A/B benchmarks. */
  rawRects = 0;
  copyRects = 0;
  zrleRects = 0;
  tightFillRects = 0;
  tightJpegRects = 0;
  tightBasicRects = 0;
  cursorRects = 0;
  fenceReplies = 0;

  constructor(options: RfbClientOptions) {
    this.username = options.username ?? '';
    this.password = options.password ?? '';
    this.tlsUpgradeSupported = options.tlsUpgradeSupported ?? false;
    this.jpegQuality = Math.max(0, Math.min(9, Math.round(options.jpegQuality ?? 6)));
    this.compressionLevel = Math.max(0, Math.min(9, Math.round(options.compressionLevel ?? 2)));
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

  get continuousUpdatesActive(): boolean {
    return this.continuousUpdatesSupported;
  }

  get supportsFence(): boolean {
    return this.fenceSupported;
  }

  get supportsExtendedClipboard(): boolean {
    return this.extendedClipboardSupported;
  }

  get supportsQemuExtendedKey(): boolean {
    return this.qemuExtendedKeySupported;
  }

  get currentJpegQuality(): number {
    return this.jpegQuality;
  }

  get isLosslessOnly(): boolean {
    return this.losslessOnly;
  }

  /** Resume VeNCrypt authentication immediately after the transport completes STARTTLS. */
  resumeAfterTlsUpgrade(): void {
    if (this.state !== 'vencryptTlsWait') return;
    this.enterVencryptPostTlsAuth();
    this.drain();
    this.compact();
  }

  feed(chunk: Uint8Array): void {
    if (this.state === 'error' || chunk.byteLength === 0) return;
    this.append(chunk);
    this.drain();
    this.compact();
  }

  requestUpdate(incremental: boolean, x = 0, y = 0, w = this.width, h = this.height): void {
    if (this.state !== 'running' || this.width <= 0 || this.height <= 0) return;
    if (
      !Number.isFinite(x) ||
      !Number.isFinite(y) ||
      !Number.isFinite(w) ||
      !Number.isFinite(h) ||
      w <= 0 ||
      h <= 0
    ) {
      return;
    }
    const cx = Math.max(0, Math.min(this.width, Math.floor(x)));
    const cy = Math.max(0, Math.min(this.height, Math.floor(y)));
    const cw = Math.max(0, Math.min(this.width - cx, Math.ceil(w)));
    const ch = Math.max(0, Math.min(this.height - cy, Math.ceil(h)));
    if (cw <= 0 || ch <= 0) return;

    const msg = new Uint8Array(10);
    const dv = new DataView(msg.buffer);
    msg[0] = 3; // FramebufferUpdateRequest
    msg[1] = incremental ? 1 : 0;
    dv.setUint16(2, cx, false);
    dv.setUint16(4, cy, false);
    dv.setUint16(6, cw, false);
    dv.setUint16(8, ch, false);
    this.cb.sendBytes(msg);
  }

  enableContinuousUpdates(enable: boolean, x = 0, y = 0, w = this.width, h = this.height): void {
    if (this.state !== 'running' || w <= 0 || h <= 0) return;
    const msg = new Uint8Array(10);
    const dv = new DataView(msg.buffer);
    msg[0] = 150; // EnableContinuousUpdates
    msg[1] = enable ? 1 : 0;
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

  sendKeyEvent(keysym: number, pressed: boolean, scancode?: number | null): void {
    if (this.state !== 'running') return;
    if (this.qemuExtendedKeySupported) {
      // Only send a non-zero hardware scancode when caller provided a real physical scancode
      // OR the keysym is an unambiguous non-character control/nav/modifier key. Character
      // keysyms without a physical scancode use classic RFB KeyEvent so mobile soft keyboards
      // (shifted `!`, `A`, `@`) and non-US layouts never mis-type on QEMU/TigerVNC!
      const code =
        scancode !== undefined && scancode !== null
          ? scancode
          : isUnambiguousNonCharKeysym(keysym)
            ? keysymToRfbScancode(keysym)
            : null;
      if (code !== null) {
        this.cb.sendBytes(encodeQemuExtendedKeyEvent(keysym, code, pressed));
        return;
      }
    }
    const msg = new Uint8Array(8);
    const dv = new DataView(msg.buffer);
    msg[0] = 4; // KeyEvent
    msg[1] = pressed ? 1 : 0;
    dv.setUint32(4, keysym >>> 0, false);
    this.cb.sendBytes(msg);
  }

  sendClipboard(text: string): void {
    if (this.state !== 'running') return;
    if (this.extendedClipboardSupported) {
      // ExtendedClipboard (-320) PROVIDE | TEXT with UTF-8 + NUL wrapped in RFC 1950 zlib,
      // capped to the server's advertised max text size so TigerVNC never drops the session.
      const maxText = Math.max(0, this.extendedClipboardMaxBytes - 1);
      const utf8Raw = new TextEncoder().encode(text);
      const utf8 = utf8Raw.byteLength > maxText ? utf8Raw.subarray(0, maxText) : utf8Raw;
      const inner = new Uint8Array(4 + utf8.byteLength + 1);
      new DataView(inner.buffer).setUint32(0, utf8.byteLength + 1, false);
      inner.set(utf8, 4);
      inner[4 + utf8.byteLength] = 0;
      const zipped = deflateStoredZlib(inner);
      const payloadLen = 4 + zipped.byteLength;
      const msg = new Uint8Array(8 + payloadLen);
      const dv = new DataView(msg.buffer);
      msg[0] = 6; // ClientCutText
      dv.setInt32(4, -payloadLen, false); // negative length signals ExtendedClipboard
      dv.setUint32(8, (EXT_CLIP.ACTION_PROVIDE | EXT_CLIP.FORMAT_TEXT) >>> 0, false);
      msg.set(zipped, 12);
      this.cb.sendBytes(msg);
      return;
    }
    // RFC 6143 §7.5.6 classic ClientCutText (ISO-8859-1 fallback).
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

  /** Send a Client Fence (msg 248) to measure exact 1 ms wire RTT or synchronize streams. */
  sendFence(flags: number, payload: Uint8Array = new Uint8Array(0)): void {
    if (this.state !== 'running') return;
    const len = Math.min(64, payload.byteLength);
    const msg = new Uint8Array(9 + len);
    const dv = new DataView(msg.buffer);
    msg[0] = 248; // Fence
    dv.setUint32(4, flags >>> 0, false);
    msg[8] = len;
    if (len > 0) msg.set(payload.subarray(0, len), 9);
    this.cb.sendBytes(msg);
  }

  /**
   * Dynamically re-send SetEncodings mid-session (e.g., adaptive TightJPEG quality 0..9
   * or lossless-only mode omitting `JPEG_QUALITY_BASE + q` per the RFB Tight spec).
   * Repeated calls that produce an identical wire encoding list are a no-op.
   */
  setEncodings(jpegQuality?: number, compressionLevel?: number, losslessOnly?: boolean): void {
    const nextJpeg =
      jpegQuality !== undefined
        ? Math.max(0, Math.min(9, Math.round(jpegQuality)))
        : this.jpegQuality;
    const nextComp =
      compressionLevel !== undefined
        ? Math.max(0, Math.min(9, Math.round(compressionLevel)))
        : this.compressionLevel;
    const nextLossless = losslessOnly !== undefined ? losslessOnly : this.losslessOnly;

    const effectiveChanged =
      nextLossless !== this.losslessOnly ||
      nextComp !== this.compressionLevel ||
      (!nextLossless && nextJpeg !== this.jpegQuality);

    this.jpegQuality = nextJpeg;
    this.compressionLevel = nextComp;
    this.losslessOnly = nextLossless;

    if (this.state !== 'running' || !effectiveChanged) return;
    this.sendEncodingsOnly();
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
          const hasVeNCrypt = types.includes(RFB_SECURITY.VENCRYPT);
          const hasArd = types.includes(RFB_SECURITY.ARD);
          const hasAuthType = hasVnc || hasArd || (hasVeNCrypt && this.tlsUpgradeSupported);
          // Security priority: VeNCrypt TLS (when supported) > macOS ARD (when username given)
          // > VNC Auth (when password given or no None) > None > remaining fallbacks.
          if (hasVeNCrypt && this.tlsUpgradeSupported) {
            this.cb.sendBytes(new Uint8Array([RFB_SECURITY.VENCRYPT]));
            this.state = 'vencryptVersion';
          } else if (hasArd && this.username.length > 0) {
            this.cb.sendBytes(new Uint8Array([RFB_SECURITY.ARD]));
            this.state = 'ardParams';
          } else if (hasNone && (!this.password || !hasAuthType)) {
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
          } else if (hasArd) {
            this.cb.sendBytes(new Uint8Array([RFB_SECURITY.ARD]));
            this.state = 'ardParams';
          } else if (hasVeNCrypt) {
            this.cb.sendBytes(new Uint8Array([RFB_SECURITY.VENCRYPT]));
            this.state = 'vencryptVersion';
          } else {
            this.fail(`Server requires unsupported VNC security type(s): ${[...types].join(', ')}`);
            return;
          }
          continue;
        }

        case 'ardParams': {
          if (this.avail() < 4) return;
          const dv = this.view();
          this.ardGenerator = dv.getUint16(0, false);
          this.ardKeyLen = dv.getUint16(2, false);
          this.offset += 4;
          if (this.ardKeyLen < 16 || this.ardKeyLen > 512) {
            this.fail(`Invalid ARD Diffie-Hellman key length (${this.ardKeyLen})`, true);
            return;
          }
          this.state = 'ardKeys';
          continue;
        }

        case 'ardKeys': {
          const need = this.ardKeyLen * 2;
          if (this.avail() < need) return;
          const prime = this.buf.slice(this.offset, this.offset + this.ardKeyLen);
          const serverPub = this.buf.slice(this.offset + this.ardKeyLen, this.offset + need);
          this.offset += need;
          try {
            const reply = computeArdResponse({
              generator: this.ardGenerator,
              prime,
              serverPub,
              username: this.username,
              password: this.password,
            });
            this.cb.sendBytes(reply);
            this.state = 'securityResult';
          } catch (err) {
            this.fail(
              err instanceof Error ? `ARD auth failed: ${err.message}` : 'ARD auth failed',
              true,
            );
            return;
          }
          continue;
        }

        case 'vencryptVersion': {
          if (this.avail() < 2) return;
          const major = this.buf[this.offset] ?? 0;
          const minor = this.buf[this.offset + 1] ?? 0;
          this.offset += 2;
          if (major !== 0 || minor < 2) {
            this.fail(`Unsupported VeNCrypt version ${major}.${minor}`, true);
            return;
          }
          this.cb.sendBytes(new Uint8Array([0, 2]));
          this.state = 'vencryptVersionStatus';
          continue;
        }

        case 'vencryptVersionStatus': {
          if (this.avail() < 1) return;
          const status = this.buf[this.offset++] ?? 1;
          if (status !== 0) {
            this.fail('VeNCrypt version negotiation rejected by server', true);
            return;
          }
          this.state = 'vencryptSubtypes';
          continue;
        }

        case 'vencryptSubtypes': {
          if (this.avail() < 1) return;
          const count = this.buf[this.offset] ?? 0;
          if (this.avail() < 1 + count * 4) return;
          const dv = this.view();
          const subs: number[] = [];
          for (let i = 0; i < count; i++) subs.push(dv.getUint32(1 + i * 4, false));
          this.offset += 1 + count * 4;

          const tlsOrder: number[] = this.tlsUpgradeSupported
            ? [
                VENCRYPT_SUBTYPE.X509_VNC,
                VENCRYPT_SUBTYPE.X509_PLAIN,
                VENCRYPT_SUBTYPE.X509_NONE,
                VENCRYPT_SUBTYPE.TLS_VNC,
                VENCRYPT_SUBTYPE.TLS_PLAIN,
                VENCRYPT_SUBTYPE.TLS_NONE,
                VENCRYPT_SUBTYPE.PLAIN,
              ]
            : [VENCRYPT_SUBTYPE.PLAIN];
          const chosen = tlsOrder.find((s) => subs.includes(s));
          if (chosen === undefined) {
            this.fail(`No supported VeNCrypt subtype offered (${subs.join(', ')})`, true);
            return;
          }
          this.vencryptSubtype = chosen;
          const out = new Uint8Array(4);
          new DataView(out.buffer).setUint32(0, chosen, false);
          this.cb.sendBytes(out);
          if (chosen === VENCRYPT_SUBTYPE.PLAIN) {
            this.enterVencryptPostTlsAuth();
          } else {
            this.state = 'vencryptSubtypeStatus';
          }
          continue;
        }

        case 'vencryptSubtypeStatus': {
          if (this.avail() < 1) return;
          const ok = this.buf[this.offset++] ?? 0;
          if (ok !== 1) {
            this.fail('VeNCrypt TLS subtype rejected by server', true);
            return;
          }
          this.state = 'vencryptTlsWait';
          this.cb.onTlsUpgrade?.(true);
          return;
        }

        case 'vencryptTlsWait': {
          return;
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
          const rawNameLen = dv.getUint32(20, false);
          if (rawNameLen > 4096) {
            this.fail(`RFB ServerInit desktop name too large (${rawNameLen} bytes)`);
            return;
          }
          this.pendingNameLen = rawNameLen;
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
          this.requestUpdate(false);
          this.cb.onReady({ width: this.width, height: this.height, name });
          continue;
        }

        case 'running': {
          if (!this.drainRunningMessage()) return;
          continue;
        }
      }
    }
  }

  private enterVencryptPostTlsAuth(): void {
    switch (this.vencryptSubtype) {
      case VENCRYPT_SUBTYPE.TLS_NONE:
      case VENCRYPT_SUBTYPE.X509_NONE:
        this.state = 'securityResult';
        return;
      case VENCRYPT_SUBTYPE.TLS_VNC:
      case VENCRYPT_SUBTYPE.X509_VNC:
        this.state = 'vncChallenge';
        return;
      case VENCRYPT_SUBTYPE.PLAIN:
      case VENCRYPT_SUBTYPE.TLS_PLAIN:
      case VENCRYPT_SUBTYPE.X509_PLAIN: {
        const enc = new TextEncoder();
        const u = enc.encode(this.username);
        const p = enc.encode(this.password);
        const msg = new Uint8Array(8 + u.byteLength + p.byteLength);
        const dv = new DataView(msg.buffer);
        dv.setUint32(0, u.byteLength, false);
        dv.setUint32(4, p.byteLength, false);
        msg.set(u, 8);
        msg.set(p, 8 + u.byteLength);
        this.cb.sendBytes(msg);
        this.state = 'securityResult';
        return;
      }
      default:
        this.fail(`Unsupported VeNCrypt subtype ${this.vencryptSubtype}`, true);
    }
  }

  private sendClientInit(): void {
    // Shared = 1 so we don't kick existing desktop sessions.
    this.cb.sendBytes(new Uint8Array([1]));
  }

  private sendPixelFormatAndEncodings(): void {
    // SetPixelFormat: 32 bpp, depth 24, little-endian RGBA (red=0, green=8, blue=16)
    // matches Canvas `ImageData` directly and makes ZRLE CPIXELs `[R, G, B]` with zero swizzle!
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
    pf[14] = 0; // red-shift
    pf[15] = 8; // green-shift
    pf[16] = 16; // blue-shift
    this.cb.sendBytes(pf);
    this.sendEncodingsOnly();
  }

  private sendEncodingsOnly(): void {
    const encodings: number[] = [
      RFB_ENCODING.TIGHT,
      RFB_ENCODING.ZRLE,
      RFB_ENCODING.COPY_RECT,
      RFB_ENCODING.RAW,
    ];
    if (!this.losslessOnly) {
      encodings.push(RFB_ENCODING.JPEG_QUALITY_BASE + this.jpegQuality);
    }
    encodings.push(
      RFB_ENCODING.COMPRESS_LEVEL_BASE + this.compressionLevel,
      RFB_ENCODING.RICH_CURSOR,
      RFB_ENCODING.QEMU_EXTENDED_KEY,
      RFB_ENCODING.DESKTOP_NAME,
      RFB_ENCODING.EXTENDED_DESKTOP_SIZE,
      RFB_ENCODING.DESKTOP_SIZE,
      RFB_ENCODING.FENCE,
      RFB_ENCODING.CONTINUOUS_UPDATES,
      RFB_ENCODING.EXTENDED_CLIPBOARD,
      RFB_ENCODING.LAST_RECT,
    );
    const enc = new Uint8Array(4 + encodings.length * 4);
    const edv = new DataView(enc.buffer);
    enc[0] = 2; // SetEncodings
    edv.setUint16(2, encodings.length, false);
    for (let i = 0; i < encodings.length; i++) {
      edv.setInt32(4 + i * 4, encodings[i] ?? 0, false);
    }
    this.cb.sendBytes(enc);
  }

  private handleExtendedClipboard(flags: number, payload: Uint8Array): void {
    if ((flags & EXT_CLIP.ACTION_CAPS) !== 0) {
      this.extendedClipboardSupported = true;
      if ((flags & EXT_CLIP.FORMAT_TEXT) !== 0 && payload.byteLength >= 4) {
        const srvMax = new DataView(
          payload.buffer,
          payload.byteOffset,
          payload.byteLength,
        ).getUint32(0, false);
        if (srvMax > 0) this.extendedClipboardMaxBytes = Math.min(1024 * 1024, srvMax);
      }
      // Reply with client ExtendedClipboard capabilities (UTF-8 text up to 1 MiB)
      const msg = new Uint8Array(16);
      const dv = new DataView(msg.buffer);
      msg[0] = 6; // ClientCutText
      dv.setInt32(4, -8, false);
      dv.setUint32(
        8,
        (EXT_CLIP.FORMAT_TEXT |
          EXT_CLIP.ACTION_CAPS |
          EXT_CLIP.ACTION_REQUEST |
          EXT_CLIP.ACTION_PEEK |
          EXT_CLIP.ACTION_NOTIFY |
          EXT_CLIP.ACTION_PROVIDE) >>>
          0,
        false,
      );
      dv.setUint32(12, 1024 * 1024, false); // max uncompressed text bytes
      this.cb.sendBytes(msg);
      return;
    }

    if ((flags & EXT_CLIP.ACTION_NOTIFY) !== 0 && (flags & EXT_CLIP.FORMAT_TEXT) !== 0) {
      const req = new Uint8Array(12);
      const dv = new DataView(req.buffer);
      req[0] = 6;
      dv.setInt32(4, -4, false);
      dv.setUint32(8, (EXT_CLIP.ACTION_REQUEST | EXT_CLIP.FORMAT_TEXT) >>> 0, false);
      this.cb.sendBytes(req);
      return;
    }

    if (
      (flags & EXT_CLIP.ACTION_PROVIDE) !== 0 &&
      (flags & EXT_CLIP.FORMAT_TEXT) !== 0 &&
      payload.byteLength >= 2
    ) {
      try {
        const inflated = new ZlibInflater(2 * 1024 * 1024).inflate(payload);
        if (inflated.byteLength < 4) return;
        const textLen = new DataView(
          inflated.buffer,
          inflated.byteOffset,
          inflated.byteLength,
        ).getUint32(0, false);
        const end = Math.min(inflated.byteLength, 4 + textLen);
        let slice = inflated.subarray(4, end);
        if (slice.byteLength > 0 && slice[slice.byteLength - 1] === 0) {
          slice = slice.subarray(0, slice.byteLength - 1);
        }
        this.cb.onClipboard(new TextDecoder('utf-8').decode(slice));
      } catch {
        // Malformed clipboard compression must never drop the live VNC session.
      }
    }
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
        // ServerCutText: positive len = classic ISO-8859-1; negative len = ExtendedClipboard (-320) UTF-8!
        if (this.avail() < 8) return false;
        const signedLen = this.view().getInt32(4, false);
        if (signedLen < 0) {
          const extLen = -signedLen;
          if (extLen < 4 || extLen > 2 * 1024 * 1024) {
            this.fail(`Invalid RFB ExtendedClipboard length (${extLen})`);
            return false;
          }
          if (this.avail() < 8 + extLen) return false;
          const flags = this.view().getUint32(8, false);
          const payload = this.buf.subarray(this.offset + 12, this.offset + 8 + extLen);
          this.offset += 8 + extLen;
          this.handleExtendedClipboard(flags, payload);
          return true;
        }
        const len = signedLen;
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
      case 150: {
        // EndOfContinuousUpdates (1 byte): server confirms ContinuousUpdates extension!
        this.offset += 1;
        if (!this.continuousUpdatesSupported) {
          this.continuousUpdatesSupported = true;
          this.enableContinuousUpdates(true, 0, 0, this.width, this.height);
        }
        return true;
      }
      case 248: {
        // Fence (TigerVNC -312): [248, pad3, flags(u32), len(u8 <= 64), payload(len)]
        if (this.avail() < 9) return false;
        const dv = this.view();
        const flags = dv.getUint32(4, false);
        const len = this.buf[this.offset + 8] ?? 0;
        if (len > 64) {
          this.fail(`RFB Fence payload too large (${len} bytes)`);
          return false;
        }
        if (this.avail() < 9 + len) return false;
        const payload = this.buf.slice(this.offset + 9, this.offset + 9 + len);
        this.offset += 9 + len;
        this.fenceSupported = true;
        if ((flags & FENCE_FLAG_REQUEST) !== 0) {
          // Server Fence request: echo payload back with Request bit cleared.
          this.sendFence(flags & 0x00000007, payload);
        } else {
          // Response to our own client Fence ping -> report to caller for RTT calculation!
          this.fenceReplies++;
          this.cb.onFence?.(flags, payload);
        }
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

      if (encoding === RFB_ENCODING.QEMU_EXTENDED_KEY) {
        this.offset += 12;
        this.qemuExtendedKeySupported = true;
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.DESKTOP_NAME) {
        if (this.avail() < 16) return false;
        const nameLen = dv.getUint32(12, false);
        if (nameLen > 4096) {
          this.fail(`RFB DesktopName too large (${nameLen} bytes)`);
          return false;
        }
        if (this.avail() < 16 + nameLen) return false;
        const name = new TextDecoder('utf-8').decode(
          this.buf.subarray(this.offset + 16, this.offset + 16 + nameLen),
        );
        this.offset += 16 + nameLen;
        this.cb.onDesktopName?.(name);
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.DESKTOP_SIZE) {
        this.offset += 12;
        this.width = w;
        this.height = h;
        this.currentFrameRects.push({ kind: 'desktopSize', width: w, height: h, extended: false });
        if (this.continuousUpdatesSupported) {
          this.enableContinuousUpdates(true, 0, 0, w, h);
        }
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
        if (this.continuousUpdatesSupported) {
          this.enableContinuousUpdates(true, 0, 0, w, h);
        }
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.RICH_CURSOR) {
        const pixels = w * h;
        if (pixels > 256 * 256) {
          this.fail(`RFB RichCursor too large (${w}x${h})`);
          return false;
        }
        const pixelBytes = pixels * 4;
        const maskStride = (w + 7) >> 3;
        const maskBytes = maskStride * h;
        const total = 12 + pixelBytes + maskBytes;
        if (this.avail() < total) return false;
        const pxStart = this.offset + 12;
        const maskStart = pxStart + pixelBytes;
        const rgba = new Uint8ClampedArray(pixelBytes);
        for (let row = 0; row < h; row++) {
          for (let col = 0; col < w; col++) {
            const pOff = (row * w + col) * 4;
            const mByte = this.buf[maskStart + row * maskStride + (col >> 3)] ?? 0;
            const visible = ((mByte >>> (7 - (col & 7))) & 1) !== 0;
            rgba[pOff] = this.buf[pxStart + pOff] ?? 0;
            rgba[pOff + 1] = this.buf[pxStart + pOff + 1] ?? 0;
            rgba[pOff + 2] = this.buf[pxStart + pOff + 2] ?? 0;
            rgba[pOff + 3] = visible ? 255 : 0;
          }
        }
        this.offset += total;
        this.cursorRects++;
        this.currentFrameRects.push({
          kind: 'cursor',
          hotspotX: x,
          hotspotY: y,
          width: w,
          height: h,
          rgba,
        });
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.COPY_RECT) {
        if (this.avail() < 16) return false;
        const srcX = dv.getUint16(12, false);
        const srcY = dv.getUint16(14, false);
        this.offset += 16;
        this.copyRects++;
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
        const rgba = new Uint8ClampedArray(byteLen);
        rgba.set(this.buf.subarray(this.offset + 12, this.offset + 12 + byteLen));
        for (let i = 3; i < byteLen; i += 4) rgba[i] = 255;
        this.offset += 12 + byteLen;
        this.rawRects++;
        this.currentFrameRects.push({ kind: 'raw', x, y, width: w, height: h, rgba });
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.ZRLE) {
        const pixels = w * h;
        if (pixels > MAX_RECT_PIXELS) {
          this.fail(`RFB ZRLE rectangle too large (${w}x${h})`);
          return false;
        }
        if (this.avail() < 16) return false;
        const zlen = dv.getUint32(12, false);
        if (zlen > MAX_BUFFER_BYTES) {
          this.fail(`RFB ZRLE payload too large (${zlen} bytes)`);
          return false;
        }
        if (this.avail() < 16 + zlen) return false;
        const compressed = this.buf.subarray(this.offset + 16, this.offset + 16 + zlen);
        this.offset += 16 + zlen;
        try {
          const inflated = this.zrleInflater.inflate(compressed, pixels * 3);
          const rgba = decodeZrleTiles(inflated, w, h);
          this.zrleRects++;
          this.currentFrameRects.push({ kind: 'raw', x, y, width: w, height: h, rgba });
        } catch (err) {
          this.fail(
            err instanceof Error ? `ZRLE decode failed: ${err.message}` : 'ZRLE decode failed',
          );
          return false;
        }
        this.remainingRects--;
        continue;
      }

      if (encoding === RFB_ENCODING.TIGHT) {
        const parsed = this.tryParseTightRect(x, y, w, h);
        if (parsed === 'incomplete') return false;
        if (parsed === 'error') return false;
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

  /**
   * Atomically parses a Tight rectangle (`encoding = 7`) using a tentative cursor so
   * fragmented TCP chunks never advance `this.offset` or mutate zlib stream state.
   */
  private tryParseTightRect(
    x: number,
    y: number,
    w: number,
    h: number,
  ): 'ok' | 'incomplete' | 'error' {
    const pixels = w * h;
    if (pixels > MAX_RECT_PIXELS) {
      this.fail(`RFB Tight rectangle too large (${w}x${h})`);
      return 'error';
    }
    const end = this.buf.byteLength;
    let p = this.offset + 12;
    if (p >= end) return 'incomplete';

    const compCtl = this.buf[p++] ?? 0;
    const mode = (compCtl >>> 4) & 0x0f;

    const applyResets = (): void => {
      for (let s = 0; s < 4; s++) {
        if ((compCtl & (1 << s)) !== 0) {
          this.tightInflaters[s]?.reset();
        }
      }
    };

    if (mode === 8) {
      // FillCompression: 1 TPIXEL (R, G, B)
      if (p + 3 > end) return 'incomplete';
      const r = this.buf[p++] ?? 0;
      const g = this.buf[p++] ?? 0;
      const b = this.buf[p++] ?? 0;
      this.offset = p;
      applyResets();
      this.tightFillRects++;
      this.currentFrameRects.push({ kind: 'fill', x, y, width: w, height: h, r, g, b });
      return 'ok';
    }

    if (mode === 9) {
      // JpegCompression: compact length + raw JPEG bytes
      const cl = readCompactLength(this.buf, p, end);
      if (!cl) return 'incomplete';
      p = cl.nextPos;
      if (p + cl.len > end) return 'incomplete';
      const jpeg = this.buf.slice(p, p + cl.len);
      this.offset = p + cl.len;
      applyResets();
      this.tightJpegRects++;
      this.currentFrameRects.push({ kind: 'jpeg', x, y, width: w, height: h, jpeg });
      return 'ok';
    }

    if (mode > 7) {
      this.fail(`Unsupported RFB Tight compression mode ${mode}`);
      return 'error';
    }

    // BasicCompression (modes 0..7)
    const streamId = mode & 0x03;
    const readFilter = (mode & 0x04) !== 0;
    let filterId = 0;
    if (readFilter) {
      if (p >= end) return 'incomplete';
      filterId = this.buf[p++] ?? 0;
    }

    let paletteStart = 0;
    let numColors = 0;
    let uncompressedLen: number;

    if (filterId === 0 || filterId === 2) {
      // CopyFilter (0) or GradientFilter (2): 3 bytes per TPIXEL
      uncompressedLen = pixels * 3;
    } else if (filterId === 1) {
      // PaletteFilter (1): numColorsMinusOne (u8) + numColors * 3 TPIXEL bytes
      if (p >= end) return 'incomplete';
      numColors = (this.buf[p++] ?? 0) + 1;
      const palBytes = numColors * 3;
      if (p + palBytes > end) return 'incomplete';
      paletteStart = p;
      p += palBytes;
      uncompressedLen = numColors <= 2 ? ((w + 7) >> 3) * h : pixels;
    } else {
      this.fail(`Unsupported RFB Tight filter id ${filterId}`);
      return 'error';
    }

    let payloadStart: number;
    let payloadLen: number;
    let isCompressed: boolean;

    if (uncompressedLen < 12) {
      if (p + uncompressedLen > end) return 'incomplete';
      payloadStart = p;
      payloadLen = uncompressedLen;
      p += uncompressedLen;
      isCompressed = false;
    } else {
      const cl = readCompactLength(this.buf, p, end);
      if (!cl) return 'incomplete';
      p = cl.nextPos;
      if (p + cl.len > end) return 'incomplete';
      payloadStart = p;
      payloadLen = cl.len;
      p += cl.len;
      isCompressed = true;
    }

    // All bytes verified present! Commit cursor & stream resets now.
    const palette =
      filterId === 1 ? this.buf.subarray(paletteStart, paletteStart + numColors * 3) : null;
    const wirePayload = this.buf.subarray(payloadStart, payloadStart + payloadLen);
    this.offset = p;
    applyResets();

    let data: Uint8Array;
    if (isCompressed) {
      const inflater = this.tightInflaters[streamId];
      if (!inflater) {
        this.fail(`Invalid Tight zlib stream ${streamId}`);
        return 'error';
      }
      try {
        data = inflater.inflate(wirePayload, uncompressedLen);
      } catch (err) {
        this.fail(
          err instanceof Error
            ? `Tight zlib inflate failed: ${err.message}`
            : 'Tight inflate failed',
        );
        return 'error';
      }
    } else {
      data = wirePayload;
    }

    if (data.byteLength < uncompressedLen) {
      this.fail(
        `Truncated Tight payload (expected ${uncompressedLen} bytes, got ${data.byteLength})`,
      );
      return 'error';
    }

    const rgba = new Uint8ClampedArray(pixels * 4);
    if (filterId === 0) {
      // CopyFilter: RGB -> RGBA
      for (let s = 0, d = 0; d < rgba.byteLength; s += 3, d += 4) {
        rgba[d] = data[s] ?? 0;
        rgba[d + 1] = data[s + 1] ?? 0;
        rgba[d + 2] = data[s + 2] ?? 0;
        rgba[d + 3] = 255;
      }
    } else if (filterId === 1 && palette) {
      // PaletteFilter
      if (numColors <= 2) {
        const rowBytes = (w + 7) >> 3;
        const r0 = palette[0] ?? 0;
        const g0 = palette[1] ?? 0;
        const b0 = palette[2] ?? 0;
        const r1 = numColors === 2 ? (palette[3] ?? 0) : r0;
        const g1 = numColors === 2 ? (palette[4] ?? 0) : g0;
        const b1 = numColors === 2 ? (palette[5] ?? 0) : b0;
        for (let row = 0; row < h; row++) {
          const rowOff = row * rowBytes;
          let d = row * w * 4;
          for (let col = 0; col < w; col++) {
            const bit = ((data[rowOff + (col >> 3)] ?? 0) >>> (7 - (col & 7))) & 1;
            rgba[d++] = bit ? r1 : r0;
            rgba[d++] = bit ? g1 : g0;
            rgba[d++] = bit ? b1 : b0;
            rgba[d++] = 255;
          }
        }
      } else {
        for (let i = 0, d = 0; i < pixels; i++, d += 4) {
          const po = (data[i] ?? 0) * 3;
          rgba[d] = palette[po] ?? 0;
          rgba[d + 1] = palette[po + 1] ?? 0;
          rgba[d + 2] = palette[po + 2] ?? 0;
          rgba[d + 3] = 255;
        }
      }
    } else {
      // GradientFilter (2)
      let prevRow = new Uint8Array(w * 3);
      let curRow = new Uint8Array(w * 3);
      let inIdx = 0;
      let outIdx = 0;
      for (let row = 0; row < h; row++) {
        for (let col = 0; col < w; col++) {
          const c3 = col * 3;
          for (let ch = 0; ch < 3; ch++) {
            const top = row > 0 ? (prevRow[c3 + ch] ?? 0) : 0;
            const left = col > 0 ? (curRow[c3 - 3 + ch] ?? 0) : 0;
            const topLeft = row > 0 && col > 0 ? (prevRow[c3 - 3 + ch] ?? 0) : 0;
            let est = top + left - topLeft;
            if (est < 0) est = 0;
            else if (est > 255) est = 255;
            const val = (est + (data[inIdx++] ?? 0)) & 0xff;
            curRow[c3 + ch] = val;
            rgba[outIdx + ch] = val;
          }
          rgba[outIdx + 3] = 255;
          outIdx += 4;
        }
        const tmp = prevRow;
        prevRow = curRow;
        curRow = tmp;
      }
    }

    this.tightBasicRects++;
    this.currentFrameRects.push({ kind: 'raw', x, y, width: w, height: h, rgba });
    return 'ok';
  }
}
