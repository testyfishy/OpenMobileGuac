/**
 * Deterministic post-transcription text cleaner ported from `kitlangton/Hex`
 * (`WordRemoval.swift` + `WordRemapping.swift`).
 *
 * Pure, allocation-light, and safe for clause-by-clause streaming: leading whitespace
 * injected by `ClauseCommitter` (inter-clause `' '` or paragraph `'\n'`) is always
 * preserved unless the entire clause collapses to empty after cleanup.
 */

export interface WordRemappingRule {
  readonly match: string;
  readonly replacement: string;
}

export interface CleanDictationTextOptions {
  readonly removeFillers: boolean;
  readonly remappings: readonly WordRemappingRule[];
}

/** Whole-word vocal filler tokens (uh/uhh, um/umm, er/err, hm/hmm), avoiding hyphenated words like "uh-oh". */
const FILLER_WORD_RE = /(?<![\p{L}\p{N}_-])(?:uh+|um+|er+|hm+)(?![\p{L}\p{N}_-])/giu;

/** True when a string contains at least one letter, digit, or pictographic symbol. */
const HAS_WORD_CHAR_RE = /[\p{L}\p{N}\p{Extended_Pictographic}]/u;

function escapeRegex(literal: string): string {
  return literal.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
}

function unescapeReplacement(raw: string): string {
  return raw.replace(/\\([nt\\])/g, (_m, ch: string) => {
    if (ch === 'n') return '\n';
    if (ch === 't') return '\t';
    return '\\';
  });
}

/**
 * Parse multiline user word-remapping rules.
 *
 * Supported line formats:
 * - `from => to`
 * - `from -> to`
 * - `from = to`
 *
 * Blank lines and `#` comment lines are ignored. `\n`, `\t`, and `\\` escape sequences are
 * supported in `replacement`.
 */
export function parseWordRemappings(raw: string): readonly WordRemappingRule[] {
  if (raw.length === 0) return [];
  const rules: WordRemappingRule[] = [];
  const lines = raw.split(/\r?\n/);

  for (const line of lines) {
    const trimmed = line.trim();
    if (trimmed.length === 0 || trimmed.startsWith('#')) continue;

    let sepIndex = trimmed.indexOf('=>');
    let sepLength = 2;
    if (sepIndex === -1) {
      sepIndex = trimmed.indexOf('->');
      sepLength = 2;
    }
    if (sepIndex === -1) {
      sepIndex = trimmed.indexOf('=');
      sepLength = 1;
    }
    if (sepIndex <= 0) continue;

    const match = trimmed.slice(0, sepIndex).trim();
    if (match.length === 0) continue;

    const rawReplacement = trimmed.slice(sepIndex + sepLength).trim();
    const replacement = unescapeReplacement(rawReplacement);
    rules.push({ match, replacement });
  }

  return rules;
}

/**
 * Apply Hex's 6-rule punctuation and whitespace sanitizer after filler removal:
 * 1. Collapse repeated horizontal spaces (`[ \t]{2,}` → `' '`)
 * 2. Remove spaces before `,.!?;:`
 * 3. Dedupe repeated `,,` and `..` (while preserving `...` ellipses)
 * 4. Strip stray leading `[,;:]` at the start of a line when filler removal exposed it
 * 5. Clean horizontal whitespace adjacent to newlines (`[ \t]+\n` and `\n[ \t]+`)
 * 6. Trim horizontal leading/trailing spaces on the clause body (leading clause prefix is restored separately)
 */
function sanitizeAfterFillerRemoval(body: string, fillerRemoved: boolean): string {
  let out = body;

  // 1. Collapse runs of horizontal whitespace.
  out = out.replace(/[ \t]{2,}/g, ' ');

  // 2. Remove horizontal spaces immediately before closing punctuation.
  out = out.replace(/[ \t]+([,.!?;:])/g, '$1');

  // 3. Dedupe repeated commas and double-periods without breaking `...` ellipses.
  out = out.replace(/,{2,}/g, ',');
  out = out.replace(/\.{4,}/g, '...');
  out = out.replace(/(?<!\.)\.\.(?!\.)/g, '.');
  if (fillerRemoved) {
    // Collapse stray comma left right before sentence punctuation (e.g. "Yes, um." -> "Yes,." -> "Yes.").
    out = out.replace(/,([.!?])/g, '$1');
  }

  // 4. Strip stray leading `[,;:]` at the start of the text or any line when exposed by filler removal.
  if (fillerRemoved) {
    out = out.replace(/(^|\n)[ \t]*[,;:]+[ \t]*/g, '$1');
  }

  // 5. Clean horizontal whitespace adjacent to line breaks.
  out = out.replace(/[ \t]+\n/g, '\n');
  out = out.replace(/\n[ \t]+/g, '\n');

  // 6. Collapse any spaces created by rule 4 and trim horizontal edges of the body.
  out = out.replace(/[ \t]{2,}/g, ' ');
  out = out.replace(/^[ \t]+|[ \t]+$/g, '');

  return out;
}

/**
 * Clean a dictation delta string according to Hex's filler-removal and word-remapping rules.
 *
 * Leading whitespace (`' '` or `'\n'`) is preserved so `ClauseCommitter`'s inter-clause
 * spacing and paragraph breaks are never stripped. Returns `''` if the entire clause was
 * eliminated (e.g. the user only said `"um"`).
 */
export function cleanDictationText(text: string, options: CleanDictationTextOptions): string {
  if (text.length === 0) return '';
  const { removeFillers, remappings } = options;
  if (!removeFillers && remappings.length === 0) return text;

  const leadingMatch = /^[ \t\r\n]+/.exec(text);
  const leadingWs = leadingMatch ? leadingMatch[0] : '';
  let body = leadingWs.length > 0 ? text.slice(leadingWs.length) : text;

  if (body.length === 0) {
    return leadingWs.includes('\n') ? leadingWs : '';
  }

  const hadWordChars = HAS_WORD_CHAR_RE.test(body);

  if (removeFillers) {
    let fillerRemoved = false;
    body = body.replace(FILLER_WORD_RE, () => {
      fillerRemoved = true;
      return '';
    });

    body = sanitizeAfterFillerRemoval(body, fillerRemoved);

    // If the clause originally had spoken words and removing fillers left only bare punctuation
    // (e.g. "Um." or "Uh, um,"), drop the entire clause instead of pasting stray punctuation.
    if (fillerRemoved && hadWordChars && !HAS_WORD_CHAR_RE.test(body)) {
      return '';
    }
    if (body.length === 0) return '';
  }

  if (remappings.length > 0) {
    let deletedAny = false;
    for (const rule of remappings) {
      if (rule.match.length === 0) continue;
      const re = new RegExp(
        `(?<![\\p{L}\\p{N}_])${escapeRegex(rule.match)}(?![\\p{L}\\p{N}_])`,
        'giu',
      );
      body = body.replace(re, () => {
        if (rule.replacement.length === 0) deletedAny = true;
        return rule.replacement;
      });
    }
    if (deletedAny) {
      body = body.replace(/[ \t]{2,}/g, ' ').replace(/[ \t]+([,.!?;:])/g, '$1');
      body = body.replace(/^[ \t]+|[ \t]+$/g, '');
    }
    if (body.length === 0) return '';
  }

  if (leadingWs.length === 0) return body;
  // If a remapping turned the start of the body into a newline, avoid leaving a trailing space before it.
  if (body.startsWith('\n')) {
    const cleanPrefix = leadingWs.replace(/[ \t]+$/, '');
    return `${cleanPrefix}${body}`;
  }
  return `${leadingWs}${body}`;
}
