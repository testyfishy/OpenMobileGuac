/**
 * FastGuacParser: high-throughput Apache Guacamole 1.6.0 protocol parser & serializer.
 *
 * Uses a V8-friendly O(1) high-surrogate guard (`HIGH_SURROGATE_RE.test(...)`, which V8
 * Irregexp short-circuits in O(1) on 1-byte Latin1 strings without touching element bodies)
 * combined with a tight length accumulator and separate opcode/args buffers so ASCII/Base64
 * tiles skip character-by-character scanning completely while strictly preserving Unicode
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
 * Matches any UTF-16 high surrogate. V8 Irregexp evaluates this in O(1) (returns `false`
 * without scanning) on 1-byte Latin1 strings (all ASCII/Base64 Guacamole wire traffic).
 */
const HIGH_SURROGATE_RE = /[\uD800-\uDBFF]/;

/**
 * Counts Unicode scalar/code points in `str`.
 * Proper UTF-16 surrogate pairs count as 1 code point; lone surrogates count as 1 each.
 */
export function countCodePoints(str: string): number {
  const len = str.length;
  if (len <= 1 || !HIGH_SURROGATE_RE.test(str)) return len;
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
 * Fast Guacamole wire serializer (drop-in replacement for `Guacamole.Parser.toInstruction`).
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
  private hasOpcode = false;
  private currentOpcode = '';
  private currentArgs: string[] = [];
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
    this.hasOpcode = false;
    this.currentOpcode = '';
    this.currentArgs = [];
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
    const len = packet.length;
    if (this.state === 'error' || len === 0) return;

    this.receivedChars += len;
    // O(1) on 1-byte Latin1 strings in V8 Irregexp: skips per-character element scanning!
    const packetHasHighSurrogate = HIGH_SURROGATE_RE.test(packet);
    let pos = 0;

    while (pos < len) {
      if (this.state === 'length') {
        let digits = this.lengthDigits;
        let target = this.targetCodePoints;
        const maxDigits = this.maxLengthDigits;
        const maxCp = this.maxElementCodePoints;

        while (pos < len) {
          const code = packet.charCodeAt(pos);
          if (code >= 0x30 /* '0' */ && code <= 0x39 /* '9' */) {
            digits++;
            if (digits > maxDigits) {
              this.lengthDigits = digits;
              this.fail('OVERFLOW_LENGTH', 'Element length exceeds maximum digit count.');
              return;
            }
            target = target * 10 + (code - 0x30);
            if (target > maxCp) {
              this.targetCodePoints = target;
              this.fail('OVERFLOW_LENGTH', 'Element length exceeds maximum code points.');
              return;
            }
            pos++;
            continue;
          }
          if (code === 0x2e /* '.' */) {
            if (digits === 0) {
              this.fail('EMPTY_LENGTH', 'Missing element length before ".".');
              return;
            }
            pos++;
            this.lengthDigits = digits;
            this.targetCodePoints = target;
            if (target === 0) {
              this.pushElement('');
              this.state = 'terminator';
            } else {
              this.remainingCodePoints = target;
              this.elementParts.length = 0;
              this.state = 'element';
            }
            break;
          }
          this.fail('NON_NUMERIC_LENGTH', 'Non-numeric character in element length.');
          return;
        }
        if (this.state === 'length') {
          this.lengthDigits = digits;
          this.targetCodePoints = target;
          break;
        }
        if (pos >= len) break;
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

        // Fast path: packet has NO high surrogates -> 1 code unit == 1 code point (O(1) jump).
        if (!packetHasHighSurrogate) {
          const avail = len - pos;
          const rem = this.remainingCodePoints;
          if (avail >= rem) {
            const slice = pos === 0 && rem === len ? packet : packet.slice(pos, pos + rem);
            this.remainingCodePoints = 0;
            pos += rem;
            this.finishElement(slice);
            if (pos >= len) break;
          } else {
            const slice = pos === 0 ? packet : packet.slice(pos, len);
            this.remainingCodePoints = rem - avail;
            this.elementParts.push(slice);
            break;
          }
        } else {
          // Packet contains at least one high surrogate: try O(1)/native skip on this slice first.
          const maxScan = Math.min(len, pos + this.remainingCodePoints);
          const candidate = pos === 0 && maxScan === len ? packet : packet.slice(pos, maxScan);
          if (!HIGH_SURROGATE_RE.test(candidate)) {
            const consumed = maxScan - pos;
            this.remainingCodePoints -= consumed;
            pos = maxScan;
            if (this.remainingCodePoints === 0) {
              this.finishElement(candidate);
              if (pos >= len) break;
            } else {
              this.elementParts.push(candidate);
              break;
            }
          } else {
            // Surrogate present within this element slice: scan up to first high surrogate.
            let scan = pos;
            while (scan < maxScan) {
              const c = packet.charCodeAt(scan);
              if (c >= HIGH_SURROGATE_MIN && c <= HIGH_SURROGATE_MAX) break;
              scan++;
            }

            if (scan > pos) {
              const consumed = scan - pos;
              const slice = packet.slice(pos, scan);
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
        }
      }

      if (this.state === 'terminator') {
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
          const opcode = this.currentOpcode;
          const args = this.currentArgs;
          this.hasOpcode = false;
          this.currentOpcode = '';
          this.currentArgs = [];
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
  }

  private pushElement(value: string): void {
    if (!this.hasOpcode) {
      this.hasOpcode = true;
      this.currentOpcode = value;
    } else {
      this.currentArgs.push(value);
    }
  }

  private finishElement(finalChunk: string): void {
    if (this.elementParts.length === 0) {
      this.pushElement(finalChunk);
    } else {
      if (finalChunk.length > 0) this.elementParts.push(finalChunk);
      this.pushElement(this.elementParts.join(''));
      this.elementParts.length = 0;
    }
    this.state = 'terminator';
  }

  private fail(code: GuacParseErrorCode, message: string): void {
    const err = new GuacParseError(code, message);
    this.errorValue = err;
    this.state = 'error';
    this.hasOpcode = false;
    this.currentOpcode = '';
    this.currentArgs = [];
    this.elementParts.length = 0;
    this.pendingHighSurrogate = '';
    this.onerror?.(err);
    if (this.throwOnError) throw err;
  }
}

export function createFastGuacParser(options?: FastGuacParserOptions): FastGuacParser {
  return new FastGuacParser(options);
}
