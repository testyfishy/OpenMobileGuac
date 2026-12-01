/**
 * FastGuacParser: high-throughput Apache Guacamole 1.6.0 protocol parser & serializer.
 *
 * Replaces the vendored `Guacamole.Parser`'s per-element regex surrogate scan and duplicate
 * substring slicing with a zero-regex ASCII/BMP fast path while strictly preserving Unicode
 * code-point length semantics (including UTF-16 surrogate pairs and UTF-8 multi-byte
 * sequences split across arbitrary chunk boundaries).
 *
 * Conforms 100% to `protocol-conformance/vectors/parser.json`.
 */

export type GuacParseErrorCode =
  'EMPTY_LENGTH' | 'NON_NUMERIC_LENGTH' | 'OVERFLOW_LENGTH' | 'INVALID_TERMINATOR';

export class GuacParseError extends Error {
  readonly code: GuacParseErrorCode;

  constructor(code: GuacParseErrorCode, message: string) {
    super(message);
    this.name = 'GuacParseError';
    this.code = code;
  }
}

export interface FastGuacParserOptions {
  readonly maxLengthDigits?: number;
  readonly maxElementCodePoints?: number;
  /**
   * When true (default, matching `Guacamole.Parser`), malformed input throws a
   * `GuacParseError` after invoking `onerror`. When false, `onerror` is invoked and the
   * parser halts silently until `reset()`.
   */
  readonly throwOnError?: boolean;
}

export const DEFAULT_MAX_LENGTH_DIGITS = 10;
export const DEFAULT_MAX_ELEMENT_CODE_POINTS = 16_777_216;

type ParseState = 'length' | 'element' | 'terminator' | 'error';

const HIGH_SURROGATE_MIN = 0xd800;
const HIGH_SURROGATE_MAX = 0xdbff;
const LOW_SURROGATE_MIN = 0xdc00;
const LOW_SURROGATE_MAX = 0xdfff;

/**
 * Counts Unicode scalar/code points in `str` without regex allocation.
 * Proper UTF-16 surrogate pairs count as 1 code point; lone surrogates count as 1 each.
 */
export function countCodePoints(str: string): number {
  const len = str.length;
  let pairs = 0;
  for (let i = 0; i < len - 1; i++) {
    const c = str.charCodeAt(i);
    if (c >= HIGH_SURROGATE_MIN && c <= HIGH_SURROGATE_MAX) {
      const next = str.charCodeAt(i + 1);
      if (next >= LOW_SURROGATE_MIN && next <= LOW_SURROGATE_MAX) {
        pairs++;
        i++;
      }
    }
  }
  return len - pairs;
}

/**
 * Zero-regex Guacamole wire serializer (drop-in replacement for `Guacamole.Parser.toInstruction`).
 */
export function fastToInstruction(elements: readonly unknown[]): string {
  const count = elements.length;
  if (count === 0) return ';';
  let out = '';
  for (let i = 0; i < count; i++) {
    const str = String(elements[i]);
    if (i > 0) out += ',';
    out += `${countCodePoints(str)}.${str}`;
  }
  return `${out};`;
}

export class FastGuacParser {
  oninstruction: ((opcode: string, args: string[]) => void) | null = null;
  onerror: ((error: GuacParseError) => void) | null = null;

  private readonly maxLengthDigits: number;
  private readonly maxElementCodePoints: number;
  private readonly throwOnError: boolean;

  private state: ParseState = 'length';
  private lengthDigits = 0;
  private targetCodePoints = 0;
  private remainingCodePoints = 0;
  private pendingHighSurrogate = '';
  private elementParts: string[] = [];
  private elements: string[] = [];
  private errorValue: GuacParseError | null = null;
  private utf8Decoder: TextDecoder | null = null;

  private receivedChars = 0;
  private instructionCount = 0;

  constructor(options: FastGuacParserOptions = {}) {
    this.maxLengthDigits = options.maxLengthDigits ?? DEFAULT_MAX_LENGTH_DIGITS;
    this.maxElementCodePoints = options.maxElementCodePoints ?? DEFAULT_MAX_ELEMENT_CODE_POINTS;
    this.throwOnError = options.throwOnError ?? true;
  }

  get hasError(): boolean {
    return this.state === 'error';
  }

  get lastError(): GuacParseError | null {
    return this.errorValue;
  }

  /** Total UTF-16 code units fed into `receive()` since construction or last `reset()`. */
  get charsReceived(): number {
    return this.receivedChars;
  }

  /** Total complete instructions emitted since construction or last `reset()`. */
  get instructionsEmitted(): number {
    return this.instructionCount;
  }

  /** Clears parser state and any error condition so parsing can resume on a fresh stream. */
  reset(): void {
    this.state = 'length';
    this.lengthDigits = 0;
    this.targetCodePoints = 0;
    this.remainingCodePoints = 0;
    this.pendingHighSurrogate = '';
    this.elementParts = [];
    this.elements = [];
    this.errorValue = null;
    this.utf8Decoder = null;
    this.receivedChars = 0;
    this.instructionCount = 0;
  }

  /** Feed a raw UTF-8 byte chunk (may split multi-byte UTF-8 sequences across chunks). */
  receiveBytes(chunk: Uint8Array, flush = false): void {
    if (this.state === 'error') return;
    if (chunk.byteLength === 0 && !flush) return;
    this.utf8Decoder ??= new TextDecoder('utf-8');
    const text = this.utf8Decoder.decode(chunk, { stream: !flush });
    if (text.length > 0) this.receive(text);
  }

  /** Feed a UTF-16 string chunk (may split lengths, elements, or surrogate pairs across chunks). */
  receive(packet: string): void {
    if (this.state === 'error' || packet.length === 0) return;

    this.receivedChars += packet.length;
    const len = packet.length;
    let pos = 0;

    while (pos < len) {
      if (this.state === 'length') {
        const code = packet.charCodeAt(pos);
        if (code === 0x2e /* '.' */) {
          if (this.lengthDigits === 0) {
            this.fail('EMPTY_LENGTH', 'Missing element length before ".".');
            return;
          }
          pos++;
          if (this.targetCodePoints === 0) {
            this.elements.push('');
            this.state = 'terminator';
          } else {
            this.remainingCodePoints = this.targetCodePoints;
            this.elementParts.length = 0;
            this.state = 'element';
          }
          continue;
        }
        if (code >= 0x30 /* '0' */ && code <= 0x39 /* '9' */) {
          this.lengthDigits++;
          if (this.lengthDigits > this.maxLengthDigits) {
            this.fail('OVERFLOW_LENGTH', 'Element length exceeds maximum digit count.');
            return;
          }
          this.targetCodePoints = this.targetCodePoints * 10 + (code - 0x30);
          if (this.targetCodePoints > this.maxElementCodePoints) {
            this.fail('OVERFLOW_LENGTH', 'Element length exceeds maximum code points.');
            return;
          }
          pos++;
          continue;
        }
        this.fail('NON_NUMERIC_LENGTH', 'Non-numeric character in element length.');
        return;
      }

      if (this.state === 'element') {
        // Resolve a trailing high surrogate left at the boundary of the previous chunk.
        if (this.pendingHighSurrogate.length > 0) {
          const c = packet.charCodeAt(pos);
          if (c >= LOW_SURROGATE_MIN && c <= LOW_SURROGATE_MAX) {
            this.elementParts.push(this.pendingHighSurrogate + packet.charAt(pos));
            this.pendingHighSurrogate = '';
            this.remainingCodePoints--;
            pos++;
          } else {
            // Lone high surrogate: counts as 1 code point on its own; re-examine current char.
            this.elementParts.push(this.pendingHighSurrogate);
            this.pendingHighSurrogate = '';
            this.remainingCodePoints--;
          }
          if (this.remainingCodePoints === 0) {
            this.finishElement('');
          }
          continue;
        }

        // Zero-regex fast path: scan consecutive non-high-surrogate BMP code units in one slice.
        const maxScan = Math.min(len, pos + this.remainingCodePoints);
        let scan = pos;
        while (scan < maxScan) {
          const c = packet.charCodeAt(scan);
          if (c >= HIGH_SURROGATE_MIN && c <= HIGH_SURROGATE_MAX) break;
          scan++;
        }

        if (scan > pos) {
          const consumed = scan - pos;
          const slice = pos === 0 && scan === len ? packet : packet.slice(pos, scan);
          this.remainingCodePoints -= consumed;
          pos = scan;
          if (this.remainingCodePoints === 0) {
            this.finishElement(slice);
            continue;
          }
          this.elementParts.push(slice);
          if (pos >= len) break;
        }

        // At this point `pos < len` and `packet.charCodeAt(pos)` is a high surrogate.
        if (pos + 1 < len) {
          const next = packet.charCodeAt(pos + 1);
          if (next >= LOW_SURROGATE_MIN && next <= LOW_SURROGATE_MAX) {
            const pair = packet.slice(pos, pos + 2);
            this.remainingCodePoints--;
            pos += 2;
            if (this.remainingCodePoints === 0) {
              this.finishElement(pair);
            } else {
              this.elementParts.push(pair);
            }
          } else {
            const lone = packet.charAt(pos);
            this.remainingCodePoints--;
            pos++;
            if (this.remainingCodePoints === 0) {
              this.finishElement(lone);
            } else {
              this.elementParts.push(lone);
            }
          }
        } else {
          // High surrogate at the very end of this chunk: defer until the next chunk arrives.
          this.pendingHighSurrogate = packet.charAt(pos);
          pos++;
        }
        continue;
      }

      // state === 'terminator'
      const term = packet.charCodeAt(pos);
      if (term === 0x2c /* ',' */) {
        pos++;
        this.lengthDigits = 0;
        this.targetCodePoints = 0;
        this.state = 'length';
        continue;
      }
      if (term === 0x3b /* ';' */) {
        pos++;
        const opcode = this.elements[0] ?? '';
        const args = this.elements.length > 1 ? this.elements.slice(1) : [];
        this.elements = [];
        this.lengthDigits = 0;
        this.targetCodePoints = 0;
        this.state = 'length';
        this.instructionCount++;
        if (this.oninstruction !== null) this.oninstruction(opcode, args);
        // Handler may have called reset() or triggered an error.
        if (this.hasError) return;
        continue;
      }
      this.fail('INVALID_TERMINATOR', 'Element terminator of instruction was not ";" nor ",".');
      return;
    }
  }

  private finishElement(finalChunk: string): void {
    if (this.elementParts.length === 0) {
      this.elements.push(finalChunk);
    } else {
      if (finalChunk.length > 0) this.elementParts.push(finalChunk);
      this.elements.push(this.elementParts.join(''));
      this.elementParts.length = 0;
    }
    this.state = 'terminator';
  }

  private fail(code: GuacParseErrorCode, message: string): void {
    const err = new GuacParseError(code, message);
    this.errorValue = err;
    this.state = 'error';
    this.elements = [];
    this.elementParts.length = 0;
    this.pendingHighSurrogate = '';
    this.onerror?.(err);
    if (this.throwOnError) throw err;
  }
}

export function createFastGuacParser(options?: FastGuacParserOptions): FastGuacParser {
  return new FastGuacParser(options);
}
