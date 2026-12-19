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

import { getV2Flags } from '../v2Flags.ts';

export type GuacParseErrorCode =
  | 'EMPTY_LENGTH'
  | 'NON_NUMERIC_LENGTH'
  | 'OVERFLOW_LENGTH'
  | 'INVALID_TERMINATOR'
  | 'TOO_MANY_ARGS'
  | 'INSTRUCTION_TOO_LARGE';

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
  /** Maximum number of arguments per instruction (S2 DoS protection). Default 64. */
  readonly maxArgs?: number;
  /** Maximum cumulative code units across a single instruction (S2 DoS protection). Default 16 MiB. */
  readonly maxInstructionChars?: number;
  /**
   * Opt-5 override: when true, uses sticky cursor high-surrogate indexing so coalesced batches
   * containing emoji/non-ASCII elements never force per-element regex re-scans on `blob` tiles.
   * Defaults to `getV2Flags().asciiBlobFastPath`.
   */
  readonly asciiBlobFastPath?: boolean;
  /**
   * When true (default, matching `Guacamole.Parser`), malformed input throws a
   * `GuacParseError` after invoking `onerror`. When false, `onerror` is invoked and the
   * parser halts silently until `reset()`.
   */
  readonly throwOnError?: boolean;
}

export const DEFAULT_MAX_LENGTH_DIGITS = 10;
export const DEFAULT_MAX_ELEMENT_CODE_POINTS = 16_777_216;
export const DEFAULT_MAX_ARGS = 64;
export const DEFAULT_MAX_INSTRUCTION_CHARS = 16_777_216;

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
/** Global variant for Opt-5 lazy next-surrogate cursor search across coalesced packets. */
const HIGH_SURROGATE_G = /[\uD800-\uDBFF]/g;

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
  private readonly maxArgs: number;
  private readonly maxInstructionChars: number;
  private readonly asciiBlobFastPathOpt: boolean | undefined;
  private readonly throwOnError: boolean;

  private state: ParseState = 'length';
  private lengthDigits = 0;
  private targetCodePoints = 0;
  private remainingCodePoints = 0;
  private currentInstructionChars = 0;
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
    this.maxArgs = options.maxArgs ?? DEFAULT_MAX_ARGS;
    this.maxInstructionChars = options.maxInstructionChars ?? DEFAULT_MAX_INSTRUCTION_CHARS;
    this.asciiBlobFastPathOpt = options.asciiBlobFastPath;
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
    this.currentInstructionChars = 0;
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
    const useCursorFastPath = this.asciiBlobFastPathOpt ?? getV2Flags().asciiBlobFastPath;
    // Legacy v1 path: upfront boolean test for whole packet; if true, every element re-tests.
    // v2 Opt-5 path: lazy next-surrogate cursor (`-2` = unsearched, `-1` = none left, `>= 0` = index)
    // so 1 emoji anywhere in a 256 KB coalesced batch NEVER penalizes surrounding `blob` tiles.
    const packetHasHighSurrogate = useCursorFastPath ? false : HIGH_SURROGATE_RE.test(packet);
    let nextSurrogatePos = -2;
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
            this.currentInstructionChars += target + digits + 2;
            if (this.currentInstructionChars > this.maxInstructionChars) {
              this.fail(
                'INSTRUCTION_TOO_LARGE',
                'Instruction exceeds maximum cumulative character limit.',
              );
              return;
            }
            if (target === 0) {
              if (!this.pushElement('')) return;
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
            if (!this.finishElement('')) return;
          }
          continue;
        }

        // Fast path: determine in O(1) whether `[pos, pos + remainingCodePoints)` is surrogate-free.
        let sliceIsSurrogateFree: boolean;
        if (useCursorFastPath) {
          if (nextSurrogatePos === -2 || (nextSurrogatePos >= 0 && nextSurrogatePos < pos)) {
            HIGH_SURROGATE_G.lastIndex = pos;
            const match = HIGH_SURROGATE_G.exec(packet);
            nextSurrogatePos = match !== null ? match.index : -1;
          }
          sliceIsSurrogateFree =
            nextSurrogatePos === -1 || nextSurrogatePos >= pos + this.remainingCodePoints;
        } else {
          sliceIsSurrogateFree = !packetHasHighSurrogate;
        }

        if (sliceIsSurrogateFree) {
          const avail = len - pos;
          const rem = this.remainingCodePoints;
          if (avail >= rem) {
            const slice = pos === 0 && rem === len ? packet : packet.slice(pos, pos + rem);
            this.remainingCodePoints = 0;
            pos += rem;
            if (!this.finishElement(slice)) return;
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
          const candidate = useCursorFastPath
            ? ''
            : pos === 0 && maxScan === len
              ? packet
              : packet.slice(pos, maxScan);
          if (!useCursorFastPath && !HIGH_SURROGATE_RE.test(candidate)) {
            const consumed = maxScan - pos;
            this.remainingCodePoints -= consumed;
            pos = maxScan;
            if (this.remainingCodePoints === 0) {
              if (!this.finishElement(candidate)) return;
              if (pos >= len) break;
            } else {
              this.elementParts.push(candidate);
              break;
            }
          } else {
            // Surrogate present within this element slice: jump straight to it (Opt-5) or scan.
            let scan: number;
            if (useCursorFastPath && nextSurrogatePos >= pos && nextSurrogatePos < maxScan) {
              scan = nextSurrogatePos;
            } else {
              scan = pos;
              while (scan < maxScan) {
                const c = packet.charCodeAt(scan);
                if (c >= HIGH_SURROGATE_MIN && c <= HIGH_SURROGATE_MAX) break;
                scan++;
              }
            }

            if (scan > pos) {
              const consumed = scan - pos;
              const slice = packet.slice(pos, scan);
              this.remainingCodePoints -= consumed;
              pos = scan;
              if (this.remainingCodePoints === 0) {
                if (!this.finishElement(slice)) return;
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
                  if (!this.finishElement(pair)) return;
                } else {
                  this.elementParts.push(pair);
                }
              } else {
                const lone = packet.charAt(pos);
                this.remainingCodePoints--;
                pos++;
                if (this.remainingCodePoints === 0) {
                  if (!this.finishElement(lone)) return;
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
          this.currentInstructionChars = 0;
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

  private pushElement(value: string): boolean {
    if (!this.hasOpcode) {
      this.hasOpcode = true;
      this.currentOpcode = value;
      return true;
    }
    if (this.currentArgs.length >= this.maxArgs) {
      this.fail('TOO_MANY_ARGS', `Instruction exceeded maximum argument count (${this.maxArgs}).`);
      return false;
    }
    this.currentArgs.push(value);
    return true;
  }

  private finishElement(finalChunk: string): boolean {
    let ok: boolean;
    if (this.elementParts.length === 0) {
      ok = this.pushElement(finalChunk);
    } else {
      if (finalChunk.length > 0) this.elementParts.push(finalChunk);
      ok = this.pushElement(this.elementParts.join(''));
      this.elementParts.length = 0;
    }
    if (!ok) return false;
    this.state = 'terminator';
    return true;
  }

  private fail(code: GuacParseErrorCode, message: string): void {
    const err = new GuacParseError(code, message);
    this.errorValue = err;
    this.state = 'error';
    this.hasOpcode = false;
    this.currentOpcode = '';
    this.currentArgs = [];
    this.currentInstructionChars = 0;
    this.elementParts.length = 0;
    this.pendingHighSurrogate = '';
    this.onerror?.(err);
    if (this.throwOnError) throw err;
  }
}

export function createFastGuacParser(options?: FastGuacParserOptions): FastGuacParser {
  return new FastGuacParser(options);
}
