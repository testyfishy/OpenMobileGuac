import { describe, expect, it } from 'vitest';
import { cleanDictationText, parseWordRemappings } from './HexTextCleaner.ts';

describe('parseWordRemappings', () => {
  it('parses =>, ->, and = rules, ignores blanks and # comments, and supports \\n / \\t escapes', () => {
    const raw = [
      '# Custom engineering vocabulary',
      '',
      '  clawed => Claude  ',
      'anti-gravity -> Antigravity',
      'open mobile guac = OpenMobileGuac',
      'new line => \\n',
      'tab stop => \\t',
      'literal slash => \\\\n',
      'dropword =>',
      '   # indented comment',
      'invalid line without separator',
      '=> missing match',
    ].join('\n');

    expect(parseWordRemappings(raw)).toEqual([
      { match: 'clawed', replacement: 'Claude' },
      { match: 'anti-gravity', replacement: 'Antigravity' },
      { match: 'open mobile guac', replacement: 'OpenMobileGuac' },
      { match: 'new line', replacement: '\n' },
      { match: 'tab stop', replacement: '\t' },
      { match: 'literal slash', replacement: '\\n' },
      { match: 'dropword', replacement: '' },
    ]);
  });

  it('returns an empty array for empty or comment-only input', () => {
    expect(parseWordRemappings('')).toEqual([]);
    expect(parseWordRemappings('\n  \n# only comments\n')).toEqual([]);
  });
});

describe('cleanDictationText', () => {
  it('fast-paths empty input and no-op options without mutating text', () => {
    expect(cleanDictationText('', { removeFillers: true, remappings: [] })).toBe('');
    expect(
      cleanDictationText(' um,   hello  world ', { removeFillers: false, remappings: [] }),
    ).toBe(' um,   hello  world ');
  });

  it('preserves leading space and leading newline injected by ClauseCommitter', () => {
    expect(cleanDictationText(' Next sentence.', { removeFillers: true, remappings: [] })).toBe(
      ' Next sentence.',
    );

    expect(cleanDictationText(' um, next sentence.', { removeFillers: true, remappings: [] })).toBe(
      ' next sentence.',
    );

    expect(
      cleanDictationText('\nUh, second paragraph.', { removeFillers: true, remappings: [] }),
    ).toBe('\nsecond paragraph.');
  });

  it('strips whole-word fillers and runs Hex 6-rule punctuation/whitespace cleanup', () => {
    expect(
      cleanDictationText('I, uh, think, um, this is, er, hm, great.', {
        removeFillers: true,
        remappings: [],
      }),
    ).toBe('I, think, this is, great.');

    // Repeated elongated fillers and stray punctuation cleanup.
    expect(
      cleanDictationText('Uhhh,   well  ummm...  let us go , please .', {
        removeFillers: true,
        remappings: [],
      }),
    ).toBe('well... let us go, please.');

    // Comma before period left by filler removal collapses cleanly.
    expect(cleanDictationText('Sounds good, um.', { removeFillers: true, remappings: [] })).toBe(
      'Sounds good.',
    );

    // Does NOT strip substrings inside real words or hyphenated compounds like "uh-oh".
    expect(
      cleanDictationText('Umbrella on earth, uh-oh, here is humus.', {
        removeFillers: true,
        remappings: [],
      }),
    ).toBe('Umbrella on earth, uh-oh, here is humus.');
  });

  it('preserves ellipses (...) while deduping stray double periods (..) and cleaning newline spaces', () => {
    expect(
      cleanDictationText('Wait... really?  Yes..  done.', {
        removeFillers: true,
        remappings: [],
      }),
    ).toBe('Wait... really? Yes. done.');

    expect(
      cleanDictationText('Wait... um... really?', {
        removeFillers: true,
        remappings: [],
      }),
    ).toBe('Wait... really?');

    expect(
      cleanDictationText('First line  \n  Um, second line.  ', {
        removeFillers: true,
        remappings: [],
      }),
    ).toBe('First line\nsecond line.');
  });

  it('returns empty string when the entire clause was only filler tokens', () => {
    expect(cleanDictationText('um', { removeFillers: true, remappings: [] })).toBe('');
    expect(cleanDictationText(' um', { removeFillers: true, remappings: [] })).toBe('');
    expect(cleanDictationText('Uh, um.', { removeFillers: true, remappings: [] })).toBe('');
    expect(cleanDictationText('\nHmm...', { removeFillers: true, remappings: [] })).toBe('');
  });

  it('preserves attaching leading punctuation when no filler was removed', () => {
    expect(cleanDictationText(', world!', { removeFillers: true, remappings: [] })).toBe(
      ', world!',
    );
  });

  it('applies custom word remappings case-insensitively with safe token boundaries', () => {
    const remappings = parseWordRemappings(
      [
        'clawed => Claude',
        'anti-gravity => Antigravity',
        'g rack -> gRPC',
        'price = $100',
        'new para => \\n\\n',
      ].join('\n'),
    );

    expect(
      cleanDictationText(' Ask CLAWED about anti-gravity and g rack for price.', {
        removeFillers: true,
        remappings,
      }),
    ).toBe(' Ask Claude about Antigravity and gRPC for $100.');

    // Partial word match must NOT be replaced ("clawedness" stays untouched).
    expect(
      cleanDictationText('unclawed clawedness clawed', {
        removeFillers: false,
        remappings,
      }),
    ).toBe('unclawed clawedness Claude');

    // Replacement with newline escape drops stray horizontal space before newline.
    expect(
      cleanDictationText(' new para', {
        removeFillers: false,
        remappings,
      }),
    ).toBe('\n\n');
  });

  it('handles remapping after filler removal so multi-word phrases interrupted by fillers still match', () => {
    const remappings = parseWordRemappings('open mobile guac => OpenMobileGuac');
    expect(
      cleanDictationText('Welcome to open um mobile guac!', {
        removeFillers: true,
        remappings,
      }),
    ).toBe('Welcome to OpenMobileGuac!');
  });
});
