/**
 * Centralized feature-flag table for OpenMobileGuac v2 VNC streaming optimizations.
 *
 * Every performance optimization (Opt-1 through Opt-6) can be toggled individually so the
 * A/B benchmark suite (`app/src/bench/v2AbBench.ts`) can measure each change in strict
 * isolation (`A = false` vs `B = true`) as well as the full composite v1.2.1 vs v2 stack.
 */

export interface V2PerformanceFlags {
  /**
   * Opt-1: FastWebSocketTunnel — replaces vendored `Guacamole.WebSocketTunnel` (`Guacamole.Parser`
   * per-element regex + 3x per-message `setTimeout`/`clearTimeout`) with `FastGuacParser`,
   * single 500 ms interval liveness timer, and microtask outbound instruction coalescing.
   */
  readonly fastWebSocketTunnel: boolean;
  /**
   * Opt-2: Fast Base64 decoding — uses native SIMD `Uint8Array.fromBase64` (Safari 18.2+ /
   * iOS WKWebView & modern V8) with a zero-intermediate-string 256-entry `Int8Array` LUT fallback
   * instead of `atob()` + JS `charCodeAt` loop.
   */
  readonly fastBase64Decode: boolean;
  /**
   * Opt-3: Direct layer flush & tile decode fast path — eliminates redundant `setChannelMask`
   * writes via per-layer mask caching, executes settled `drawImage`/`copy`/`rect`/`fillColor`
   * directly on `Layer` (bypassing `Display.js`'s second `Task`/`Frame` closure queue when
   * statistics are inactive), and feeds `Uint8Array` BufferSource directly to `ImageDecoder`
   * instead of constructing a WHATWG `ReadableStream` per VNC tile.
   */
  readonly directLayerFlush: boolean;
  /**
   * Opt-4: Zero-thrash hot path — `display.showCursor(false)` detaches the hidden software cursor
   * layer, zero-alloc `SyncGovernor.markInboundActivity`, batched traffic-counter timestamping,
   * on-demand `display.statisticWindow` (active only while InfoSheet polls), and zero-copy
   * `captureDisplayCanvas()` for PiP triggered on frame flush.
   */
  readonly zeroThrashHotPath: boolean;
  /**
   * Opt-5: ASCII `blob` O(1) parser fast path — skips UTF-16 surrogate scanning in O(1) whenever
   * the current Guacamole opcode is `blob` (strictly ASCII Base64), even inside coalesced batches
   * containing emoji/non-ASCII clipboard or cursor payloads.
   */
  readonly asciiBlobFastPath: boolean;
  /**
   * Opt-6: Native bridge coalescing — coalesces inbound WebSocket frames into a single
   * self-delimiting Guacamole payload string (capped at 256 KB per bridge crossing) and
   * coalesces same-tick outbound instructions into one WebSocket frame on `NativeBridgeTunnel`.
   */
  readonly nativeBridgeCoalescing: boolean;
  /**
   * Opt-7 (v2.1): Off-main-thread Web Worker tile decode — decodes Base64 chunks + JPEG/PNG/WebP
   * bitmaps inside a dedicated module Worker and transfers zero-copy `ImageBitmap` objects back
   * to the main thread so 120 Hz touch/scroll/keyboard gestures stay jank-free.
   */
  readonly offMainThreadTileDecode: boolean;
  /**
   * Opt-8 (v2.1): Opaque `{ alpha: false }` primary framebuffer — creates layer 0's 2D canvas
   * context with `{ alpha: false }` (while preserving `{ alpha: true }` for cursor/offscreen
   * layers) to eliminate full-screen GPU alpha-blending on every Metal/Skia repaint.
   */
  readonly opaquePrimaryLayer: boolean;
  /**
   * Opt-9 (v2.4): Direct-to-worker loopback binary WebSocket — binds `PinnedTls.openTcp({ loopback: true })`
   * straight into `rfbWorker.ts` over an authenticated `127.0.0.1` RFC 6455 binary WebSocket
   * (zero Base64, zero Capacitor JSON bridge crossings, automatic fallback to classic `ackTcp`).
   */
  readonly directWorkerLoopback: boolean;
  /**
   * Opt-10 (v2.4): `OffscreenCanvas` direct worker painting — transfers a dedicated display
   * `<canvas>` into `rfbWorker.ts` so `fill`, `copy`, `raw`, and `TightJPEG` `ImageBitmap` rects
   * paint directly on the worker thread with zero main-thread pixel blits.
   */
  readonly offscreenWorkerCanvas: boolean;
  /**
   * Opt-11 (v2.4): Flat-buffer, inlined, 10-bit Huffman + `copyWithin`/`fill` LZ77 `ZlibInflater`
   * eliminating per-byte circular window dual-writes and per-symbol closure overhead.
   */
  readonly fastFlatZlib: boolean;
}

/** v1.2.1 baseline: every v2 optimization disabled. */
export const V1_BASELINE_FLAGS: V2PerformanceFlags = Object.freeze({
  fastWebSocketTunnel: false,
  fastBase64Decode: false,
  directLayerFlush: false,
  zeroThrashHotPath: false,
  asciiBlobFastPath: false,
  nativeBridgeCoalescing: false,
  offMainThreadTileDecode: false,
  opaquePrimaryLayer: false,
  directWorkerLoopback: false,
  offscreenWorkerCanvas: false,
  fastFlatZlib: false,
});

/** v2.4 candidate: all A/B-proven winners enabled (Opt-5 dropped per A/B data: 0.90x on V8). */
export const V2_CANDIDATE_FLAGS: V2PerformanceFlags = Object.freeze({
  fastWebSocketTunnel: true,
  fastBase64Decode: true,
  directLayerFlush: true,
  zeroThrashHotPath: true,
  asciiBlobFastPath: false,
  nativeBridgeCoalescing: true,
  offMainThreadTileDecode: true,
  opaquePrimaryLayer: true,
  directWorkerLoopback: true,
  offscreenWorkerCanvas: true,
  fastFlatZlib: true,
});

let activeFlags: V2PerformanceFlags = V2_CANDIDATE_FLAGS;

/** Returns the currently active v2 optimization flags. */
export function getV2Flags(): V2PerformanceFlags {
  return activeFlags;
}

/** Replaces or patches the active v2 optimization flags (primarily for A/B benchmarks & tests). */
export function setV2Flags(patch: Partial<V2PerformanceFlags>): V2PerformanceFlags {
  activeFlags = Object.freeze({ ...activeFlags, ...patch });
  return activeFlags;
}

/** Resets active flags to the default v2 candidate profile. */
export function resetV2Flags(): void {
  activeFlags = V2_CANDIDATE_FLAGS;
}

/** Runs `fn` synchronously with `flags` active and restores previous flags in `finally`. */
export function withV2Flags<T>(flags: Partial<V2PerformanceFlags>, fn: () => T): T {
  const prev = activeFlags;
  activeFlags = Object.freeze({ ...prev, ...flags });
  try {
    return fn();
  } finally {
    activeFlags = prev;
  }
}

/** Runs an async `fn` with `flags` active and restores previous flags in `finally`. */
export async function withV2FlagsAsync<T>(
  flags: Partial<V2PerformanceFlags>,
  fn: () => Promise<T>,
): Promise<T> {
  const prev = activeFlags;
  activeFlags = Object.freeze({ ...prev, ...flags });
  try {
    return await fn();
  } finally {
    activeFlags = prev;
  }
}
