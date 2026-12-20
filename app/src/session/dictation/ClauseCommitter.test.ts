import { describe, expect, it } from 'vitest';
import { ClauseCommitter } from './ClauseCommitter.ts';

describe('ClauseCommitter', () => {
  it('commits confirmed clauses immediately on punctuation across a multi-paragraph stream with zero duplicates', () => {
    const c = new ClauseCommitter({ mode: 'clause' });
    const delivered: string[] = [];

    const push = (confirmed: string, volatile: string, nowMs: number) => {
      const fullText = [confirmed, volatile].filter(Boolean).join(' ');
      const delta = c.update({ confirmed, volatile, fullText }, nowMs);
      if (delta !== null) delivered.push(delta);
    };

    push('', 'We need to ship', 100);
    expect(delivered).toEqual([]);

    // Short comma clause (< 10 words) stays held in Orange (`pendingStable`) so local ASR can
    // refine full sentence context before pushing to the host.
    push('We need to ship the update,', 'and then verify', 200);
    expect(delivered).toEqual([]);
    expect(c.getSnapshot().pendingStable).toBe('We need to ship the update,');
    expect(c.getSnapshot().pendingVolatile).toBe('and then verify');

    // Full sentence boundary (`.`) commits the complete refined sentence in Green.
    push('We need to ship the update, and then verify the metrics.', 'After that', 500);
    expect(delivered).toEqual(['We need to ship the update, and then verify the metrics.']);

    // Paragraph break (newline) followed by second paragraph.
    push(
      'We need to ship the update, and then verify the metrics.\n',
      'Second paragraph starts here',
      900,
    );
    expect(delivered).toEqual(['We need to ship the update, and then verify the metrics.']);

    // Confirmed second paragraph sentence preserves the paragraph newline without adding a stray space.
    const d2 = c.update(
      {
        confirmed:
          'We need to ship the update, and then verify the metrics.\nSecond paragraph starts here.',
        volatile: 'Final words',
        fullText:
          'We need to ship the update, and then verify the metrics.\nSecond paragraph starts here. Final words',
      },
      1200,
    );
    expect(d2).toBe('\nSecond paragraph starts here.');
    if (d2) delivered.push(d2);

    // Flush trailing words on stop.
    const tail = c.flushAll();
    expect(tail).toBe(' Final words');
    if (tail) delivered.push(tail);

    expect(delivered.join('')).toBe(
      'We need to ship the update, and then verify the metrics.\nSecond paragraph starts here. Final words',
    );
    expect(c.getSnapshot().clauseCount).toBe(3);
    // Repeated flushAll returns null (zero duplicates).
    expect(c.flushAll()).toBeNull();
  });

  it('accumulates short commas in Orange and splits long >=10-word comma clauses cleanly (v3.1.0)', () => {
    const c = new ClauseCommitter({ mode: 'clause' });

    // Short 4-word comma clause in Apple-style volatile text stays held as Orange (`pendingStable`)
    // + Gray (`pendingVolatile`) so the recognizer can clean up the full sentence.
    expect(
      c.update(
        {
          confirmed: '',
          volatile: 'In the end, that looks great',
          fullText: 'In the end, that looks great',
        },
        100,
      ),
    ).toBeNull();
    const mid = c.getSnapshot();
    expect(mid.committedText).toBe('');
    expect(mid.pendingStable).toBe('In the end,');
    expect(mid.pendingVolatile).toBe('that looks great');

    // Once >= 10 words accumulate before a confirmed comma, it commits cleanly so long run-ons stream.
    const longClause =
      'In the end we want local transcription to accumulate enough context before pushing,';
    const delta = c.update(
      {
        confirmed: longClause,
        volatile: 'so it stays clean',
        fullText: `${longClause} so it stays clean`,
      },
      500,
    );
    expect(delta).toBe(longClause);
    expect(c.getSnapshot().committedText).toBe(longClause);
    expect(c.getSnapshot().pendingVolatile).toBe('so it stays clean');
  });

  it('commits volatile sentence boundaries only after stableHoldMs with a trailing word', () => {
    const c = new ClauseCommitter({ mode: 'clause', stableHoldMs: 750, silenceCommitMs: 1550 });

    // Sentence punctuation at end of volatile with NO trailing word does not start volatile candidate.
    expect(
      c.update(
        {
          confirmed: '',
          volatile: "Let's deploy the update.",
          fullText: "Let's deploy the update.",
        },
        1000,
      ),
    ).toBeNull();
    expect(c.tick(1800)).toBeNull();

    // Trailing word arrives -> arms stability window at t=1900.
    expect(
      c.update(
        {
          confirmed: '',
          volatile: "Let's deploy the update. Now",
          fullText: "Let's deploy the update. Now",
        },
        1900,
      ),
    ).toBeNull();

    // Before 750ms -> still held in Orange (pendingStable) + Gray (pendingVolatile).
    expect(c.tick(2600)).toBeNull();
    expect(c.getSnapshot().pendingStable).toBe("Let's deploy the update.");
    expect(c.getSnapshot().pendingVolatile).toBe('Now');

    // At >= 750ms -> commits the refined sentence in Green while keeping "Now" pending!
    expect(c.tick(2650)).toBe("Let's deploy the update.");

    const snap = c.getSnapshot();
    expect(snap.committedText).toBe("Let's deploy the update.");
    expect(snap.pendingVolatile).toBe('Now');
    expect(snap.clauseCount).toBe(1);
  });

  it('commits on natural silence pause via tick() when >= 2 words or punctuated', () => {
    const c = new ClauseCommitter({ mode: 'clause', stableHoldMs: 450, silenceCommitMs: 950 });

    // Single unpunctuated volatile word does NOT silence-commit alone.
    expect(c.update({ confirmed: '', volatile: 'Hello', fullText: 'Hello' }, 1000)).toBeNull();
    expect(c.tick(2500)).toBeNull();

    // Two volatile words DO commit after 950ms silence.
    expect(
      c.update({ confirmed: '', volatile: 'Hello world', fullText: 'Hello world' }, 3000),
    ).toBeNull();
    expect(c.tick(3949)).toBeNull();
    expect(c.tick(3950)).toBe('Hello world');

    // Subsequent tick with no new speech returns null.
    expect(c.tick(6000)).toBeNull();

    // Single word WITH punctuation DOES commit after silence.
    expect(
      c.update(
        { confirmed: '', volatile: 'Hello world Done.', fullText: 'Hello world Done.' },
        7000,
      ),
    ).toBeNull();
    expect(c.tick(7950)).toBe(' Done.');
  });

  it('aligns fuzzy word prefixes when recognizer retroactively changes capitalization, punctuation, or contractions', () => {
    const c = new ClauseCommitter({ mode: 'clause', silenceCommitMs: 950 });

    // Commit lowercase unpunctuated clause via silence.
    c.update(
      {
        confirmed: '',
        volatile: 'hello world i do not mind',
        fullText: 'hello world i do not mind',
      },
      100,
    );
    expect(c.tick(1100)).toBe('hello world i do not mind');

    // Recognizer retroactively capitalizes, adds comma/period, and contracts "do not" -> "don't".
    const delta = c.update(
      {
        confirmed: "Hello, world. I don't mind. Next sentence.",
        volatile: 'keep going',
        fullText: "Hello, world. I don't mind. Next sentence. keep going",
      },
      1500,
    );

    expect(delta).toBe(' Next sentence.');
    expect(c.getSnapshot().committedText).toBe('hello world i do not mind Next sentence.');
    expect(c.getSnapshot().pendingVolatile).toBe('keep going');
  });

  it('never splits inside decimals, numbers, timestamps, or common abbreviations', () => {
    const c = new ClauseCommitter({ mode: 'clause' });

    expect(
      c.update(
        {
          confirmed: 'Pi is 3.14 and costs 1,000 at 12:30 with Dr. Smith e.g. today',
          volatile: '',
          fullText: 'Pi is 3.14 and costs 1,000 at 12:30 with Dr. Smith e.g. today',
        },
        100,
      ),
    ).toBeNull();

    // Sentence period AFTER a decimal number DOES split cleanly.
    const delta = c.update(
      {
        confirmed: 'Pi is approximately 3.14.',
        volatile: 'Next',
        fullText: 'Pi is approximately 3.14. Next',
      },
      200,
    );
    expect(delta).toBe('Pi is approximately 3.14.');
  });

  it('holds full paragraph in on-stop mode until flushAll() is called', () => {
    const c = new ClauseCommitter({ mode: 'stop' });

    expect(
      c.update(
        {
          confirmed: 'First sentence. Second sentence,',
          volatile: 'still talking',
          fullText: 'First sentence. Second sentence, still talking',
        },
        100,
      ),
    ).toBeNull();
    expect(c.tick(5000)).toBeNull();

    const snap = c.getSnapshot();
    expect(snap.committedText).toBe('');
    expect(snap.pendingStable).toBe('First sentence. Second sentence,');
    expect(snap.pendingVolatile).toBe('still talking');
    expect(snap.clauseCount).toBe(0);

    expect(c.flushAll('First sentence. Second sentence, all done.')).toBe(
      'First sentence. Second sentence, all done.',
    );
    expect(c.getSnapshot().committedText).toBe('First sentence. Second sentence, all done.');
    expect(c.flushAll('First sentence. Second sentence, all done.')).toBeNull();
  });

  it('normalizes spacing cleanly for attaching punctuation and newlines', () => {
    const c = new ClauseCommitter({ mode: 'clause' });

    // First chunk ends with newline -> next chunk should NOT get an extra leading space.
    expect(
      c.update(
        { confirmed: 'Line one\n', volatile: 'Line two', fullText: 'Line one\nLine two' },
        100,
      ),
    ).toBe('Line one\n');

    expect(
      c.update(
        { confirmed: 'Line one\nLine two.', volatile: '', fullText: 'Line one\nLine two.' },
        200,
      ),
    ).toBe('Line two.');

    // Reset and verify attaching leading punctuation never gets an extra space.
    c.reset();
    c.update({ confirmed: 'Hello', volatile: '', fullText: 'Hello' }, 100);
    expect(c.tick(1700)).toBe('Hello');
    expect(c.flushAll('Hello , world!')).toBe(', world!');
    expect(c.getSnapshot().committedText).toBe('Hello, world!');
  });

  it('recovers immediately when Apple SFSpeechRecognizer resets its buffer after a pause (v3.0.1)', () => {
    const c = new ClauseCommitter({ mode: 'clause', silenceCommitMs: 950 });

    // Clause 1 spoken and committed after a pause (6 committed words).
    c.update(
      {
        confirmed: '',
        volatile: 'So the first clause went in',
        fullText: 'So the first clause went in',
      },
      100,
    );
    expect(c.tick(1150)).toBe('So the first clause went in');
    expect(c.getSnapshot().committedText).toBe('So the first clause went in');

    // User pauses, then speaks a shorter second sentence. Apple resets `formattedString`
    // directly to the new sentence with zero overlap against the 6 previously committed words.
    expect(
      c.update(
        {
          confirmed: '',
          volatile: 'Now testing again',
          fullText: 'Now testing again',
        },
        3000,
      ),
    ).toBeNull();

    // Must appear immediately as live volatile text (NEVER swallowed!).
    expect(c.getSnapshot().pendingVolatile).toBe('Now testing again');
    expect(c.getSnapshot().committedText).toBe('So the first clause went in');

    // Commits cleanly after the next pause and appends with a space.
    expect(c.tick(4050)).toBe(' Now testing again');
    expect(c.getSnapshot().committedText).toBe('So the first clause went in Now testing again');
  });

  it('aligns 1-word deletions and insertions cleanly ("Uh okay" -> "Okay, sure") without duplicating words (P1-4)', () => {
    const c = new ClauseCommitter({ mode: 'clause', silenceCommitMs: 950 });

    // Commit "Uh okay" via silence pause.
    c.update({ confirmed: '', volatile: 'Uh okay', fullText: 'Uh okay' }, 100);
    expect(c.tick(1100)).toBe('Uh okay');

    // Recognizer retroactively drops "Uh" and adds ", sure." — must NOT treat as a reset or duplicate "Okay"!
    const delta = c.update(
      {
        confirmed: 'Okay, sure.',
        volatile: 'Next thought',
        fullText: 'Okay, sure. Next thought',
      },
      1500,
    );
    expect(delta).toBe(' sure.');
    expect(c.getSnapshot().committedText).toBe('Uh okay sure.');
    expect(c.getSnapshot().pendingVolatile).toBe('Next thought');

    // Also verify 1-word insertion ("Okay sure" -> "Well okay sure thing.").
    c.reset();
    c.update({ confirmed: '', volatile: 'Okay sure', fullText: 'Okay sure' }, 100);
    expect(c.tick(1100)).toBe('Okay sure');
    const deltaIns = c.update(
      {
        confirmed: 'Well okay sure thing.',
        volatile: '',
        fullText: 'Well okay sure thing.',
      },
      1500,
    );
    expect(deltaIns).toBe(' thing.');
  });

  it('never permanently wipes committedWords on a single transient partial flicker (P1-4)', () => {
    const c = new ClauseCommitter({ mode: 'clause', silenceCommitMs: 950 });

    // Commit paragraph 1.
    expect(
      c.update(
        {
          confirmed: 'First paragraph is already committed.',
          volatile: '',
          fullText: 'First paragraph is already committed.',
        },
        100,
      ),
    ).toBe('First paragraph is already committed.');

    // Single transient low-overlap non-final partial flicker (must NOT commit or wipe history!).
    expect(
      c.update(
        {
          confirmed: 'Transient glitch.',
          volatile: '',
          fullText: 'Transient glitch.',
        },
        200,
      ),
    ).toBeNull();

    // Very next partial snaps back to the full cumulative buffer -> zero duplicated paragraphs!
    const delta = c.update(
      {
        confirmed: 'First paragraph is already committed. Second sentence arrives.',
        volatile: 'still talking',
        fullText: 'First paragraph is already committed. Second sentence arrives. still talking',
      },
      300,
    );
    expect(delta).toBe(' Second sentence arrives.');
    expect(c.getSnapshot().committedText).toBe(
      'First paragraph is already committed. Second sentence arrives.',
    );
    expect(c.getSnapshot().pendingVolatile).toBe('still talking');

    // Two consecutive consistent low-overlap partials (same opening word) DO lock in a genuine reset.
    expect(
      c.update(
        {
          confirmed: 'Fresh utterance starts here.',
          volatile: '',
          fullText: 'Fresh utterance starts here.',
        },
        1000,
      ),
    ).toBeNull();
    expect(
      c.update(
        {
          confirmed: 'Fresh utterance starts here.',
          volatile: 'continuing',
          fullText: 'Fresh utterance starts here. continuing',
        },
        1100,
      ),
    ).toBe(' Fresh utterance starts here.');
  });

  it('switches segments cleanly on explicit segmentId rollover without guessing', () => {
    const c = new ClauseCommitter({ mode: 'clause' });

    expect(
      c.update(
        {
          segmentId: 1,
          confirmed: 'Segment one complete.',
          volatile: '',
          fullText: 'Segment one complete.',
        },
        100,
      ),
    ).toBe('Segment one complete.');

    // Segment 2 starts a fresh buffer -> commits immediately on first confirmed sentence!
    expect(
      c.update(
        {
          segmentId: 2,
          confirmed: 'Segment two begins immediately.',
          volatile: 'more words',
          fullText: 'Segment two begins immediately. more words',
        },
        500,
      ),
    ).toBe(' Segment two begins immediately.');
    expect(c.getSnapshot().pendingVolatile).toBe('more words');

    // If segmentId bumps while confirmed still starts with committedWords, do NOT duplicate!
    expect(
      c.update(
        {
          segmentId: 3,
          confirmed: 'Segment two begins immediately. Still cumulative.',
          volatile: '',
          fullText: 'Segment two begins immediately. Still cumulative.',
        },
        900,
      ),
    ).toBe(' Still cumulative.');
  });

  it('caps display committedText cleanly at a word boundary past 2,000 chars (P2-1)', () => {
    const c = new ClauseCommitter({ mode: 'clause' });
    const sentence = 'Streaming dictation sentence keeps long transcripts fast and smooth.';
    let cumulative = '';

    for (let i = 1; i <= 45; i++) {
      const nextSentence = `Clause${i} ${sentence}`;
      cumulative = cumulative.length === 0 ? nextSentence : `${cumulative} ${nextSentence}`;
      const delta = c.update(
        {
          segmentId: i,
          confirmed: nextSentence,
          volatile: '',
          fullText: nextSentence,
        },
        i * 100,
      );
      expect(delta).toBe(i === 1 ? nextSentence : ` ${nextSentence}`);
    }

    const snap = c.getSnapshot();
    expect(cumulative.length).toBeGreaterThan(3000);
    expect(snap.committedText.length).toBeLessThanOrEqual(2000);
    expect(snap.committedText.length).toBeGreaterThan(1800);
    // Must end with the latest clause and start cleanly on a full word boundary (not mid-word).
    expect(snap.committedText.endsWith(`Clause45 ${sentence}`)).toBe(true);
    expect(snap.committedText.startsWith(' ')).toBe(false);
    expect(/^(?:Clause\d+|[A-Za-z]+)/.test(snap.committedText)).toBe(true);
  });

  it('never re-pastes cumulative Parakeet paragraphs when an earlier word is refined across a segmentId slide (v3.2.1)', () => {
    const c = new ClauseCommitter({ mode: 'clause' });

    const firstPass =
      'Do you need to clean up the settings pane on this application? Also when I just started the diction button right now it had a pause.';
    const d1 = c.update(
      {
        segmentId: 1,
        confirmed: firstPass,
        volatile: '',
        fullText: firstPass,
      },
      100,
    );
    expect(d1).toBe(firstPass);

    // At the 12-second rolling slide, Parakeet refines "diction" -> "dictation", bumps segmentId,
    // and appends the next sentence cumulatively. Must emit ONLY the new sentence (ZERO re-paste!).
    const secondPass =
      'Do you need to clean up the settings pane on this application? Also when I just started the dictation button right now it had a pause. I just do not know if there is a bug.';
    const d2 = c.update(
      {
        segmentId: 2,
        confirmed: secondPass,
        volatile: '',
        fullText: secondPass,
        isFinal: true,
      },
      12000,
    );
    expect(d2).toBe(' I just do not know if there is a bug.');
  });
});
