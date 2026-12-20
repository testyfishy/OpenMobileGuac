/**
 * Pure, deterministic clause-by-clause committer for continuous on-device dictation.
 *
 * Maintains full-paragraph history so the speech recognizer can keep improving context across
 * long dictations, while automatically delivering each completed clause to the remote host
 * without ever re-pasting already-committed words (even when the recognizer retroactively
 * adjusts capitalization, punctuation, or minor contractions in earlier words).
 *
 * Zero DOM or timer coupling: callers pass timestamps explicitly into `update()` and `tick()`.
 */

export type DictationCommitMode = 'clause' | 'stop';

export interface ClauseCommitterOptions {
  readonly mode?: DictationCommitMode;
  /** Milliseconds a volatile clause boundary must remain unchanged before committing (default 750). */
  readonly stableHoldMs?: number;
  /** Milliseconds of unchanged pending text before a natural pause commits it (default 1550). */
  readonly silenceCommitMs?: number;
  /** Minimum words accumulated before a soft comma/semicolon triggers a mid-sentence split (default 10). */
  readonly minSoftClauseWords?: number;
}

export interface ClauseInput {
  /** Monotonic native segment counter so JS never guesses whether a rollover/reset occurred. */
  readonly segmentId?: number;
  /** Cumulative confirmed/stable text across the active dictation session. */
  readonly confirmed: string;
  /** Live mutable tail still being refined by the recognizer. */
  readonly volatile: string;
  /** Combined full session text (confirmed + volatile). */
  readonly fullText: string;
  readonly isFinal?: boolean;
}

export interface ClauseSnapshot {
  /** Exact text already delivered to the remote host in this dictation session. */
  readonly committedText: string;
  /** Uncommitted text already confirmed by the recognizer. */
  readonly pendingStable: string;
  /** Uncommitted volatile tail still being refined by the recognizer. */
  readonly pendingVolatile: string;
  /** Latest full cumulative transcript from the recognizer. */
  readonly fullText: string;
  /** Number of clauses committed so far in this dictation session. */
  readonly clauseCount: number;
}

interface WordSpan {
  readonly raw: string;
  readonly norm: string;
  readonly start: number;
  readonly end: number;
}

const DEFAULT_STABLE_HOLD_MS = 750;
const DEFAULT_SILENCE_COMMIT_MS = 1550;
const DEFAULT_MIN_SOFT_CLAUSE_WORDS = 10;
const REFINING_HOLD_MS = 450;
const MAX_DISPLAY_COMMITTED_CHARS = 2000;

/** Common English/Spanish abbreviations whose trailing period is not a clause boundary. */
const ABBREVIATIONS = new Set([
  'mr',
  'mrs',
  'ms',
  'dr',
  'prof',
  'sr',
  'jr',
  'st',
  'vs',
  'etc',
  'eg',
  'ie',
  'fig',
  'no',
  'vol',
  'inc',
  'ltd',
  'co',
  'dept',
  'approx',
  'est',
  'am',
  'pm',
  'srta',
  'sra',
  'ud',
  'uds',
  'ej',
]);

/** Strong sentence-ending punctuation (commits once the sentence completes). */
const STRONG_PUNCT = new Set(['.', '?', '!', '…', '。', '！', '？']);

/** Soft clause punctuation (only splits mid-sentence once enough context words have accumulated). */
const SOFT_PUNCT = new Set([',', ';', ':', '，', '；', '：']);

/** Punctuation characters that terminate a clause or sentence. */
const CLAUSE_PUNCT = new Set([...STRONG_PUNCT, ...SOFT_PUNCT]);

/** Leading punctuation that attaches directly to previously committed text without a space. */
const ATTACHING_LEADING_PUNCT = /^[,.?!;:)\]}…"”’'。！？，；：]/;

/** Common English two-word expansions ↔ apostrophe-stripped contractions for boundary alignment. */
const CONTRACTION_PAIRS = new Map<string, string>([
  ['donot', 'dont'],
  ['willnot', 'wont'],
  ['cannot', 'cant'],
  ['isnot', 'isnt'],
  ['arenot', 'arent'],
  ['wasnot', 'wasnt'],
  ['werenot', 'werent'],
  ['havenot', 'havent'],
  ['hasnot', 'hasnt'],
  ['hadnot', 'hadnt'],
  ['doesnot', 'doesnt'],
  ['didnot', 'didnt'],
  ['shouldnot', 'shouldnt'],
  ['wouldnot', 'wouldnt'],
  ['couldnot', 'couldnt'],
  ['iam', 'im'],
  ['itwill', 'itll'],
  ['theyare', 'theyre'],
  ['weare', 'were'],
  ['youare', 'youre'],
]);

function matchesMergedPair(first: string, second: string, single: string): boolean {
  const joined = first + second;
  return joined === single || CONTRACTION_PAIRS.get(joined) === single;
}

/** Normalize a raw word token for fuzzy prefix alignment (case-insensitive, stripped outer punct & apostrophes). */
function normalizeWord(raw: string): string {
  return raw
    .replace(
      /^[^\p{L}\p{N}\p{Extended_Pictographic}]+|[^\p{L}\p{N}\p{Extended_Pictographic}]+$/gu,
      '',
    )
    .replace(/['’]/g, '')
    .toLowerCase();
}

/**
 * Tokenize `text` into word spans for prefix alignment.
 * Splits hyphenated compounds (e.g. "on-device" → ["on", "device"]) while keeping trailing
 * punctuation on the final sub-token so alignment advances cleanly past attached punctuation.
 */
function tokenizeWords(text: string): WordSpan[] {
  const spans: WordSpan[] = [];
  const re = /\S+/g;
  let m: RegExpExecArray | null;
  while ((m = re.exec(text)) !== null) {
    const raw = m[0];
    const tokenStart = m.index;
    const tokenEnd = tokenStart + raw.length;
    if (raw.includes('-') && !raw.startsWith('-') && !raw.endsWith('-')) {
      const parts = raw.split('-');
      let cursor = tokenStart;
      let pushed = 0;
      for (let i = 0; i < parts.length; i++) {
        const part = parts[i] ?? '';
        const isLast = i === parts.length - 1;
        const end = isLast ? tokenEnd : cursor + part.length;
        const norm = normalizeWord(part);
        if (norm !== '') {
          spans.push({ raw: text.slice(cursor, end), norm, start: cursor, end });
          pushed++;
        }
        cursor += part.length + 1;
      }
      if (pushed > 0) continue;
    }
    const norm = normalizeWord(raw);
    if (norm !== '') {
      spans.push({ raw, norm, start: tokenStart, end: tokenEnd });
    }
  }
  return spans;
}

interface AlignmentResult {
  readonly endIndex: number;
  readonly resetDetected: boolean;
  readonly matchedWords: number;
}

/**
 * Find the character offset in `text` immediately following the already-committed word prefix.
 * Handles capitalization, punctuation, hyphenation, contractions, 1-word insertions/deletions,
 * and minor retroactive edits so already-committed words are NEVER emitted a second time — while
 * detecting when a speech recognizer resets its transcript buffer after a pause (zero/low prefix
 * overlap) so new sentences are never swallowed.
 */
function alignCommittedPrefix(text: string, committedWords: readonly string[]): AlignmentResult {
  if (committedWords.length === 0) return { endIndex: 0, resetDetected: false, matchedWords: 0 };
  const words = tokenizeWords(text);
  if (words.length === 0) return { endIndex: 0, resetDetected: false, matchedWords: 0 };

  // Fast path: exact normalized prefix match.
  if (words.length >= committedWords.length) {
    let exact = true;
    for (let i = 0; i < committedWords.length; i++) {
      if (words[i]?.norm !== committedWords[i]) {
        exact = false;
        break;
      }
    }
    if (exact) {
      return {
        endIndex: words[committedWords.length - 1]?.end ?? text.length,
        resetDetected: false,
        matchedWords: committedWords.length,
      };
    }
  }

  // Fuzzy alignment with bounded lookahead for 2→1 merges ("do not"→"dont"), 1→2 splits
  // ("setup"→"set up"), 1-word deletions ("Uh okay"→"Okay, sure"), 1-word insertions
  // ("Okay sure"→"Well okay sure"), and 1→1 substitutions. Track genuine word matches so a
  // complete utterance reset after a pause is distinguished from minor retroactive edits.
  let ci = 0;
  let wi = 0;
  let lastMatchedWordEnd = 0;
  let matchedWords = 0;
  let alignedSteps = 0;

  while (ci < committedWords.length && wi < words.length) {
    const cWord = committedWords[ci] ?? '';
    const wSpan = words[wi];
    if (!wSpan) break;

    if (wSpan.norm === cWord) {
      lastMatchedWordEnd = wSpan.end;
      matchedWords++;
      alignedSteps++;
      ci++;
      wi++;
      continue;
    }

    // 2→1 merge (e.g. ["do", "not"] → "dont" or ["let", "us"] → "lets").
    const cNext = committedWords[ci + 1];
    const wNext = words[wi + 1];
    if (
      cNext !== undefined &&
      (matchesMergedPair(cWord, cNext, wSpan.norm) ||
        (wNext !== undefined &&
          committedWords[ci + 2] !== undefined &&
          wNext.norm === committedWords[ci + 2]))
    ) {
      lastMatchedWordEnd = wSpan.end;
      matchedWords += 2;
      alignedSteps += 2;
      ci += 2;
      wi += 1;
      continue;
    }

    // 1→2 split (e.g. "setup" → ["set", "up"] or "dont" → ["do", "not"]).
    const wNext2 = words[wi + 2];
    if (
      wNext !== undefined &&
      (matchesMergedPair(wSpan.norm, wNext.norm, cWord) ||
        (wNext2 !== undefined && cNext !== undefined && wNext2.norm === cNext))
    ) {
      lastMatchedWordEnd = wNext.end;
      matchedWords += 1;
      alignedSteps += 1;
      ci += 1;
      wi += 2;
      continue;
    }

    // 1-word deletion in new text (e.g. "Uh okay" → "Okay, sure"): skip deleted committed word.
    if (cNext !== undefined && wSpan.norm === cNext) {
      alignedSteps++;
      ci += 1;
      continue;
    }

    // 1-word insertion in new text (e.g. "Okay sure" → "Well okay sure"): skip inserted token.
    if (wNext !== undefined && cWord === wNext.norm) {
      alignedSteps++;
      wi += 1;
      continue;
    }

    // 1→1 substitution (e.g. "too" → "two", "ok" → "okay", "2" → "two").
    lastMatchedWordEnd = wSpan.end;
    alignedSteps++;
    ci++;
    wi++;
  }

  // If the recognizer reset its transcript buffer to a brand-new utterance after a pause,
  // almost no words in `text` match the previously committed prefix. Treat `text` as a fresh
  // segment starting at index 0 instead of swallowing it!
  if (alignedSteps > 0) {
    const noMatchReset = matchedWords === 0 && (committedWords.length >= 2 || words.length >= 2);
    const lowOverlapReset = alignedSteps >= 3 && matchedWords / alignedSteps < 0.4;
    if (noMatchReset || lowOverlapReset) {
      return { endIndex: 0, resetDetected: true, matchedWords };
    }
  }

  // If the recognizer has not yet emitted more words than already committed, nothing is uncommitted.
  if (ci < committedWords.length) {
    return { endIndex: text.length, resetDetected: false, matchedWords };
  }
  return { endIndex: lastMatchedWordEnd, resetDetected: false, matchedWords };
}

/** Trim long committed history to a sliding display window cleanly on a word boundary. */
function trimDisplayWindow(text: string, maxChars: number): string {
  if (text.length <= maxChars) return text;
  const cutStart = text.length - maxChars;
  const nextSpace = text.slice(cutStart).search(/\s/);
  if (nextSpace === -1) {
    return text.slice(cutStart);
  }
  const trimmed = text.slice(cutStart + nextSpace).replace(/^\s+/, '');
  return trimmed.length > 0 ? trimmed : text.slice(cutStart);
}

function findCommittedEndIndex(text: string, committedWords: readonly string[]): number {
  return alignCommittedPrefix(text, committedWords).endIndex;
}

/** True if the period at `idx` in `text` belongs to an abbreviation (e.g. "e.g.", "Mr.", "U.S."). */
function isAbbreviationPeriod(text: string, idx: number): boolean {
  if (text[idx] !== '.') return false;
  // Walk backwards over the contiguous non-whitespace token ending at idx.
  let start = idx;
  while (start > 0 && !/\s/.test(text[start - 1] ?? '')) {
    start--;
  }
  const token = text.slice(start, idx + 1);
  // Dotted multi-initials like "e.g.", "i.e.", "U.S.", "a.m.", "p.m."
  if (/^(?:[A-Za-z]\.){2,}$/.test(token)) return true;
  // Single capital initial like "J." in "J. Smith"
  if (/^[A-Z]\.$/.test(token)) return true;
  const bare = token.replace(/[^A-Za-z]/g, '').toLowerCase();
  return ABBREVIATIONS.has(bare);
}

/** True if punctuation at `idx` is inside a number or timestamp (e.g. "3.14", "1,000", "12:30"). */
function isNumericPunctuation(text: string, idx: number): boolean {
  const ch = text[idx];
  if (ch !== '.' && ch !== ',' && ch !== ':') return false;
  const prev = idx > 0 ? (text[idx - 1] ?? '') : '';
  const next = idx + 1 < text.length ? (text[idx + 1] ?? '') : '';
  return /\d/.test(prev) && /\d/.test(next);
}

/**
 * Find the character end index (exclusive) of the LAST valid commit boundary in `tail`.
 *
 * - Strong sentence punctuation (`.`, `?`, `!`, `\n`) commits as soon as the sentence finishes.
 * - Soft clause punctuation (`,`, `;`, `:`) only commits once at least `minSoftClauseWords`
 *   words have accumulated, allowing local ASR models (Hex/Parakeet, Apple) to refine wider
 *   context before pushing across to the host.
 * - When `requireTrailingWord` is `false` (confirmed text): boundary may be followed by
 *   whitespace or end-of-string.
 * - When `requireTrailingWord` is `true` (volatile text): boundary MUST be followed by
 *   whitespace (or newline) and at least one subsequent word token.
 */
function findLastClauseBoundary(
  tail: string,
  requireTrailingWord: boolean,
  minSoftClauseWords: number = 1,
): number {
  let bestEnd = -1;

  for (let i = 0; i < tail.length; i++) {
    const ch = tail[i] ?? '';
    const isNewline = ch === '\n';
    const isPunct = CLAUSE_PUNCT.has(ch);
    if (!isNewline && !isPunct) continue;

    if (isPunct) {
      if (isNumericPunctuation(tail, i)) continue;
      if (ch === '.' && isAbbreviationPeriod(tail, i)) continue;
    }

    // Consume closing quotes/parens directly following sentence punctuation (e.g. `done."` or `done.)`).
    let end = i + 1;
    if (isPunct) {
      while (end < tail.length && /["”’')\]]/.test(tail[end] ?? '')) {
        end++;
      }
    }

    const after = tail.slice(end);
    if (isNewline) {
      if (requireTrailingWord) {
        if (tokenizeWords(after).length > 0) bestEnd = end;
      } else {
        bestEnd = end;
      }
      continue;
    }

    // Punctuation boundary: must be at end of string or followed by whitespace (except CJK punct).
    const isCjkPunct = /[。！？，；：]/.test(ch);
    const atEnd = end === tail.length;
    const followedBySpace = end < tail.length && /\s/.test(tail[end] ?? '');
    if (!isCjkPunct && !atEnd && !followedBySpace) continue;

    if (SOFT_PUNCT.has(ch) && minSoftClauseWords > 1) {
      if (tokenizeWords(tail.slice(0, end)).length < minSoftClauseWords) continue;
    }

    if (requireTrailingWord) {
      if (tokenizeWords(after).length > 0) bestEnd = end;
    } else {
      bestEnd = end;
    }
  }

  // Ensure the slice before bestEnd contains at least one word (don't commit bare punctuation alone).
  if (bestEnd > 0 && tokenizeWords(tail.slice(0, bestEnd)).length === 0) {
    return -1;
  }
  return bestEnd;
}

/** True if `text` ends with a valid clause/sentence punctuation mark. */
function endsWithClausePunctuation(text: string): boolean {
  const trimmed = text.replace(/[ \t]+$/, '');
  if (trimmed.length === 0) return false;
  return findLastClauseBoundary(trimmed, false) === trimmed.length;
}

/** Trim horizontal spaces/tabs while preserving intentional line breaks. */
function trimHorizontal(text: string): string {
  return text.replace(/^[ \t]+|[ \t]+$/g, '');
}

/** Format a raw newly-committed chunk with clean spacing relative to `committedText`. */
function formatDelta(committedText: string, rawChunk: string): string | null {
  const cleaned = trimHorizontal(rawChunk);
  if (cleaned.length === 0) return null;
  if (committedText.length === 0) return cleaned;
  if (/\s$/.test(committedText)) return cleaned;
  if (/^\s/.test(cleaned) || ATTACHING_LEADING_PUNCT.test(cleaned)) return cleaned;
  return ` ${cleaned}`;
}

export class ClauseCommitter {
  private mode: DictationCommitMode;
  private readonly stableHoldMs: number;
  private readonly silenceCommitMs: number;
  private readonly minSoftClauseWords: number;

  private committedText = '';
  private committedWords: string[] = [];
  private previousSegmentWords: string[] = [];
  private tentativeResetOpeningWord: string | null = null;
  private lastSegmentId: number | undefined = undefined;
  private committedWordsVersion = 0;
  private readonly endIndexCache = new Map<string, number>();
  private endIndexCacheVersion = -1;
  private clauseCount = 0;

  private lastConfirmed = '';
  private lastFullText = '';

  private lastPendingKey = '';
  private lastPendingChangedAt = 0;
  private lastObservedNowMs = 0;

  private lastVolatileCandidate = '';
  private volatileCandidateSince = 0;

  constructor(options: ClauseCommitterOptions = {}) {
    this.mode = options.mode ?? 'clause';
    this.stableHoldMs = options.stableHoldMs ?? DEFAULT_STABLE_HOLD_MS;
    this.silenceCommitMs = options.silenceCommitMs ?? DEFAULT_SILENCE_COMMIT_MS;
    this.minSoftClauseWords = options.minSoftClauseWords ?? DEFAULT_MIN_SOFT_CLAUSE_WORDS;
  }

  getMode(): DictationCommitMode {
    return this.mode;
  }

  setMode(mode: DictationCommitMode): void {
    this.mode = mode;
    this.lastVolatileCandidate = '';
    this.volatileCandidateSince = 0;
  }

  /** Reset all session state for a fresh dictation utterance. */
  reset(): void {
    this.committedText = '';
    this.setCommittedWords([]);
    this.previousSegmentWords = [];
    this.tentativeResetOpeningWord = null;
    this.lastSegmentId = undefined;
    this.clauseCount = 0;
    this.lastConfirmed = '';
    this.lastFullText = '';
    this.lastPendingKey = '';
    this.lastPendingChangedAt = 0;
    this.lastObservedNowMs = 0;
    this.lastVolatileCandidate = '';
    this.volatileCandidateSince = 0;
  }

  /**
   * Process an updated cumulative transcript snapshot from the recognizer.
   * Returns the exact delta string to deliver to the host right now, or `null` if holding.
   */
  update(input: ClauseInput, nowMs: number = Date.now()): string | null {
    this.lastObservedNowMs = nowMs;
    this.lastConfirmed = input.confirmed;
    this.lastFullText =
      input.fullText.length > 0
        ? input.fullText
        : input.confirmed.length > 0 && input.volatile.length > 0
          ? `${input.confirmed} ${input.volatile}`
          : input.confirmed || input.volatile;

    // 1. Explicit native segment rollover via `segmentId`.
    // Use fuzzy alignment so cumulative streams that refine an earlier word across a window
    // slide (e.g. "diction" -> "dictation") NEVER wipe `committedWords` or re-paste the whole
    // paragraph, while genuine non-cumulative segment replacements roll over cleanly.
    let explicitSegmentRollover = false;
    if (input.segmentId !== undefined) {
      if (
        this.lastSegmentId !== undefined &&
        input.segmentId !== this.lastSegmentId &&
        this.committedWords.length > 0
      ) {
        const segWords = tokenizeWords(this.lastFullText);
        const segAlign = alignCommittedPrefix(this.lastFullText, this.committedWords);
        const sameLengthNewStart =
          segWords.length <= this.committedWords.length &&
          segWords[0]?.norm !== this.committedWords[0];
        if (segAlign.resetDetected || sameLengthNewStart) {
          explicitSegmentRollover = true;
          this.setCommittedWords([]);
          this.previousSegmentWords = [];
          this.tentativeResetOpeningWord = null;
          this.lastVolatileCandidate = '';
          this.volatileCandidateSince = 0;
        }
      }
      this.lastSegmentId = input.segmentId;
    }

    // 2. Heuristic buffer-reset detection with tentative-reset protection:
    // NEVER permanently wipe `committedWords` on a single non-final partial flicker!
    if (!explicitSegmentRollover) {
      if (this.previousSegmentWords.length > 0 && this.tentativeResetOpeningWord !== null) {
        const prevAlignment = alignCommittedPrefix(this.lastFullText, this.previousSegmentWords);
        if (!prevAlignment.resetDetected) {
          // Next partial snapped back to the full cumulative buffer: restore seamlessly!
          this.setCommittedWords(this.previousSegmentWords);
          this.previousSegmentWords = [];
          this.tentativeResetOpeningWord = null;
        } else {
          const opening = tokenizeWords(this.lastFullText)[0]?.norm ?? null;
          if (
            input.isFinal === true ||
            (opening !== null && opening === this.tentativeResetOpeningWord)
          ) {
            // Second consecutive consistent low-overlap partial (same opening word) or final:
            // lock in the segment reset.
            this.previousSegmentWords = [];
            this.tentativeResetOpeningWord = null;
          } else {
            this.tentativeResetOpeningWord = opening;
          }
        }
      } else {
        const fullAlignment = alignCommittedPrefix(this.lastFullText, this.committedWords);
        if (fullAlignment.resetDetected) {
          if (input.isFinal === true) {
            this.setCommittedWords([]);
            this.previousSegmentWords = [];
            this.tentativeResetOpeningWord = null;
          } else {
            this.previousSegmentWords = this.committedWords;
            this.setCommittedWords([]);
            this.tentativeResetOpeningWord = tokenizeWords(this.lastFullText)[0]?.norm ?? null;
          }
          this.lastVolatileCandidate = '';
          this.volatileCandidateSince = 0;
        }
      }
    }

    const pendingFull = this.uncommittedTail(this.lastFullText);
    const pendingKey = trimHorizontal(pendingFull);
    if (pendingKey !== this.lastPendingKey) {
      this.lastPendingKey = pendingKey;
      this.lastPendingChangedAt = nowMs;
    }

    if (this.mode !== 'clause' || this.tentativeResetOpeningWord !== null) {
      this.lastVolatileCandidate = '';
      this.volatileCandidateSince = 0;
      return null;
    }

    // 1. Confirmed boundary → instant commit once a full sentence or long (>=10 words) clause finishes.
    const confirmedTail = this.uncommittedTail(this.lastConfirmed);
    const confirmedBoundary = findLastClauseBoundary(confirmedTail, false, this.minSoftClauseWords);
    if (confirmedBoundary > 0) {
      const chunk = confirmedTail.slice(0, confirmedBoundary);
      const delta = this.commitChunk(chunk, nowMs);
      if (delta !== null) return delta;
    }

    // 2. Volatile boundary + trailing word + stability hold so model context refines before push.
    const volatileBoundary = findLastClauseBoundary(pendingFull, true, this.minSoftClauseWords);
    if (volatileBoundary > 0) {
      const candidate = trimHorizontal(pendingFull.slice(0, volatileBoundary));
      if (candidate.length > 0) {
        if (candidate === this.lastVolatileCandidate) {
          if (nowMs - this.volatileCandidateSince >= this.stableHoldMs) {
            return this.commitChunk(candidate, nowMs);
          }
        } else {
          this.lastVolatileCandidate = candidate;
          this.volatileCandidateSince = nowMs;
        }
      }
    } else {
      this.lastVolatileCandidate = '';
      this.volatileCandidateSince = 0;
    }

    return null;
  }

  /**
   * Advance time-based stability and natural-pause commit checks.
   * Call periodically (e.g. every 250 ms) while listening.
   */
  tick(nowMs: number = Date.now()): string | null {
    this.lastObservedNowMs = nowMs;
    if (this.mode !== 'clause') return null;

    // 1. Check if a volatile punctuation boundary has been stable for `stableHoldMs`.
    if (
      this.lastVolatileCandidate.length > 0 &&
      nowMs - this.volatileCandidateSince >= this.stableHoldMs
    ) {
      const candidate = this.lastVolatileCandidate;
      return this.commitChunk(candidate, nowMs);
    }

    // 2. Check natural pause / silence commit (`silenceCommitMs`).
    const pendingFull = trimHorizontal(this.uncommittedTail(this.lastFullText));
    if (pendingFull.length === 0) return null;
    if (
      this.lastPendingChangedAt === 0 ||
      nowMs - this.lastPendingChangedAt < this.silenceCommitMs
    ) {
      return null;
    }

    const pendingWords = tokenizeWords(pendingFull);
    const pendingConfirmed = trimHorizontal(this.uncommittedTail(this.lastConfirmed));
    const qualifies =
      pendingWords.length >= 2 ||
      (pendingWords.length >= 1 && endsWithClausePunctuation(pendingFull)) ||
      pendingConfirmed.length > 0;

    if (!qualifies) return null;
    return this.commitChunk(pendingFull, nowMs);
  }

  /**
   * Flush any remaining uncommitted text (used on Mic-Off, manual Send, or recognizer final event).
   * Returns the exact delta to deliver, or `null` if nothing uncommitted remains.
   */
  flushAll(finalText?: string): string | null {
    if (finalText !== undefined && finalText.length > 0) {
      this.lastFullText = finalText;
      this.lastConfirmed = finalText;
      if (this.previousSegmentWords.length > 0) {
        const prevAlign = alignCommittedPrefix(this.lastFullText, this.previousSegmentWords);
        if (!prevAlign.resetDetected) {
          this.setCommittedWords(this.previousSegmentWords);
        }
        this.previousSegmentWords = [];
        this.tentativeResetOpeningWord = null;
      }
    }
    const remaining = this.uncommittedTail(this.lastFullText);
    if (trimHorizontal(remaining).length === 0) return null;
    return this.commitChunk(remaining, Date.now());
  }

  /** Current UI preview snapshot (Green committed + Orange refining/accumulating + Gray spoken). */
  getSnapshot(): ClauseSnapshot {
    const confirmedTail = trimHorizontal(this.uncommittedTail(this.lastConfirmed));
    const fullTail = trimHorizontal(this.uncommittedTail(this.lastFullText));

    let pendingStable = confirmedTail;
    let pendingVolatile = '';

    if (fullTail.length > 0) {
      if (pendingStable.length === 0) {
        // When the recognizer hasn't emitted a separate `confirmed` slice yet (e.g. Apple mid-turn),
        // highlight already-accumulated clauses (up to a soft/strong boundary with trailing words)
        // or text holding for refinement (>= 450ms unchanged) in Orange (`pendingStable`), while
        // the freshest spoken tail stays Gray (`pendingVolatile`).
        const softSplit = findLastClauseBoundary(fullTail, true, 1);
        if (softSplit > 0) {
          pendingStable = trimHorizontal(fullTail.slice(0, softSplit));
          pendingVolatile = trimHorizontal(fullTail.slice(softSplit));
        } else if (
          this.lastPendingChangedAt > 0 &&
          this.lastObservedNowMs - this.lastPendingChangedAt >= REFINING_HOLD_MS &&
          tokenizeWords(fullTail).length >= 2
        ) {
          pendingStable = fullTail;
          pendingVolatile = '';
        } else {
          pendingVolatile = fullTail;
        }
      } else if (fullTail.startsWith(pendingStable)) {
        pendingVolatile = trimHorizontal(fullTail.slice(pendingStable.length));
      } else {
        // Fallback if fullText and confirmed diverged slightly: derive volatile beyond stable words.
        const stableWords = tokenizeWords(pendingStable).map((w) => w.norm);
        const endInFull = findCommittedEndIndex(fullTail, stableWords);
        pendingVolatile = trimHorizontal(fullTail.slice(endInFull));
      }
    } else {
      pendingStable = '';
    }

    return {
      committedText: this.committedText,
      pendingStable,
      pendingVolatile,
      fullText: this.lastFullText,
      clauseCount: this.clauseCount,
    };
  }

  private setCommittedWords(words: string[]): void {
    this.committedWords = words;
    this.committedWordsVersion++;
  }

  private getCachedCommittedEndIndex(text: string): number {
    if (this.endIndexCacheVersion !== this.committedWordsVersion) {
      this.endIndexCache.clear();
      this.endIndexCacheVersion = this.committedWordsVersion;
    }
    const cached = this.endIndexCache.get(text);
    if (cached !== undefined) return cached;
    const endIndex = findCommittedEndIndex(text, this.committedWords);
    if (this.endIndexCache.size >= 4) {
      this.endIndexCache.clear();
    }
    this.endIndexCache.set(text, endIndex);
    return endIndex;
  }

  private uncommittedTail(text: string): string {
    if (text.length === 0) return '';
    let start = this.getCachedCommittedEndIndex(text);
    // If the previously committed clause ended with a newline (e.g. "Line one\n"),
    // advance past that same newline in the cumulative text so it is never duplicated.
    if (this.committedText.endsWith('\n')) {
      while (start < text.length && (text[start] === ' ' || text[start] === '\t')) {
        start++;
      }
      if (text[start] === '\r' && text[start + 1] === '\n') {
        start += 2;
      } else if (text[start] === '\n') {
        start += 1;
      }
    }
    return start >= text.length ? '' : text.slice(start);
  }

  private commitChunk(rawChunk: string, nowMs: number): string | null {
    const delta = formatDelta(this.committedText, rawChunk);
    if (delta === null) return null;

    // Committing into the active segment locks in any tentative reset.
    this.previousSegmentWords = [];
    this.tentativeResetOpeningWord = null;

    this.committedText = trimDisplayWindow(this.committedText + delta, MAX_DISPLAY_COMMITTED_CHARS);
    const newWords = tokenizeWords(delta).map((w) => w.norm);
    for (const w of newWords) {
      this.committedWords.push(w);
    }
    this.committedWordsVersion++;
    this.clauseCount += 1;

    // Reset timers & candidates against the new uncommitted tail.
    this.lastVolatileCandidate = '';
    this.volatileCandidateSince = 0;
    const nextPending = trimHorizontal(this.uncommittedTail(this.lastFullText));
    this.lastPendingKey = nextPending;
    this.lastPendingChangedAt = nextPending.length > 0 ? nowMs : 0;

    return delta;
  }
}
