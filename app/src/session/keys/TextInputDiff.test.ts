import { describe, expect, it } from 'vitest';
import { KEYSYM, KeyModel } from './KeyModel.ts';
import {
  CONTEXT_SENTINEL,
  DEFAULT_SENTINEL,
  DOUBLE_SPACE_WINDOW_MS,
  DoubleSpacePunctuator,
  caretResync,
  diffTextInput,
  initialTextInput,
  textInputKeyEvents,
  type TextInputOptions,
  type TextInputUpdate,
} from './TextInputDiff.ts';

const S = DEFAULT_SENTINEL;

/** Simulates the host: feeds successive field values, applying resets like the bridge would. */
function session(
  values: [string, boolean][],
  options: Partial<TextInputOptions> = {},
): { updates: TextInputUpdate[]; remote: string } {
  let baseline = initialTextInput(options);
  let remote = '';
  const updates: TextInputUpdate[] = [];
  for (const [value, composing] of values) {
    const u = diffTextInput(baseline, value, composing, options);
    updates.push(u);
    const r = [...remote];
    r.splice(Math.max(0, r.length - u.backspaces), u.backspaces);
    remote = r.join('') + u.text;
    baseline = u.baseline;
  }
  return { updates, remote };
}

describe('diffTextInput', () => {
  // [name, baseline, value, composing, backspaces, text, reset]
  const rows: [string, string, string, boolean, number, string, boolean][] = [
    ['plain insert', S, S + 'a', false, 0, 'a', false],
    ['insert after existing text', S + 'ab', S + 'abc', false, 0, 'c', false],
    ['backspace on typed text', S + 'ab', S + 'a', false, 1, '', false],
    ['backspace on the sentinel', S, '', false, 1, '', true],
    ['no change', S + 'ab', S + 'ab', false, 0, '', false],
    ['space ends the word: reset', S + 'hi', S + 'hi ', false, 0, ' ', true],
    ['newline: reset', S + 'ls', S + 'ls\n', false, 0, '\n', true],
    ['autocorrect replaces the word on space', S + 'teh', S + 'the ', false, 2, 'he ', true],
    ['suggestion replaces the whole word', S + 'helo', S + 'hello', false, 1, 'lo', false],
    [
      'paste of multi-char text',
      S,
      S + 'https://example.org/a?b=c',
      false,
      0,
      'https://example.org/a?b=c',
      false,
    ],
    [
      'paste ending in a newline resets',
      S,
      S + 'line one\nline two\n',
      false,
      0,
      'line one\nline two\n',
      true,
    ],
    ['word delete', S + 'foo bar', S + 'foo ', false, 3, '', true],
    ['select-all + type replaces everything (sentinel lost)', S + 'ab', 'x', false, 3, 'x', true],
    ['astral char backspace counts one code point', S + 'a😀', S + 'a', false, 1, '', false],
    ['sentinel characters are never typed', S, S + 'a' + S + 'b', false, 0, 'ab', false],
    ['composing: never reset even at a space', S + 'ab', S + 'ab ', true, 0, ' ', false],
    ['composing: never reset even without the sentinel', S, '', true, 1, '', false],
  ];

  it.each(rows)('%s', (_n, baseline, value, composing, backspaces, text, reset) => {
    const u = diffTextInput(baseline, value, composing);
    expect({ backspaces: u.backspaces, text: u.text, reset: u.reset }).toEqual({
      backspaces,
      text,
      reset,
    });
    expect(u.baseline).toBe(reset ? S : value);
  });

  it('resets after maxLength code points', () => {
    const u = diffTextInput(S + 'abc', S + 'abcd', false, { maxLength: 4 });
    expect(u.reset).toBe(true);
    expect(diffTextInput(S + 'ab', S + 'abc', false, { maxLength: 4 }).reset).toBe(false);
  });

  it('multi-character sentinel: backspace into it sends one Backspace and resets', () => {
    const sentinel = S + S + S;
    const u = diffTextInput(sentinel, S + S, false, { sentinel });
    expect([u.backspaces, u.text, u.reset, u.baseline]).toEqual([1, '', true, sentinel]);
  });

  it('empty sentinel option falls back to the default', () => {
    expect(initialTextInput({ sentinel: '' })).toBe(S);
    expect(diffTextInput(S, S + 'a', false, { sentinel: '' }).text).toBe('a');
  });
});

describe('IME composition', () => {
  // Japanese romaji input: k → か → かn → かな → 仮名 (conversion) → commit.
  const kana: [string, boolean][] = [
    [S + 'k', true],
    [S + 'か', true],
    [S + 'かn', true],
    [S + 'かな', true],
    [S + '仮名', true],
    [S + '仮名', false], // compositionend + final input
  ];

  it('incremental (default): sends updates live, remote ends correct', () => {
    const { updates, remote } = session(kana);
    expect(updates.map((u) => [u.backspaces, u.text])).toEqual([
      [0, 'k'],
      [1, 'か'],
      [0, 'n'],
      [1, 'な'],
      [2, '仮名'],
      [0, ''],
    ]);
    expect(remote).toBe('仮名');
    expect(updates.every((u) => !u.reset)).toBe(true);
  });

  it('commit mode: nothing while composing, the committed text on end', () => {
    const { updates, remote } = session(kana, { composition: 'commit' });
    expect(updates.slice(0, 5).every((u) => u.backspaces === 0 && u.text === '')).toBe(true);
    expect(updates[5]).toMatchObject({ backspaces: 0, text: '仮名' });
    expect(remote).toBe('仮名');
  });

  it('Android-style composing Latin word with autocorrect on space', () => {
    const { remote, updates } = session([
      [S + 't', true],
      [S + 'te', true],
      [S + 'teh', true],
      [S + 'the ', false], // keyboard commits its correction together with the space
      [S + 'c', true],
      [S + 'ca', true],
      [S + 'cat', false],
    ]);
    expect(remote).toBe('the cat');
    expect(updates[3]?.reset).toBe(true);
  });

  it('swipe typing inserts whole words and the auto-space', () => {
    const { remote } = session([
      [S + 'hello', true],
      [S + 'hello', false],
      [S + 'hello world', true],
      [S + 'hello world', false],
    ]);
    expect(remote).toBe('hello world');
  });

  it('backspace during composition shrinks the composing text', () => {
    const { remote } = session([
      [S + 'abc', true],
      [S + 'ab', true],
      [S + 'ab', false],
    ]);
    expect(remote).toBe('ab');
  });

  it('repeated backspace on an empty field keeps working after each reset', () => {
    const { updates } = session([
      ['', false],
      ['', false],
      ['', false],
    ]);
    expect(updates.map((u) => u.backspaces)).toEqual([1, 1, 1]);
    expect(updates.every((u) => u.reset)).toBe(true);
  });
});

describe('textInputKeyEvents', () => {
  it('sends Backspaces then the text, honouring sticky modifiers on the first key', () => {
    const keys = new KeyModel();
    keys.tapModifier('Ctrl');
    const events = textInputKeyEvents({ backspaces: 2, text: 'x', baseline: S, reset: true }, keys);
    const ctrl = 0xffe3;
    const bs = KEYSYM.BackSpace;
    expect(events).toEqual([
      { keysym: ctrl, pressed: true },
      { keysym: bs, pressed: true },
      { keysym: bs, pressed: false },
      { keysym: ctrl, pressed: false },
      { keysym: bs, pressed: true },
      { keysym: bs, pressed: false },
      { keysym: 0x78, pressed: true },
      { keysym: 0x78, pressed: false },
    ]);
  });

  it('no-op update produces no events', () => {
    expect(
      textInputKeyEvents({ backspaces: 0, text: '', baseline: S, reset: false }, new KeyModel()),
    ).toEqual([]);
  });
});

describe('commit-on-word mode (KEY-2 fallback)', () => {
  const W = { commit: 'word' } as const;

  it('holds a word until a boundary, then sends it whole', () => {
    const { updates, remote } = session(
      [
        [S + 'h', false],
        [S + 'he', false],
        [S + 'hey', false],
        [S + 'hey ', false],
      ],
      W,
    );
    expect(updates.slice(0, 3).map((u) => u.text)).toEqual(['', '', '']);
    expect(updates[3]?.text).toBe('hey ');
    expect(updates[3]?.reset).toBe(true);
    expect(remote).toBe('hey ');
  });

  it('punctuation is a boundary; editing the held word sends nothing', () => {
    const { updates, remote } = session(
      [
        [S + 'abc', false],
        [S + 'ab', false],
        [S + 'abx.', false],
      ],
      W,
    );
    expect(updates.map((u) => u.text)).toEqual(['', '', 'abx.']);
    expect(remote).toBe('abx.');
  });

  it('Backspace into already-sent text is sent at once (with the held text)', () => {
    const u = diffTextInput(S + 'ab', S + 'a', false, W);
    expect([u.backspaces, u.text]).toEqual([1, '']);
    const empty = diffTextInput(S, '', false, W);
    expect([empty.backspaces, empty.reset]).toEqual([1, true]);
  });

  it('flush sends the held word (blur, key bar, click)', () => {
    const u = diffTextInput(S, S + 'pass', false, { ...W, flush: true });
    expect(u.text).toBe('pass');
  });

  it('holds composition until it ends', () => {
    expect(diffTextInput(S, S + 'にほ', true, W).text).toBe('');
    expect(diffTextInput(S, S + '日本 ', false, W).text).toBe('日本 ');
  });

  it('maxLength forces a send', () => {
    const long = 'x'.repeat(10);
    const u = diffTextInput(S, S + long, false, { ...W, maxLength: 10 });
    expect(u.text).toBe(long);
    expect(u.reset).toBe(true);
  });
});

describe('caretResync (iOS space-bar cursor, selection changes)', () => {
  it('caret at the end: nothing to do', () => {
    const v = S + 'abc';
    expect(caretResync(v, v.length, v.length, false)).toEqual({
      arrows: 0,
      restoreCaret: false,
      reset: false,
    });
  });

  it('collapsed caret moved left: re-sync to the sentinel, send nothing', () => {
    const v = S + 'hello';
    expect(caretResync(v, v.length - 2, v.length - 2, false)).toEqual({
      arrows: 0,
      restoreCaret: true,
      reset: true,
    });
  });

  it('followCaret: n Left presses, counted in code points, never past the sentinel', () => {
    const v = S + 'hello';
    expect(caretResync(v, v.length - 2, v.length - 2, false, S, true).arrows).toBe(-2);
    const e = S + 'a😀b';
    expect(caretResync(e, 0, 0, false, S, true).arrows).toBe(-3);
  });

  it('a selection is collapsed back without sending', () => {
    const v = S + 'hello';
    expect(caretResync(v, 1, 4, false)).toEqual({ arrows: 0, restoreCaret: true, reset: false });
  });

  it('does nothing while composing', () => {
    const v = S + 'hello';
    expect(caretResync(v, 2, 2, true).restoreCaret).toBe(false);
  });
});

describe('diffTextInput keepContext (autocorrect)', () => {
  const keep = { keepContext: true } as const;

  it('keeps the sentence across spaces', () => {
    const u = diffTextInput(S + 'hi', S + 'hi ', false, keep);
    expect(u).toEqual({ backspaces: 0, text: ' ', baseline: S + 'hi ', reset: false });
  });

  it('double space becomes a full stop', () => {
    const { updates, remote } = session(
      [
        [S + 'hello', false],
        [S + 'hello ', false],
        [S + 'hello. ', false],
      ],
      keep,
    );
    expect(updates[2]).toMatchObject({ backspaces: 1, text: '. ', reset: false });
    expect(remote).toBe('hello. ');
  });

  it('corrects an earlier word', () => {
    const { remote } = session(
      [
        [S + 'i think teh', false],
        [S + 'I think the ', false],
      ],
      keep,
    );
    expect(remote).toBe('I think the ');
  });

  it('resets on a line break and on a damaged sentinel', () => {
    expect(diffTextInput(S + 'ls', S + 'ls\n', false, keep)).toMatchObject({
      baseline: S,
      reset: true,
    });
    expect(diffTextInput(S + 'ab', 'x', false, keep)).toMatchObject({ baseline: S, reset: true });
  });

  it('trims to the last words at a space once long', () => {
    const long = 'word '.repeat(13); // 65 code points
    const u = diffTextInput(S + long.slice(0, -1), S + long, false, keep);
    expect(u.reset).toBe(true);
    expect(u.text).toBe(' ');
    expect(u.baseline.startsWith(S)).toBe(true);
    const tail = u.baseline.slice(S.length);
    expect(tail.length).toBeLessThanOrEqual(24);
    expect(tail.length).toBeGreaterThan(0);
    expect(long.endsWith(tail)).toBe(true);
    expect(tail.startsWith('word')).toBe(true);
  });

  it('does not trim in the middle of a word until twice the limit', () => {
    const body = 'a'.repeat(70);
    expect(diffTextInput(S + body, S + body + 'a', false, keep).reset).toBe(false);
    const huge = 'a'.repeat(127);
    const u = diffTextInput(S + huge, S + huge + 'a', false, keep);
    expect(u).toMatchObject({ reset: true, baseline: S, text: 'a' });
  });

  it('works with commit on word: the corrected word is what gets sent', () => {
    const { updates, remote } = session(
      [
        [S + 'teh', false],
        [S + 'the ', false],
        [S + 'the. ', false],
      ],
      { ...keep, commit: 'word' },
    );
    expect(updates[0]?.text).toBe('');
    expect(remote).toBe('the. ');
  });

  it('commit on word still holds the current word after a long kept sentence', () => {
    const sentence = S + 'word '.repeat(14); // 70 code points already sent
    const opts = { ...keep, commit: 'word' } as const;
    const u = diffTextInput(sentence, sentence + 'w', false, opts);
    expect(u).toMatchObject({ text: '', backspaces: 0, baseline: sentence, reset: false });
    expect(diffTextInput(sentence, sentence + 'we ', false, opts).text).toBe('we ');
  });
});

describe('diffTextInput with the line-break sentinel (autocorrect field)', () => {
  const N = CONTEXT_SENTINEL;
  const opts = { keepContext: true, sentinel: N } as const;

  it('sends a correction of the first word', () => {
    const { remote } = session(
      [
        [N + 'teh', false],
        [N + 'the ', false],
      ],
      opts,
    );
    expect(remote).toBe('the ');
  });

  it('sends Enter and starts afresh', () => {
    const u = diffTextInput(N + 'hello', N + 'hello\n', false, opts);
    expect(u).toMatchObject({ backspaces: 0, text: '\n', reset: true, baseline: N });
  });

  it('sends Enter typed into the empty field', () => {
    const u = diffTextInput(N, N + '\n', false, opts);
    expect(u).toMatchObject({ backspaces: 0, text: '\n', reset: true, baseline: N });
  });

  it('Backspace in the empty field reaches the remote', () => {
    const u = diffTextInput(N, '', false, opts);
    expect(u).toMatchObject({ backspaces: 1, text: '', reset: true, baseline: N });
  });

  it('a field left over from the other sentinel is replaced without retyping', () => {
    const u = diffTextInput(S + 'ab', S + 'abc', false, opts);
    expect(u).toMatchObject({ backspaces: 0, text: 'c', reset: true, baseline: N });
  });

  it('the default sentinel still never types a zero-width space', () => {
    expect(diffTextInput('', S + 'a', false).text).toBe('a');
  });
});

describe('nonDestructive dictation buffer and DoubleSpacePunctuator', () => {
  const N = CONTEXT_SENTINEL;

  it('never resets textarea value on spaces during live dictation, preserving long sentences', () => {
    const opts: Partial<TextInputOptions> = { sentinel: N, nonDestructive: true };
    const sentence = 'this is a long dictated sentence across many spaces ';
    const u = diffTextInput(N, N + sentence, false, opts);
    expect(u).toEqual({
      backspaces: 0,
      text: sentence,
      baseline: N + sentence,
      reset: false,
    });
    // Retroactive dictation revision replaces an earlier word cleanly without resetting
    const revised = 'this is a long dictated phrase across many spaces ';
    const u2 = diffTextInput(u.baseline, N + revised, false, opts);
    expect(u2.reset).toBe(false);
    expect(u2.backspaces).toBeGreaterThan(0);
    expect(u2.text).toContain('phrase');
  });

  it('converts two quick spaces after a word character into Backspace + ". "', () => {
    const p = new DoubleSpacePunctuator();
    const u1 = p.transform(
      { backspaces: 0, text: 'hello', baseline: 'hello', reset: false },
      100,
      true,
    );
    expect(u1.text).toBe('hello');
    const u2 = p.transform(
      { backspaces: 0, text: ' ', baseline: 'hello ', reset: false },
      200,
      true,
    );
    expect(u2).toMatchObject({ backspaces: 0, text: ' ' });
    const u3 = p.transform(
      { backspaces: 0, text: ' ', baseline: 'hello  ', reset: false },
      200 + DOUBLE_SPACE_WINDOW_MS - 50,
      true,
    );
    // Keeps baseline & textarea synchronized with '. ' (not '  ')
    expect(u3).toMatchObject({ backspaces: 1, text: '. ', baseline: 'hello. ', reset: true });
  });

  it('does not punctuate after digits (e.g. numbers/IPs/tables)', () => {
    const p = new DoubleSpacePunctuator();
    p.transform({ backspaces: 0, text: '1', baseline: '1', reset: false }, 100, true);
    p.transform({ backspaces: 0, text: ' ', baseline: '1 ', reset: false }, 150, true);
    const numSpace = p.transform(
      { backspaces: 0, text: ' ', baseline: '1  ', reset: false },
      200,
      true,
    );
    expect(numSpace).toMatchObject({ backspaces: 0, text: ' ', baseline: '1  ', reset: false });
  });

  it('does not punctuate after slow spaces, punctuation, or when disabled (terminals/passwords)', () => {
    const p = new DoubleSpacePunctuator();
    p.transform({ backspaces: 0, text: 'hello', baseline: 'hello', reset: false }, 100, true);
    p.transform({ backspaces: 0, text: ' ', baseline: 'hello ', reset: false }, 200, true);
    // Too slow (> DOUBLE_SPACE_WINDOW_MS)
    const slow = p.transform(
      { backspaces: 0, text: ' ', baseline: 'hello  ', reset: false },
      200 + DOUBLE_SPACE_WINDOW_MS + 50,
      true,
    );
    expect(slow).toMatchObject({ backspaces: 0, text: ' ' });

    // Disabled (e.g., terminal / password mode)
    p.reset();
    p.transform({ backspaces: 0, text: 'ls', baseline: 'ls', reset: false }, 100, false);
    p.transform({ backspaces: 0, text: ' ', baseline: 'ls ', reset: false }, 150, false);
    const disabled = p.transform(
      { backspaces: 0, text: ' ', baseline: 'ls  ', reset: false },
      200,
      false,
    );
    expect(disabled).toMatchObject({ backspaces: 0, text: ' ' });
  });
});
