/**
 * Synchronous RFC 1950 (zlib) + RFC 1951 (DEFLATE) persistent-dictionary inflater.
 *
 * Built specifically for RFB/VNC `ZRLE` (1 persistent stream) and `Tight` (4 persistent,
 * resettable streams) where each rectangle is flushed with `Z_SYNC_FLUSH` and reuses the
 * 32 KiB sliding window from previous rectangles. Synchronous execution avoids WebKit
 * `DecompressionStream` async `Z_SYNC_FLUSH` stalls and requires zero external dependencies.
 */

const WINDOW_SIZE = 32768;
const WINDOW_MASK = WINDOW_SIZE - 1;
const DEFAULT_MAX_OUTPUT = 64 * 1024 * 1024;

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

const FAST_BITS = 9;
const FAST_SIZE = 1 << FAST_BITS;
const FAST_MASK = FAST_SIZE - 1;

/** Precomputed 9-bit reversal table for O(1) LSB-first Huffman decoding. */
const BIT_REV9 = new Uint16Array(FAST_SIZE);
for (let i = 0; i < FAST_SIZE; i++) {
  let v = i;
  let r = 0;
  for (let b = 0; b < FAST_BITS; b++) {
    r = (r << 1) | (v & 1);
    v >>>= 1;
  }
  BIT_REV9[i] = r;
}

interface HuffmanTable {
  /** Entry = (bitLen << 16) | symbol, or 0 if code > FAST_BITS. */
  readonly fast: Uint32Array;
  readonly counts: Uint16Array;
  readonly symbols: Uint16Array;
  readonly maxBits: number;
}

function buildHuffman(lengths: Uint8Array, numSymbols: number): HuffmanTable {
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

  // Build O(1) lookup table for all codes of length <= FAST_BITS.
  const fast = new Uint32Array(FAST_SIZE);
  let code = 0;
  let symIdx = 0;
  for (let bits = 1; bits <= maxBits; bits++) {
    code <<= 1;
    const count = counts[bits] ?? 0;
    if (bits <= FAST_BITS) {
      const shift = FAST_BITS - bits;
      const step = 1 << bits;
      for (let i = 0; i < count; i++) {
        const sym = symbols[symIdx++] ?? 0;
        const entry = (bits << 16) | sym;
        const rev = (BIT_REV9[code << shift] ?? 0) & (step - 1);
        for (let fill = rev; fill < FAST_SIZE; fill += step) {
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

const FIXED_LIT_TABLE: HuffmanTable = (() => {
  const lens = new Uint8Array(288);
  lens.fill(8, 0, 144);
  lens.fill(9, 144, 256);
  lens.fill(7, 256, 280);
  lens.fill(8, 280, 288);
  return buildHuffman(lens, 288);
})();

const FIXED_DIST_TABLE: HuffmanTable = (() => {
  const lens = new Uint8Array(32);
  lens.fill(5);
  return buildHuffman(lens, 32);
})();

/**
 * Persistent zlib stream inflater supporting `Z_SYNC_FLUSH` across consecutive RFB rectangles.
 */
export class ZlibInflater {
  private readonly window = new Uint8Array(WINDOW_SIZE);
  private winPos = 0;
  private headerRead = false;
  private finished = false;
  private readonly maxOutputBytes: number;

  constructor(maxOutputBytes = DEFAULT_MAX_OUTPUT) {
    this.maxOutputBytes = maxOutputBytes;
  }

  /** Reset the stream & sliding dictionary (used on Tight `resetMask` bits). */
  reset(): void {
    this.winPos = 0;
    this.headerRead = false;
    this.finished = false;
  }

  /**
   * Inflate one zlib chunk (typically terminated with `Z_SYNC_FLUSH` or `Z_FINISH`),
   * updating the persistent 32 KiB sliding window for subsequent rectangles.
   */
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

    const decodeSymbol = (table: HuffmanTable): number => {
      fillBits(table.maxBits);
      const fastEntry = table.fast[bitBuf & FAST_MASK] ?? 0;
      if (fastEntry !== 0) {
        const len = fastEntry >>> 16;
        if (bitCount < len) throw new Error('Unexpected end of Huffman code');
        bitBuf >>>= len;
        bitCount -= len;
        return fastEntry & 0xffff;
      }
      // Slow path for codes longer than FAST_BITS (10..15 bits).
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
        // Stored (uncompressed) block: align to next byte boundary.
        const discard = bitCount & 7;
        bitBuf >>>= discard;
        bitCount -= discard;
        // Rewind any whole buffered bytes back into `pos` so we read directly from `input`.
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
        let litTable: HuffmanTable;
        let distTable: HuffmanTable;

        if (btype === 1) {
          litTable = FIXED_LIT_TABLE;
          distTable = FIXED_DIST_TABLE;
        } else {
          const hlit = readBits(5) + 257;
          const hdist = readBits(5) + 1;
          const hclen = readBits(4) + 4;
          const clLens = new Uint8Array(19);
          for (let i = 0; i < hclen; i++) {
            clLens[CL_ORDER[i] ?? 0] = readBits(3);
          }
          const clTable = buildHuffman(clLens, 19);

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
          litTable = buildHuffman(codeLens.subarray(0, hlit), hlit);
          distTable = buildHuffman(codeLens.subarray(hlit, totalCodes), hdist);
        }

        // Decode literal / length-distance pairs until End-of-Block (256).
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
      // If `Z_SYNC_FLUSH` ended on a clean byte boundary with no remaining bytes, stop here.
      if (pos >= end && bitCount === 0) break;
    }

    this.winPos = winPos;
    return outLen === out.byteLength ? out : out.slice(0, outLen);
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
