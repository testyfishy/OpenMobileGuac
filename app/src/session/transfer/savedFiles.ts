/**
 * Pure helpers for files received from the remote and written to the device (FIL-1): free
 * names in the Downloads folder, the marker for incomplete files, the stream download URL
 * and progress counters. No Capacitor or DOM imports.
 */

import { getV2Flags } from '../../core/v2Flags.ts';

/** Incomplete files: hidden (leading dot) and marked `.part`, removed on failure and at start. */
const PART_PREFIX = '.omg-';
const PART_SUFFIX = '.part';

export function partFileName(finalName: string, random: string): string {
  return `${PART_PREFIX}${random}-${finalName}${PART_SUFFIX}`;
}

export function isPartFileName(name: string): boolean {
  return name.startsWith(PART_PREFIX) && name.endsWith(PART_SUFFIX);
}

/**
 * Names to try for `name` in a folder that may already have it: `name`, then
 * `base (2).ext`, `base (3).ext`, … up to `max` candidates.
 */
export function candidateNames(name: string, max = 50): string[] {
  const dot = name.lastIndexOf('.');
  const hasExt = dot > 0 && name.length - dot <= 10;
  const base = hasExt ? name.slice(0, dot) : name;
  const ext = hasExt ? name.slice(dot) : '';
  const out = [name];
  for (let i = 2; out.length < max; i++) out.push(`${base} (${i})${ext}`);
  return out;
}

/**
 * The web application's stream download endpoint (guacamole-client 1.6.0
 * `rest/tunnel/TunnelResource.java` `@Path("streams/{index}/{filename}")`, used by
 * `tunnelService.js` `downloadStream`). The filename only names the response; upstream
 * replaces path separators (`sanitizeFilename`). The token goes in the `Guacamole-Token`
 * header, which the REST API reads before the `token` query parameter
 * (docs/protocol-notes.md §1.2), so it stays out of URLs and native logs.
 */
export function streamDownloadUrl(
  baseUrl: string,
  tunnelUuid: string,
  streamIndex: number,
  filename: string,
): string {
  const base = baseUrl.replace(/\/+$/, '');
  const name = filename.replace(/[\\/]/g, '_') || 'download';
  return (
    `${base}/api/session/tunnels/${encodeURIComponent(tunnelUuid)}` +
    `/streams/${encodeURIComponent(String(streamIndex))}/${encodeURIComponent(name)}`
  );
}

const TWO_32 = 2 ** 32;

/**
 * Android's plugin counts downloaded bytes in a 32-bit `Int`, which wraps past 2 GiB (to
 * negative, then back up). Turns the raw value into a monotonic total, given the previous
 * total, assuming progress events come at least every 4 GiB (they come every 100 ms).
 */
export function unwrapByteCounter(previous: number, raw: number): number {
  if (!Number.isFinite(raw)) return previous;
  let v = raw < 0 ? raw + TWO_32 : raw;
  while (v + TWO_32 / 2 < previous) v += TWO_32;
  return Math.max(previous, v);
}

/**
 * 256-entry ASCII → 6-bit Base64 decode table:
 * - 0..63: valid Base64 sextet
 * - -2: ASCII whitespace (\t, \n, \f, \r, ' ')
 * - -3: '=' padding
 * - -1: invalid character
 */
const B64_LUT = new Int8Array(256).fill(-1);
{
  const alpha = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  for (let i = 0; i < alpha.length; i++) B64_LUT[alpha.charCodeAt(i)] = i;
  B64_LUT[0x3d] = -3; // '='
  B64_LUT[0x20] = -2; // ' '
  B64_LUT[0x09] = -2; // '\t'
  B64_LUT[0x0a] = -2; // '\n'
  B64_LUT[0x0c] = -2; // '\f'
  B64_LUT[0x0d] = -2; // '\r'
}

const nativeFromBase64: ((input: string) => Uint8Array<ArrayBuffer>) | null =
  typeof (Uint8Array as unknown as { fromBase64?: unknown }).fromBase64 === 'function'
    ? (s: string) =>
        (
          Uint8Array as unknown as { fromBase64: (input: string) => Uint8Array<ArrayBuffer> }
        ).fromBase64(s)
    : null;

/** Legacy v1.2.1 Base64 decoder (`atob` + JS `charCodeAt` loop), kept for A/B benchmarking. */
export function base64ToBytesLegacy(data: string): Uint8Array<ArrayBuffer> {
  const bin = atob(data);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

/**
 * Zero-intermediate-string 256-entry `Int8Array` LUT Base64 decoder.
 * Decodes directly from UTF-16 input into the target `Uint8Array` in 4-char → 3-byte strides
 * without creating an intermediate `atob()` binary string.
 */
export function base64ToBytesLut(data: string): Uint8Array<ArrayBuffer> {
  const len = data.length;
  if (len === 0) return new Uint8Array(0);

  // Fast path: clean RFC 4648 base64 (no whitespace, multiple of 4 — true for 100% of guacd blobs).
  if ((len & 3) === 0) {
    let pad = 0;
    if (data.charCodeAt(len - 1) === 0x3d) pad++;
    if (len >= 2 && data.charCodeAt(len - 2) === 0x3d) pad++;
    const outLen = (len >>> 2) * 3 - pad;
    const out = new Uint8Array(outLen);
    const fullEnd = pad > 0 ? len - 4 : len;
    let i = 0;
    let o = 0;
    let invalid = false;

    while (i < fullEnd) {
      const c0 = data.charCodeAt(i);
      const c1 = data.charCodeAt(i + 1);
      const c2 = data.charCodeAt(i + 2);
      const c3 = data.charCodeAt(i + 3);
      if ((c0 | c1 | c2 | c3) > 127) {
        invalid = true;
        break;
      }
      const v0 = B64_LUT[c0] ?? -1;
      const v1 = B64_LUT[c1] ?? -1;
      const v2 = B64_LUT[c2] ?? -1;
      const v3 = B64_LUT[c3] ?? -1;
      if ((v0 | v1 | v2 | v3) < 0) {
        invalid = true;
        break;
      }
      const n = (v0 << 18) | (v1 << 12) | (v2 << 6) | v3;
      out[o] = (n >>> 16) & 0xff;
      out[o + 1] = (n >>> 8) & 0xff;
      out[o + 2] = n & 0xff;
      i += 4;
      o += 3;
    }

    if (!invalid) {
      if (pad === 1) {
        const c0 = data.charCodeAt(i);
        const c1 = data.charCodeAt(i + 1);
        const c2 = data.charCodeAt(i + 2);
        if ((c0 | c1 | c2) <= 127) {
          const v0 = B64_LUT[c0] ?? -1;
          const v1 = B64_LUT[c1] ?? -1;
          const v2 = B64_LUT[c2] ?? -1;
          if ((v0 | v1 | v2) >= 0) {
            const n = (v0 << 18) | (v1 << 12) | (v2 << 6);
            out[o] = (n >>> 16) & 0xff;
            out[o + 1] = (n >>> 8) & 0xff;
            return out;
          }
        }
      } else if (pad === 2) {
        const c0 = data.charCodeAt(i);
        const c1 = data.charCodeAt(i + 1);
        if ((c0 | c1) <= 127) {
          const v0 = B64_LUT[c0] ?? -1;
          const v1 = B64_LUT[c1] ?? -1;
          if ((v0 | v1) >= 0) {
            const n = (v0 << 18) | (v1 << 12);
            out[o] = (n >>> 16) & 0xff;
            return out;
          }
        }
      } else {
        return out;
      }
    }
  }

  // Slow path: whitespace or unpadded/malformed input — defer to `base64ToBytesLegacy` for
  // identical WHATWG `atob` validation & error semantics.
  return base64ToBytesLegacy(data);
}

/**
 * v2 Opt-2 fast Base64 decoder: uses native C++/SIMD `Uint8Array.fromBase64` when available
 * (Safari 18.2+ / iOS WKWebView / modern V8 — 4.0x faster in A/B), falling back directly to
 * C++-backed `atob()` (`base64ToBytesLegacy`) on older engines where a JS LUT is slower.
 */
export function base64ToBytesFast(data: string): Uint8Array<ArrayBuffer> {
  if (data.length === 0) return new Uint8Array(0);
  if (nativeFromBase64 !== null) {
    return nativeFromBase64(data);
  }
  return base64ToBytesLegacy(data);
}

/** Base64 (a `blob` instruction's payload) to bytes. */
export function base64ToBytes(data: string): Uint8Array<ArrayBuffer> {
  return getV2Flags().fastBase64Decode ? base64ToBytesFast(data) : base64ToBytesLegacy(data);
}

/** Bytes to base64, in slices so a large chunk never builds a huge argument list. */
export function bytesToBase64(bytes: Uint8Array): string {
  let bin = '';
  const STEP = 0x8000;
  for (let i = 0; i < bytes.length; i += STEP) {
    bin += String.fromCharCode(...bytes.subarray(i, i + STEP));
  }
  return btoa(bin);
}
