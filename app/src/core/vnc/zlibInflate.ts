/**
 * Synchronous RFC 1950 (zlib) + RFC 1951 (DEFLATE) persistent-dictionary inflater.
 *
 * Built specifically for RFB/VNC `ZRLE` (1 persistent stream) and `Tight` (4 persistent,
 * resettable streams) where each rectangle is flushed with `Z_SYNC_FLUSH` and reuses the
 * 32 KiB sliding window from previous rectangles. Synchronous execution avoids WebKit
 * `DecompressionStream` async `Z_SYNC_FLUSH` stalls and requires zero external dependencies.
 *
 * v2.4 (Opt-11) `FastZlibInflater`:
 * - Single persistent flat `Uint8Array` with a 32 KiB sliding-dictionary prefix (zero per-byte
 *   circular window dual-writes; one native `copyWithin` at the end of `inflate()`).
 * - 10-bit primary Huffman lookup table (`Int32Array(1024)`) + zero-allocation reusable dynamic
 *   Huffman tables.
 * - Inlined bit-buffer refill & symbol decode directly inside the tight decode loop so V8/JSC
 *   keep `pos`, `bitBuf`, `bitCount`, `outPos`, and `outCap` in registers.
 * - Native `buf.fill` for `distance === 1` RLE fills and `buf.copyWithin` for non-overlapping
 *   `length >= 16` LZ77 copies.
 */

import { getV2Flags } from '../v2Flags.ts';

const WINDOW_SIZE = 32768;
const WINDOW_MASK = WINDOW_SIZE - 1;
const DEFAULT_MAX_OUTPUT = 64 * 1024 * 1024;
const SHRINK_THRESHOLD = 4 * 1024 * 1024;

const CL_ORDER = new Uint8Array([16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15]);

const LEN_BASE = new Uint16Array([
  3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131,
  163, 195, 227, 258,
]);

const LEN_EXTRA = new Uint8Array([
  0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
]);

const DIST_BASE = new Uint16Array([
  1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049,
  3073, 4097, 6145, 8193, 12289, 16385, 24577,
]);

const DIST_EXTRA = new Uint8Array([
  0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
]);

// ---- Legacy v2.3 9-bit Huffman tables (kept for A/B benchmarking) -----------------------

const LEGACY_FAST_BITS = 9;
const LEGACY_FAST_SIZE = 1 << LEGACY_FAST_BITS;
const LEGACY_FAST_MASK = LEGACY_FAST_SIZE - 1;

const BIT_REV9 = new Uint16Array(LEGACY_FAST_SIZE);
for (let i = 0; i < LEGACY_FAST_SIZE; i++) {
  let v = i;
  let r = 0;
  for (let b = 0; b < LEGACY_FAST_BITS; b++) {
    r = (r << 1) | (v & 1);
    v >>>= 1;
  }
  BIT_REV9[i] = r;
}

interface LegacyHuffmanTable {
  readonly fast: Uint32Array;
  readonly counts: Uint16Array;
  readonly symbols: Uint16Array;
  readonly maxBits: number;
}

function buildLegacyHuffman(lengths: Uint8Array, numSymbols: number): LegacyHuffmanTable {
  const counts = new Uint16Array(16);
  let maxBits = 0;
  for (let i = 0; i < numSymbols; i++) {
    const len = lengths[i] ?? 0;
    if (len > 0) {
      counts[len] = (counts[len] ?? 0) + 1;
      if (len > maxBits) maxBits = len;
    }
  }

  const offsets = new Uint16Array(16);
  let total = 0;
  for (let bits = 1; bits <= 15; bits++) {
    offsets[bits] = total;
    total += counts[bits] ?? 0;
  }

  const symbols = new Uint16Array(total);
  const nextOff = new Uint16Array(offsets);
  for (let sym = 0; sym < numSymbols; sym++) {
    const len = lengths[sym] ?? 0;
    if (len > 0) {
      const idx = nextOff[len] ?? 0;
      symbols[idx] = sym;
      nextOff[len] = idx + 1;
    }
  }

  const fast = new Uint32Array(LEGACY_FAST_SIZE);
  let code = 0;
  let symIdx = 0;
  for (let bits = 1; bits <= maxBits; bits++) {
    code <<= 1;
    const count = counts[bits] ?? 0;
    if (bits <= LEGACY_FAST_BITS) {
      const shift = LEGACY_FAST_BITS - bits;
      const step = 1 << bits;
      for (let i = 0; i < count; i++) {
        const sym = symbols[symIdx++] ?? 0;
        const entry = (bits << 16) | sym;
        const rev = (BIT_REV9[code << shift] ?? 0) & (step - 1);
        for (let fill = rev; fill < LEGACY_FAST_SIZE; fill += step) {
          fast[fill] = entry;
        }
        code++;
      }
    } else {
      symIdx += count;
      code += count;
    }
  }

  return { fast, counts, symbols, maxBits };
}

const LEGACY_FIXED_LIT_TABLE: LegacyHuffmanTable = (() => {
  const lens = new Uint8Array(288);
  lens.fill(8, 0, 144);
  lens.fill(9, 144, 256);
  lens.fill(7, 256, 280);
  lens.fill(8, 280, 288);
  return buildLegacyHuffman(lens, 288);
})();

const LEGACY_FIXED_DIST_TABLE: LegacyHuffmanTable = (() => {
  const lens = new Uint8Array(32);
  lens.fill(5);
  return buildLegacyHuffman(lens, 32);
})();

/**
 * Baseline v2.3 persistent zlib inflater (dual-write circular window + per-symbol closures).
 * Retained for deterministic A/B benchmarking (`app/src/bench/v24AbBench.ts`) and flag fallback.
 */
export class LegacyZlibInflater {
  private readonly window = new Uint8Array(WINDOW_SIZE);
  private winPos = 0;
  private headerRead = false;
  private finished = false;
  private readonly maxOutputBytes: number;

  constructor(maxOutputBytes = DEFAULT_MAX_OUTPUT) {
    this.maxOutputBytes = maxOutputBytes;
  }

  reset(): void {
    this.winPos = 0;
    this.headerRead = false;
    this.finished = false;
  }

  inflate(input: Uint8Array, expectedBytes = 0): Uint8Array<ArrayBuffer> {
    if (input.byteLength === 0) return new Uint8Array(0);
    if (this.finished) throw new Error('Zlib stream already finished');

    let pos = 0;
    const end = input.byteLength;

    if (!this.headerRead) {
      if (end < 2) throw new Error('Truncated zlib header');
      const cmf = input[0] ?? 0;
      const flg = input[1] ?? 0;
      if ((cmf & 0x0f) !== 8 || ((cmf << 8) | flg) % 31 !== 0) {
        throw new Error('Invalid zlib header');
      }
      pos = 2;
      if ((flg & 0x20) !== 0) {
        if (end < 6) throw new Error('Truncated zlib preset dictionary header');
        pos = 6;
      }
      this.headerRead = true;
    }

    let out = new Uint8Array(
      Math.max(256, expectedBytes > 0 ? expectedBytes : input.byteLength * 4),
    );
    let outLen = 0;

    const ensureOut = (extra: number): void => {
      const needed = outLen + extra;
      if (needed > this.maxOutputBytes) {
        throw new Error('Zlib inflated payload exceeds maximum allowed size');
      }
      if (needed <= out.byteLength) return;
      let nextSize = out.byteLength * 2;
      while (nextSize < needed) nextSize *= 2;
      const grown = new Uint8Array(Math.min(this.maxOutputBytes, nextSize));
      grown.set(out.subarray(0, outLen), 0);
      out = grown;
    };

    let bitBuf = 0;
    let bitCount = 0;

    const fillBits = (need: number): void => {
      while (bitCount < need && pos < end) {
        bitBuf |= (input[pos++] ?? 0) << bitCount;
        bitCount += 8;
      }
    };

    const readBits = (n: number): number => {
      if (n === 0) return 0;
      fillBits(n);
      if (bitCount < n) throw new Error('Unexpected end of DEFLATE bitstream');
      const v = bitBuf & ((1 << n) - 1);
      bitBuf >>>= n;
      bitCount -= n;
      return v;
    };

    const decodeSymbol = (table: LegacyHuffmanTable): number => {
      fillBits(table.maxBits);
      const fastEntry = table.fast[bitBuf & LEGACY_FAST_MASK] ?? 0;
      if (fastEntry !== 0) {
        const len = fastEntry >>> 16;
        if (bitCount < len) throw new Error('Unexpected end of Huffman code');
        bitBuf >>>= len;
        bitCount -= len;
        return fastEntry & 0xffff;
      }
      let code = 0;
      let first = 0;
      let index = 0;
      for (let bits = 1; bits <= table.maxBits; bits++) {
        if (bitCount === 0) {
          if (pos >= end) throw new Error('Unexpected end of long Huffman code');
          bitBuf = input[pos++] ?? 0;
          bitCount = 8;
        }
        code = (code << 1) | (bitBuf & 1);
        bitBuf >>>= 1;
        bitCount--;
        const count = table.counts[bits] ?? 0;
        if (code - count < first) {
          return table.symbols[index + (code - first)] ?? 0;
        }
        index += count;
        first = (first + count) << 1;
      }
      throw new Error('Invalid DEFLATE Huffman code');
    };

    const win = this.window;
    let winPos = this.winPos;

    while (pos < end || bitCount > 0) {
      if (pos >= end && bitCount < 8 && bitBuf === 0) break;
      const bfinal = readBits(1);
      const btype = readBits(2);

      if (btype === 0) {
        const discard = bitCount & 7;
        bitBuf >>>= discard;
        bitCount -= discard;
        while (bitCount >= 8) {
          pos--;
          bitCount -= 8;
        }
        bitBuf = 0;
        bitCount = 0;

        if (pos + 4 > end) throw new Error('Truncated DEFLATE stored block header');
        const len = (input[pos] ?? 0) | ((input[pos + 1] ?? 0) << 8);
        const nlen = (input[pos + 2] ?? 0) | ((input[pos + 3] ?? 0) << 8);
        pos += 4;
        if ((len ^ 0xffff) !== nlen) throw new Error('Invalid DEFLATE stored block length');
        if (pos + len > end) throw new Error('Truncated DEFLATE stored block payload');
        if (len > 0) {
          ensureOut(len);
          for (let i = 0; i < len; i++) {
            const byte = input[pos++] ?? 0;
            out[outLen++] = byte;
            win[winPos] = byte;
            winPos = (winPos + 1) & WINDOW_MASK;
          }
        }
      } else if (btype === 1 || btype === 2) {
        let litTable: LegacyHuffmanTable;
        let distTable: LegacyHuffmanTable;

        if (btype === 1) {
          litTable = LEGACY_FIXED_LIT_TABLE;
          distTable = LEGACY_FIXED_DIST_TABLE;
        } else {
          const hlit = readBits(5) + 257;
          const hdist = readBits(5) + 1;
          const hclen = readBits(4) + 4;
          const clLens = new Uint8Array(19);
          for (let i = 0; i < hclen; i++) {
            clLens[CL_ORDER[i] ?? 0] = readBits(3);
          }
          const clTable = buildLegacyHuffman(clLens, 19);

          const totalCodes = hlit + hdist;
          const codeLens = new Uint8Array(totalCodes);
          let idx = 0;
          while (idx < totalCodes) {
            const sym = decodeSymbol(clTable);
            if (sym < 16) {
              codeLens[idx++] = sym;
            } else if (sym === 16) {
              if (idx === 0) throw new Error('Invalid repeat code at start of Huffman table');
              const rep = readBits(2) + 3;
              const prev = codeLens[idx - 1] ?? 0;
              if (idx + rep > totalCodes) throw new Error('Huffman code length overflow');
              codeLens.fill(prev, idx, idx + rep);
              idx += rep;
            } else if (sym === 17) {
              const rep = readBits(3) + 3;
              if (idx + rep > totalCodes) throw new Error('Huffman zero-run overflow');
              idx += rep;
            } else if (sym === 18) {
              const rep = readBits(7) + 11;
              if (idx + rep > totalCodes) throw new Error('Huffman long zero-run overflow');
              idx += rep;
            } else {
              throw new Error(`Invalid code-length symbol ${sym}`);
            }
          }
          litTable = buildLegacyHuffman(codeLens.subarray(0, hlit), hlit);
          distTable = buildLegacyHuffman(codeLens.subarray(hlit, totalCodes), hdist);
        }

        for (;;) {
          const sym = decodeSymbol(litTable);
          if (sym < 256) {
            ensureOut(1);
            out[outLen++] = sym;
            win[winPos] = sym;
            winPos = (winPos + 1) & WINDOW_MASK;
          } else if (sym === 256) {
            break;
          } else {
            const lenIdx = sym - 257;
            if (lenIdx < 0 || lenIdx >= LEN_BASE.length) {
              throw new Error(`Invalid DEFLATE length symbol ${sym}`);
            }
            const length = (LEN_BASE[lenIdx] ?? 0) + readBits(LEN_EXTRA[lenIdx] ?? 0);
            const distSym = decodeSymbol(distTable);
            if (distSym >= DIST_BASE.length) {
              throw new Error(`Invalid DEFLATE distance symbol ${distSym}`);
            }
            const distance = (DIST_BASE[distSym] ?? 0) + readBits(DIST_EXTRA[distSym] ?? 0);
            ensureOut(length);
            let src = (winPos - distance) & WINDOW_MASK;
            for (let i = 0; i < length; i++) {
              const byte = win[src] ?? 0;
              src = (src + 1) & WINDOW_MASK;
              out[outLen++] = byte;
              win[winPos] = byte;
              winPos = (winPos + 1) & WINDOW_MASK;
            }
          }
        }
      } else {
        throw new Error('Invalid DEFLATE block type 3');
      }

      if (bfinal === 1) {
        this.finished = true;
        break;
      }
      if (pos >= end && bitCount === 0) break;
    }

    this.winPos = winPos;
    return outLen === out.byteLength ? out : out.slice(0, outLen);
  }
}

// ---- Opt-11 (v2.4) Flat-Buffer 10-Bit Huffman Inflater ----------------------------------

const FAST_BITS = 10;
const FAST_SIZE = 1 << FAST_BITS;
const FAST_MASK = FAST_SIZE - 1;

const CL_FAST_BITS = 7;
const CL_FAST_SIZE = 1 << CL_FAST_BITS;
const CL_FAST_MASK = CL_FAST_SIZE - 1;

/** Precomputed 10-bit reversal table for O(1) LSB-first Huffman lookup table construction. */
const BIT_REV10 = new Uint16Array(FAST_SIZE);
for (let i = 0; i < FAST_SIZE; i++) {
  let v = i;
  let r = 0;
  for (let b = 0; b < FAST_BITS; b++) {
    r = (r << 1) | (v & 1);
    v >>>= 1;
  }
  BIT_REV10[i] = r;
}

const SCRATCH_OFFSETS = new Uint16Array(16);

/**
 * Builds a canonical Huffman table directly into caller-owned typed arrays (zero allocation).
 * Packs `(litMaxBits | (firstAfterFast << 8) | (indexAfterFast << 20))` into the return value?
 * No: writes `[maxBits, firstAfterFast, indexAfterFast]` into `meta` so the >10-bit slow path
 * can skip bits 1..10 in O(1) via `BIT_REV10`!
 */
function buildFastHuffmanInto(
  lengths: Uint8Array,
  lengthOffset: number,
  numSymbols: number,
  fast: Int32Array,
  fastBits: number,
  counts: Uint16Array,
  symbols: Uint16Array,
  mode: 'cl' | 'lit' | 'dist',
  meta?: Int32Array,
): number {
  counts.fill(0);
  let maxBits = 0;
  for (let i = 0; i < numSymbols; i++) {
    const len = lengths[lengthOffset + i] as number;
    if (len > 0) {
      counts[len] = (counts[len] as number) + 1;
      if (len > maxBits) maxBits = len;
    }
  }

  const fastSize = 1 << fastBits;
  fast.fill(0, 0, fastSize);
  if (maxBits === 0) {
    if (meta) {
      meta[0] = 0;
      meta[1] = 0;
      meta[2] = 0;
    }
    return 0;
  }

  let total = 0;
  for (let bits = 1; bits <= maxBits; bits++) {
    SCRATCH_OFFSETS[bits] = total;
    total += counts[bits] as number;
  }

  for (let sym = 0; sym < numSymbols; sym++) {
    const len = lengths[lengthOffset + sym] as number;
    if (len > 0) {
      const idx = SCRATCH_OFFSETS[len] as number;
      symbols[idx] = sym;
      SCRATCH_OFFSETS[len] = idx + 1;
    }
  }

  let code = 0;
  let symIdx = 0;
  const maxFast = maxBits < fastBits ? maxBits : fastBits;
  for (let bits = 1; bits <= maxFast; bits++) {
    code <<= 1;
    const count = counts[bits] as number;
    const shift = FAST_BITS - bits;
    const step = 1 << bits;
    for (let i = 0; i < count; i++) {
      const sym = symbols[symIdx++] as number;
      let entry: number;
      if (mode === 'cl') {
        entry = (bits << 16) | sym;
      } else if (mode === 'lit') {
        if (sym < 256) {
          entry = (bits << 8) | sym;
        } else if (sym === 256) {
          entry = (1 << 31) | (bits << 13);
        } else if (sym <= 285) {
          const li = sym - 257;
          entry =
            (1 << 31) | (bits << 13) | ((LEN_EXTRA[li] as number) << 9) | (LEN_BASE[li] as number);
        } else {
          // Invalid length symbol (286/287) -> leave 0 so slow path rejects it cleanly
          entry = 0;
        }
      } else {
        if (sym < 30) {
          entry = (bits << 20) | ((DIST_EXTRA[sym] as number) << 15) | (DIST_BASE[sym] as number);
        } else {
          entry = 0;
        }
      }
      if (entry !== 0) {
        const rev = BIT_REV10[code << shift] as number;
        for (let fill = rev; fill < fastSize; fill += step) {
          fast[fill] = entry;
        }
      }
      code++;
    }
  }

  if (meta) {
    meta[0] = maxBits;
    // `code` is the next canonical code after bit length `maxFast` (10 when maxBits > 10);
    // shifting left by 1 gives `first` for bit length `FAST_BITS + 1` (11).
    meta[1] = code << 1;
    meta[2] = symIdx;
  }

  return maxBits;
}

const FAST_FIXED_LIT_FAST = new Int32Array(FAST_SIZE);
const FAST_FIXED_LIT_COUNTS = new Uint16Array(16);
const FAST_FIXED_LIT_SYMBOLS = new Uint16Array(288);
const FAST_FIXED_LIT_MAX_BITS = (() => {
  const lens = new Uint8Array(288);
  lens.fill(8, 0, 144);
  lens.fill(9, 144, 256);
  lens.fill(7, 256, 280);
  lens.fill(8, 280, 288);
  return buildFastHuffmanInto(
    lens,
    0,
    288,
    FAST_FIXED_LIT_FAST,
    FAST_BITS,
    FAST_FIXED_LIT_COUNTS,
    FAST_FIXED_LIT_SYMBOLS,
    'lit',
  );
})();

const FAST_FIXED_DIST_FAST = new Int32Array(FAST_SIZE);
const FAST_FIXED_DIST_COUNTS = new Uint16Array(16);
const FAST_FIXED_DIST_SYMBOLS = new Uint16Array(32);
const FAST_FIXED_DIST_MAX_BITS = (() => {
  const lens = new Uint8Array(32);
  lens.fill(5);
  return buildFastHuffmanInto(
    lens,
    0,
    32,
    FAST_FIXED_DIST_FAST,
    FAST_BITS,
    FAST_FIXED_DIST_COUNTS,
    FAST_FIXED_DIST_SYMBOLS,
    'dist',
  );
})();

/**
 * Opt-11 (v2.4) hyper-optimized flat-buffer persistent zlib inflater.
 */
export class FastZlibInflater {
  private buf: Uint8Array<ArrayBuffer> = new Uint8Array(0);
  private dictLen = 0;
  private headerRead = false;
  private finished = false;
  private readonly maxOutputBytes: number;

  // Zero-allocation reusable dynamic Huffman scratch tables
  private readonly clLens = new Uint8Array(19);
  private readonly clFast = new Int32Array(CL_FAST_SIZE);
  private readonly clCounts = new Uint16Array(16);
  private readonly clSymbols = new Uint16Array(19);
  private readonly codeLens = new Uint8Array(320);
  private readonly dynLitFast = new Int32Array(FAST_SIZE);
  private readonly dynLitCounts = new Uint16Array(16);
  private readonly dynLitSymbols = new Uint16Array(288);
  private readonly dynLitMeta = new Int32Array(3);
  private readonly dynDistFast = new Int32Array(FAST_SIZE);
  private readonly dynDistCounts = new Uint16Array(16);
  private readonly dynDistSymbols = new Uint16Array(32);
  private readonly dynDistMeta = new Int32Array(3);

  constructor(maxOutputBytes = DEFAULT_MAX_OUTPUT) {
    this.maxOutputBytes = maxOutputBytes;
  }

  reset(): void {
    this.dictLen = 0;
    this.headerRead = false;
    this.finished = false;
  }

  inflate(input: Uint8Array, expectedBytes = 0): Uint8Array<ArrayBuffer> {
    const end = input.byteLength;
    if (end === 0) return new Uint8Array(0);
    if (this.finished) throw new Error('Zlib stream already finished');

    let pos = 0;
    if (!this.headerRead) {
      if (end < 2) throw new Error('Truncated zlib header');
      const cmf = input[0] as number;
      const flg = input[1] as number;
      if ((cmf & 0x0f) !== 8 || ((cmf << 8) | flg) % 31 !== 0) {
        throw new Error('Invalid zlib header');
      }
      pos = 2;
      if ((flg & 0x20) !== 0) {
        if (end < 6) throw new Error('Truncated zlib preset dictionary header');
        pos = 6;
      }
      this.headerRead = true;
    }

    const outStart = this.dictLen;
    const maxPos = outStart + this.maxOutputBytes;
    const estOut = expectedBytes > 0 ? expectedBytes : end * 4;
    const initialNeed = Math.min(maxPos, Math.max(outStart + 256, outStart + estOut));

    let buf = this.buf;
    if (buf.byteLength < initialNeed) {
      const allocSize = Math.min(
        maxPos,
        Math.max(initialNeed, Math.min(maxPos, WINDOW_SIZE + 4096)),
      );
      const grown = new Uint8Array(allocSize);
      if (outStart > 0) grown.set(buf.subarray(0, outStart), 0);
      buf = grown;
      this.buf = grown;
    }
    let outPos = outStart;
    let outCap = buf.byteLength < maxPos ? buf.byteLength : maxPos;

    let bitBuf = 0;
    let bitCount = 0;

    while (pos < end || bitCount > 0) {
      if (pos >= end && bitCount < 8 && bitBuf === 0) break;

      while (bitCount < 3 && pos < end) {
        bitBuf |= (input[pos++] as number) << bitCount;
        bitCount += 8;
      }
      if (bitCount < 3) throw new Error('Unexpected end of DEFLATE bitstream');
      const bfinal = bitBuf & 1;
      const btype = (bitBuf >>> 1) & 3;
      bitBuf >>>= 3;
      bitCount -= 3;

      if (btype === 0) {
        // Stored (uncompressed) block: align to next byte boundary & rewind buffered whole bytes.
        bitCount -= bitCount & 7;
        while (bitCount >= 8) {
          pos--;
          bitCount -= 8;
        }
        bitBuf = 0;
        bitCount = 0;

        if (pos + 4 > end) throw new Error('Truncated DEFLATE stored block header');
        const len = (input[pos] as number) | ((input[pos + 1] as number) << 8);
        const nlen = (input[pos + 2] as number) | ((input[pos + 3] as number) << 8);
        pos += 4;
        if ((len ^ 0xffff) !== nlen) throw new Error('Invalid DEFLATE stored block length');
        if (pos + len > end) throw new Error('Truncated DEFLATE stored block payload');

        if (len > 0) {
          const req = outPos + len;
          if (req > outCap) {
            if (req > maxPos) {
              throw new Error('Zlib inflated payload exceeds maximum allowed size');
            }
            let nextCap = buf.byteLength * 2;
            if (nextCap === 0) nextCap = 256;
            while (nextCap < req) nextCap *= 2;
            if (nextCap > maxPos) nextCap = maxPos;
            const grown = new Uint8Array(nextCap);
            grown.set(buf.subarray(0, outPos), 0);
            buf = grown;
            this.buf = grown;
            outCap = nextCap;
          }
          buf.set(input.subarray(pos, pos + len), outPos);
          pos += len;
          outPos += len;
        }
      } else if (btype === 1 || btype === 2) {
        let litFast: Int32Array;
        let litCounts: Uint16Array;
        let litSymbols: Uint16Array;
        let litMaxBits: number;
        let litFirst11 = 0;
        let litIndex11 = 0;
        let distFast: Int32Array;
        let distCounts: Uint16Array;
        let distSymbols: Uint16Array;
        let distMaxBits: number;
        let distFirst11 = 0;
        let distIndex11 = 0;

        if (btype === 1) {
          litFast = FAST_FIXED_LIT_FAST;
          litCounts = FAST_FIXED_LIT_COUNTS;
          litSymbols = FAST_FIXED_LIT_SYMBOLS;
          litMaxBits = FAST_FIXED_LIT_MAX_BITS;
          distFast = FAST_FIXED_DIST_FAST;
          distCounts = FAST_FIXED_DIST_COUNTS;
          distSymbols = FAST_FIXED_DIST_SYMBOLS;
          distMaxBits = FAST_FIXED_DIST_MAX_BITS;
        } else {
          while (bitCount < 14 && pos < end) {
            bitBuf |= (input[pos++] as number) << bitCount;
            bitCount += 8;
          }
          if (bitCount < 14) throw new Error('Unexpected end of DEFLATE bitstream');
          const hlit = (bitBuf & 31) + 257;
          const hdist = ((bitBuf >>> 5) & 31) + 1;
          const hclen = ((bitBuf >>> 10) & 15) + 4;
          bitBuf >>>= 14;
          bitCount -= 14;

          const clLens = this.clLens;
          clLens.fill(0);
          for (let i = 0; i < hclen; i++) {
            if (bitCount < 3) {
              while (bitCount <= 24 && pos < end) {
                bitBuf |= (input[pos++] as number) << bitCount;
                bitCount += 8;
              }
              if (bitCount < 3) throw new Error('Unexpected end of DEFLATE bitstream');
            }
            clLens[CL_ORDER[i] as number] = bitBuf & 7;
            bitBuf >>>= 3;
            bitCount -= 3;
          }

          const clFast = this.clFast;
          buildFastHuffmanInto(
            clLens,
            0,
            19,
            clFast,
            CL_FAST_BITS,
            this.clCounts,
            this.clSymbols,
            'cl',
          );

          const totalCodes = hlit + hdist;
          const codeLens = this.codeLens;
          codeLens.fill(0, 0, totalCodes);
          let idx = 0;
          while (idx < totalCodes) {
            if (bitCount < 14) {
              while (bitCount <= 24 && pos < end) {
                bitBuf |= (input[pos++] as number) << bitCount;
                bitCount += 8;
              }
            }
            const clEntry = clFast[bitBuf & CL_FAST_MASK] as number;
            if (clEntry === 0) throw new Error('Invalid DEFLATE Huffman code');
            const clBits = clEntry >>> 16;
            if (bitCount < clBits) throw new Error('Unexpected end of Huffman code');
            bitBuf >>>= clBits;
            bitCount -= clBits;
            const sym = clEntry & 0xffff;

            if (sym < 16) {
              codeLens[idx++] = sym;
            } else if (sym === 16) {
              if (idx === 0) throw new Error('Invalid repeat code at start of Huffman table');
              if (bitCount < 2) {
                while (bitCount <= 24 && pos < end) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                if (bitCount < 2) throw new Error('Unexpected end of DEFLATE bitstream');
              }
              const rep = (bitBuf & 3) + 3;
              bitBuf >>>= 2;
              bitCount -= 2;
              if (idx + rep > totalCodes) throw new Error('Huffman code length overflow');
              codeLens.fill(codeLens[idx - 1] as number, idx, idx + rep);
              idx += rep;
            } else if (sym === 17) {
              if (bitCount < 3) {
                while (bitCount <= 24 && pos < end) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                if (bitCount < 3) throw new Error('Unexpected end of DEFLATE bitstream');
              }
              const rep = (bitBuf & 7) + 3;
              bitBuf >>>= 3;
              bitCount -= 3;
              if (idx + rep > totalCodes) throw new Error('Huffman zero-run overflow');
              idx += rep;
            } else if (sym === 18) {
              if (bitCount < 7) {
                while (bitCount <= 24 && pos < end) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                if (bitCount < 7) throw new Error('Unexpected end of DEFLATE bitstream');
              }
              const rep = (bitBuf & 127) + 11;
              bitBuf >>>= 7;
              bitCount -= 7;
              if (idx + rep > totalCodes) throw new Error('Huffman long zero-run overflow');
              idx += rep;
            } else {
              throw new Error(`Invalid code-length symbol ${sym}`);
            }
          }

          litFast = this.dynLitFast;
          litCounts = this.dynLitCounts;
          litSymbols = this.dynLitSymbols;
          litMaxBits = buildFastHuffmanInto(
            codeLens,
            0,
            hlit,
            litFast,
            FAST_BITS,
            litCounts,
            litSymbols,
            'lit',
            this.dynLitMeta,
          );
          litFirst11 = this.dynLitMeta[1] as number;
          litIndex11 = this.dynLitMeta[2] as number;
          distFast = this.dynDistFast;
          distCounts = this.dynDistCounts;
          distSymbols = this.dynDistSymbols;
          distMaxBits = buildFastHuffmanInto(
            codeLens,
            hlit,
            hdist,
            distFast,
            FAST_BITS,
            distCounts,
            distSymbols,
            'dist',
            this.dynDistMeta,
          );
          distFirst11 = this.dynDistMeta[1] as number;
          distIndex11 = this.dynDistMeta[2] as number;
        }

        // Tight register-resident literal / LZ77 decode loop (packed 10-bit tables + fast-path loop).
        const safeInputEnd = end - 6;
        blockLoop: for (;;) {
          // Fast path: >= 6 input bytes and >= 258 output bytes available -> zero EOF or capacity checks!
          while (pos <= safeInputEnd && outPos + 258 <= outCap) {
            if (bitCount < 16) {
              bitBuf |= (input[pos++] as number) << bitCount;
              bitCount += 8;
              bitBuf |= (input[pos++] as number) << bitCount;
              bitCount += 8;
            }

            const litEntry = litFast[bitBuf & FAST_MASK] as number;
            if (litEntry > 0) {
              // Fast literal (single branch, 1..10 bits)
              const bits = litEntry >>> 8;
              bitBuf >>>= bits;
              bitCount -= bits;
              buf[outPos++] = litEntry & 0xff;
              continue;
            }

            let length: number;
            if (litEntry < 0) {
              const codeBits = (litEntry >>> 13) & 0xf;
              const baseLen = litEntry & 0x1ff;
              bitBuf >>>= codeBits;
              bitCount -= codeBits;
              if (baseLen === 0) break blockLoop; // End-of-Block (256)
              const lenExtra = (litEntry >>> 9) & 0xf;
              if (lenExtra > 0) {
                length = baseLen + (bitBuf & ((1 << lenExtra) - 1));
                bitBuf >>>= lenExtra;
                bitCount -= lenExtra;
              } else {
                length = baseLen;
              }
            } else {
              // Slow literal/length path (>10-bit code): skip bits 1..10 in O(1) via BIT_REV10!
              if (litMaxBits <= FAST_BITS) throw new Error('Invalid DEFLATE Huffman code');
              let code = BIT_REV10[bitBuf & FAST_MASK] as number;
              bitBuf >>>= FAST_BITS;
              bitCount -= FAST_BITS;
              let first = litFirst11;
              let index = litIndex11;
              let sym = -1;
              for (let bits = FAST_BITS + 1; bits <= litMaxBits; bits++) {
                code = (code << 1) | (bitBuf & 1);
                bitBuf >>>= 1;
                bitCount--;
                const count = litCounts[bits] as number;
                const diff = code - first;
                if (diff < 0) throw new Error('Invalid DEFLATE Huffman code');
                if (diff < count) {
                  sym = litSymbols[index + diff] as number;
                  break;
                }
                index += count;
                first = (first + count) << 1;
              }
              if (!(sym >= 0)) throw new Error('Invalid DEFLATE Huffman code');
              if (sym < 256) {
                buf[outPos++] = sym;
                continue;
              }
              if (sym === 256) break blockLoop;
              const lenIdx = sym - 257;
              if (!(lenIdx >= 0 && lenIdx < 29)) {
                throw new Error(`Invalid DEFLATE length symbol ${sym}`);
              }
              const lenExtra = LEN_EXTRA[lenIdx] as number;
              if (lenExtra > 0) {
                if (bitCount < lenExtra) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                length = (LEN_BASE[lenIdx] as number) + (bitBuf & ((1 << lenExtra) - 1));
                bitBuf >>>= lenExtra;
                bitCount -= lenExtra;
              } else {
                length = LEN_BASE[lenIdx] as number;
              }
            }

            if (bitCount < 16) {
              bitBuf |= (input[pos++] as number) << bitCount;
              bitCount += 8;
              bitBuf |= (input[pos++] as number) << bitCount;
              bitCount += 8;
            }

            let distance: number;
            const distEntry = distFast[bitBuf & FAST_MASK] as number;
            if (distEntry !== 0) {
              const dBits = distEntry >>> 20;
              bitBuf >>>= dBits;
              bitCount -= dBits;
              const dExtra = (distEntry >>> 15) & 0xf;
              const dBase = distEntry & 0x7fff;
              if (dExtra > 0) {
                if (bitCount < dExtra) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                  if (bitCount < dExtra) {
                    bitBuf |= (input[pos++] as number) << bitCount;
                    bitCount += 8;
                  }
                }
                distance = dBase + (bitBuf & ((1 << dExtra) - 1));
                bitBuf >>>= dExtra;
                bitCount -= dExtra;
              } else {
                distance = dBase;
              }
            } else {
              if (distMaxBits <= FAST_BITS) throw new Error('Invalid DEFLATE Huffman code');
              let code = BIT_REV10[bitBuf & FAST_MASK] as number;
              bitBuf >>>= FAST_BITS;
              bitCount -= FAST_BITS;
              let first = distFirst11;
              let index = distIndex11;
              let distSym = -1;
              for (let bits = FAST_BITS + 1; bits <= distMaxBits; bits++) {
                code = (code << 1) | (bitBuf & 1);
                bitBuf >>>= 1;
                bitCount--;
                const count = distCounts[bits] as number;
                const diff = code - first;
                if (diff < 0) throw new Error('Invalid DEFLATE Huffman code');
                if (diff < count) {
                  distSym = distSymbols[index + diff] as number;
                  break;
                }
                index += count;
                first = (first + count) << 1;
              }
              if (!(distSym >= 0)) throw new Error('Invalid DEFLATE Huffman code');
              if (!(distSym < 30)) {
                throw new Error(`Invalid DEFLATE distance symbol ${distSym}`);
              }
              const dExtra = DIST_EXTRA[distSym] as number;
              if (dExtra > 0) {
                if (bitCount < dExtra) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                  if (bitCount < dExtra) {
                    bitBuf |= (input[pos++] as number) << bitCount;
                    bitCount += 8;
                  }
                }
                distance = (DIST_BASE[distSym] as number) + (bitBuf & ((1 << dExtra) - 1));
                bitBuf >>>= dExtra;
                bitCount -= dExtra;
              } else {
                distance = DIST_BASE[distSym] as number;
              }
            }

            if (distance > outPos) {
              throw new Error('Invalid DEFLATE back-reference distance');
            }

            if (distance === 1 && length >= 8) {
              buf.fill(buf[outPos - 1] as number, outPos, outPos + length);
              outPos += length;
            } else if (distance >= length && length >= 16) {
              buf.copyWithin(outPos, outPos - distance, outPos - distance + length);
              outPos += length;
            } else {
              let src = outPos - distance;
              let rem = length;
              while (rem >= 4) {
                buf[outPos++] = buf[src++] as number;
                buf[outPos++] = buf[src++] as number;
                buf[outPos++] = buf[src++] as number;
                buf[outPos++] = buf[src++] as number;
                rem -= 4;
              }
              while (rem-- > 0) {
                buf[outPos++] = buf[src++] as number;
              }
            }
          }

          // If we exited the fast loop only because output buffer is near capacity, grow it and re-enter!
          if (outPos + 258 > outCap && outCap < maxPos && pos <= safeInputEnd) {
            let nextCap = buf.byteLength * 2;
            if (nextCap < outPos + 4096) nextCap = outPos + 4096;
            if (nextCap > maxPos) nextCap = maxPos;
            const grown = new Uint8Array(nextCap);
            grown.set(buf.subarray(0, outPos), 0);
            buf = grown;
            this.buf = grown;
            outCap = nextCap;
            continue;
          }

          // Safe tail path (last <=6 input bytes or within 258 bytes of maxOutputBytes)
          if (bitCount < 15) {
            while (bitCount <= 24 && pos < end) {
              bitBuf |= (input[pos++] as number) << bitCount;
              bitCount += 8;
            }
          }

          const litEntry = litFast[bitBuf & FAST_MASK] as number;
          if (litEntry > 0) {
            const len = litEntry >>> 8;
            if (bitCount < len) throw new Error('Unexpected end of Huffman code');
            bitBuf >>>= len;
            bitCount -= len;
            if (outPos >= outCap) {
              if (outPos + 1 > maxPos) {
                throw new Error('Zlib inflated payload exceeds maximum allowed size');
              }
              let nextCap = buf.byteLength * 2;
              if (nextCap < outPos + 258) nextCap = outPos + 258;
              if (nextCap > maxPos) nextCap = maxPos;
              const grown = new Uint8Array(nextCap);
              grown.set(buf.subarray(0, outPos), 0);
              buf = grown;
              this.buf = grown;
              outCap = nextCap;
            }
            buf[outPos++] = litEntry & 0xff;
            continue;
          }

          let length: number;
          if (litEntry < 0) {
            const codeBits = (litEntry >>> 13) & 0xf;
            if (bitCount < codeBits) throw new Error('Unexpected end of Huffman code');
            const baseLen = litEntry & 0x1ff;
            bitBuf >>>= codeBits;
            bitCount -= codeBits;
            if (baseLen === 0) break blockLoop;
            const lenExtra = (litEntry >>> 9) & 0xf;
            if (lenExtra > 0) {
              if (bitCount < lenExtra) {
                while (bitCount <= 24 && pos < end) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                if (bitCount < lenExtra) throw new Error('Unexpected end of DEFLATE bitstream');
              }
              length = baseLen + (bitBuf & ((1 << lenExtra) - 1));
              bitBuf >>>= lenExtra;
              bitCount -= lenExtra;
            } else {
              length = baseLen;
            }
          } else {
            let code = 0;
            let first = 0;
            let index = 0;
            let sym = -1;
            for (let bits = 1; bits <= litMaxBits; bits++) {
              if (bitCount === 0) {
                if (pos >= end) throw new Error('Unexpected end of long Huffman code');
                bitBuf = input[pos++] as number;
                bitCount = 8;
              }
              code = (code << 1) | (bitBuf & 1);
              bitBuf >>>= 1;
              bitCount--;
              const count = litCounts[bits] as number;
              const diff = code - first;
              if (diff < 0) throw new Error('Invalid DEFLATE Huffman code');
              if (diff < count) {
                sym = litSymbols[index + diff] as number;
                break;
              }
              index += count;
              first = (first + count) << 1;
            }
            if (!(sym >= 0)) throw new Error('Invalid DEFLATE Huffman code');
            if (sym < 256) {
              if (outPos >= outCap) {
                if (outPos + 1 > maxPos) {
                  throw new Error('Zlib inflated payload exceeds maximum allowed size');
                }
                let nextCap = buf.byteLength * 2;
                if (nextCap < outPos + 258) nextCap = outPos + 258;
                if (nextCap > maxPos) nextCap = maxPos;
                const grown = new Uint8Array(nextCap);
                grown.set(buf.subarray(0, outPos), 0);
                buf = grown;
                this.buf = grown;
                outCap = nextCap;
              }
              buf[outPos++] = sym;
              continue;
            }
            if (sym === 256) break blockLoop;
            const lenIdx = sym - 257;
            if (!(lenIdx >= 0 && lenIdx < 29)) {
              throw new Error(`Invalid DEFLATE length symbol ${sym}`);
            }
            const lenExtra = LEN_EXTRA[lenIdx] as number;
            if (lenExtra > 0) {
              if (bitCount < lenExtra) {
                while (bitCount <= 24 && pos < end) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                if (bitCount < lenExtra) throw new Error('Unexpected end of DEFLATE bitstream');
              }
              length = (LEN_BASE[lenIdx] as number) + (bitBuf & ((1 << lenExtra) - 1));
              bitBuf >>>= lenExtra;
              bitCount -= lenExtra;
            } else {
              length = LEN_BASE[lenIdx] as number;
            }
          }

          if (bitCount < 15) {
            while (bitCount <= 24 && pos < end) {
              bitBuf |= (input[pos++] as number) << bitCount;
              bitCount += 8;
            }
          }

          let distance: number;
          const distEntry = distFast[bitBuf & FAST_MASK] as number;
          if (distEntry !== 0) {
            const dBits = distEntry >>> 20;
            if (bitCount < dBits) throw new Error('Unexpected end of Huffman code');
            bitBuf >>>= dBits;
            bitCount -= dBits;
            const dExtra = (distEntry >>> 15) & 0xf;
            const dBase = distEntry & 0x7fff;
            if (dExtra > 0) {
              if (bitCount < dExtra) {
                while (bitCount <= 24 && pos < end) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                if (bitCount < dExtra) throw new Error('Unexpected end of DEFLATE bitstream');
              }
              distance = dBase + (bitBuf & ((1 << dExtra) - 1));
              bitBuf >>>= dExtra;
              bitCount -= dExtra;
            } else {
              distance = dBase;
            }
          } else {
            let code = 0;
            let first = 0;
            let index = 0;
            let distSym = -1;
            for (let bits = 1; bits <= distMaxBits; bits++) {
              if (bitCount === 0) {
                if (pos >= end) throw new Error('Unexpected end of long Huffman code');
                bitBuf = input[pos++] as number;
                bitCount = 8;
              }
              code = (code << 1) | (bitBuf & 1);
              bitBuf >>>= 1;
              bitCount--;
              const count = distCounts[bits] as number;
              const diff = code - first;
              if (diff < 0) throw new Error('Invalid DEFLATE Huffman code');
              if (diff < count) {
                distSym = distSymbols[index + diff] as number;
                break;
              }
              index += count;
              first = (first + count) << 1;
            }
            if (!(distSym >= 0)) throw new Error('Invalid DEFLATE Huffman code');
            if (!(distSym < 30)) {
              throw new Error(`Invalid DEFLATE distance symbol ${distSym}`);
            }
            const dExtra = DIST_EXTRA[distSym] as number;
            if (dExtra > 0) {
              if (bitCount < dExtra) {
                while (bitCount <= 24 && pos < end) {
                  bitBuf |= (input[pos++] as number) << bitCount;
                  bitCount += 8;
                }
                if (bitCount < dExtra) throw new Error('Unexpected end of DEFLATE bitstream');
              }
              distance = (DIST_BASE[distSym] as number) + (bitBuf & ((1 << dExtra) - 1));
              bitBuf >>>= dExtra;
              bitCount -= dExtra;
            } else {
              distance = DIST_BASE[distSym] as number;
            }
          }

          if (distance > outPos) {
            throw new Error('Invalid DEFLATE back-reference distance');
          }

          if (outPos + length > outCap) {
            const req = outPos + length;
            if (req > maxPos) {
              throw new Error('Zlib inflated payload exceeds maximum allowed size');
            }
            let nextCap = buf.byteLength * 2;
            if (nextCap === 0) nextCap = 256;
            while (nextCap < req) nextCap *= 2;
            if (nextCap > maxPos) nextCap = maxPos;
            const grown = new Uint8Array(nextCap);
            grown.set(buf.subarray(0, outPos), 0);
            buf = grown;
            this.buf = grown;
            outCap = nextCap;
          }

          if (distance === 1 && length >= 8) {
            buf.fill(buf[outPos - 1] as number, outPos, outPos + length);
            outPos += length;
          } else if (distance >= length && length >= 16) {
            buf.copyWithin(outPos, outPos - distance, outPos - distance + length);
            outPos += length;
          } else {
            let src = outPos - distance;
            let rem = length;
            while (rem >= 4) {
              buf[outPos++] = buf[src++] as number;
              buf[outPos++] = buf[src++] as number;
              buf[outPos++] = buf[src++] as number;
              buf[outPos++] = buf[src++] as number;
              rem -= 4;
            }
            while (rem-- > 0) {
              buf[outPos++] = buf[src++] as number;
            }
          }
        }
      } else {
        throw new Error('Invalid DEFLATE block type 3');
      }

      if (bfinal === 1) {
        this.finished = true;
        break;
      }
      if (pos >= end && bitCount === 0) break;
    }

    const result = buf.slice(outStart, outPos);

    // Preserve only the trailing 32 KiB sliding dictionary in buf[0..keep-1].
    const keep = outPos > WINDOW_SIZE ? WINDOW_SIZE : outPos;
    if (buf.byteLength > SHRINK_THRESHOLD && outPos - outStart < 65536) {
      const compact = new Uint8Array(WINDOW_SIZE + 32768);
      if (keep > 0) compact.set(buf.subarray(outPos - keep, outPos), 0);
      this.buf = compact;
    } else if (keep > 0 && outPos > keep) {
      buf.copyWithin(0, outPos - keep, outPos);
    }
    this.dictLen = keep;

    return result;
  }
}

/**
 * Persistent zlib stream inflater supporting `Z_SYNC_FLUSH` across consecutive RFB rectangles.
 * Uses Opt-11 `FastZlibInflater` when `useFastPath` (or `getV2Flags().fastFlatZlib`) is enabled,
 * falling back to `LegacyZlibInflater` when disabled for A/B comparison.
 */
export class ZlibInflater {
  private readonly impl: FastZlibInflater | LegacyZlibInflater;

  constructor(maxOutputBytes = DEFAULT_MAX_OUTPUT, useFastPath?: boolean) {
    const fast = useFastPath ?? getV2Flags().fastFlatZlib;
    this.impl = fast
      ? new FastZlibInflater(maxOutputBytes)
      : new LegacyZlibInflater(maxOutputBytes);
  }

  /** Reset the stream & sliding dictionary (used on Tight `resetMask` bits). */
  reset(): void {
    this.impl.reset();
  }

  /**
   * Inflate one zlib chunk (typically terminated with `Z_SYNC_FLUSH` or `Z_FINISH`),
   * updating the persistent 32 KiB sliding window for subsequent rectangles.
   */
  inflate(input: Uint8Array, expectedBytes = 0): Uint8Array<ArrayBuffer> {
    return this.impl.inflate(input, expectedBytes);
  }
}

/**
 * Wraps bytes in a spec-compliant RFC 1950 zlib stream using uncompressed DEFLATE stored
 * blocks + Adler-32 checksum (used for RFB `ExtendedClipboard` UTF-8 clipboard writes).
 */
export function deflateStoredZlib(input: Uint8Array): Uint8Array<ArrayBuffer> {
  const maxBlock = 65535;
  const numBlocks = Math.max(1, Math.ceil(input.byteLength / maxBlock));
  const out = new Uint8Array(2 + input.byteLength + numBlocks * 5 + 4);
  out[0] = 0x78; // CMF: deflate, 32K window
  out[1] = 0x01; // FLG: fastest, valid FCHECK (0x7801 % 31 === 0)

  let pos = 2;
  let off = 0;
  for (let b = 0; b < numBlocks; b++) {
    const chunkLen = Math.min(maxBlock, input.byteLength - off);
    const isFinal = b === numBlocks - 1 ? 1 : 0;
    out[pos++] = isFinal; // BFINAL=isFinal, BTYPE=00 (stored)
    out[pos++] = chunkLen & 0xff;
    out[pos++] = (chunkLen >>> 8) & 0xff;
    const nlen = chunkLen ^ 0xffff;
    out[pos++] = nlen & 0xff;
    out[pos++] = (nlen >>> 8) & 0xff;
    if (chunkLen > 0) {
      out.set(input.subarray(off, off + chunkLen), pos);
      pos += chunkLen;
      off += chunkLen;
    }
  }

  // Adler-32 checksum (big-endian)
  let s1 = 1;
  let s2 = 0;
  for (let i = 0; i < input.byteLength; i++) {
    s1 = (s1 + (input[i] ?? 0)) % 65521;
    s2 = (s2 + s1) % 65521;
  }
  const adler = ((s2 << 16) | s1) >>> 0;
  const dv = new DataView(out.buffer);
  dv.setUint32(pos, adler, false);
  return out;
}
