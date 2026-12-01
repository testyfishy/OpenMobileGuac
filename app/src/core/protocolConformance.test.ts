import { describe, expect, it } from 'vitest';
import parserSuiteJson from '../../../protocol-conformance/vectors/parser.json';
import coalescerSuiteJson from '../../../protocol-conformance/vectors/input_coalescer.json';
import governorSuiteJson from '../../../protocol-conformance/vectors/sync_governor.json';
import cursorSuiteJson from '../../../protocol-conformance/vectors/cursor_classifier.json';
import damageSuiteJson from '../../../protocol-conformance/vectors/damage_tracker.json';
import echoSuiteJson from '../../../protocol-conformance/vectors/predictive_echo.json';
import desktopBurstRaw from '../../../protocol-conformance/traces/desktop_burst.guac?raw';
import {
  FastGuacParser,
  GuacParseError,
  fastToInstruction,
  type GuacParseErrorCode,
} from './transport/FastGuacParser.ts';
import { InputCoalescer, type CoalescedInstruction } from '../session/pointer/InputCoalescer.ts';
import { SyncGovernor } from '../session/network/SyncGovernor.ts';
import {
  classifyAlphaGrid,
  classifyRgbaBitmap,
  magneticGain,
  type CursorClass,
} from '../session/precision/CursorClassifier.ts';
import { DamageTracker, type DamageRect } from '../session/precision/DamageTracker.ts';
import { PredictiveEcho } from '../session/keys/PredictiveEcho.ts';

function base64ToBytes(b64: string): Uint8Array<ArrayBuffer> {
  const bin = atob(b64);
  const out = new Uint8Array(new ArrayBuffer(bin.length));
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

async function sha256Hex(bytes: Uint8Array<ArrayBuffer>): Promise<string> {
  const digest = await crypto.subtle.digest('SHA-256', bytes);
  return Array.from(new Uint8Array(digest), (b) => b.toString(16).padStart(2, '0')).join('');
}

function hexToBytes(hex: string): Uint8Array {
  const clean = hex.replace(/\s+/g, '');
  const out = new Uint8Array(clean.length / 2);
  for (let i = 0; i < out.length; i++) {
    out[i] = Number.parseInt(clean.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

function utf16HexToString(hex: string): string {
  const units = hex.trim().split(/\s+/).filter(Boolean);
  let out = '';
  for (const u of units) out += String.fromCharCode(Number.parseInt(u, 16));
  return out;
}

interface ParserVector {
  id: string;
  chunks: string[];
  chunksHex?: string[];
  chunksUtf16Hex?: string[];
  expectError: boolean;
  errorCode?: GuacParseErrorCode;
  expected: { opcode: string; args: string[] }[];
  expectedNested?: Record<string, { opcode: string; args: string[] }[]>;
  payloadRawSha256?: string;
}

interface InputCoalescerVector {
  id: string;
  events: (
    | { type: 'mouse'; x: number; y: number; buttonMask: number }
    | { type: 'key'; keysym: number; pressed: boolean }
    | { type: 'tick' }
    | { type: 'reset' }
  )[];
  expected: CoalescedInstruction[];
}

interface SyncGovernorStep {
  input:
    | { op: 'rttSample'; rttMs: number }
    | { op: 'inboundActivity'; nowMs: number }
    | { op: 'syncPresented'; timestamp: number; nowMs: number }
    | { op: 'setGestureActive'; active: boolean; nowMs: number }
    | { op: 'poll'; nowMs: number };
  expected: Record<string, unknown>;
}

interface SyncGovernorVector {
  id: string;
  steps: SyncGovernorStep[];
}

interface CursorClassifierVector {
  id: string;
  width: number;
  height: number;
  hotspotX: number;
  hotspotY: number;
  alphaGrid: string[];
  moveDeltaPx: number;
  expected: {
    cursorClass: CursorClass;
    minConfidence: number;
    referenceConfidence: number;
    magneticGain: number;
  };
}

interface DamageTrackerVector {
  id: string;
  events: (
    | { op: 'keyInput'; timeMs: number }
    | { op: 'userPan'; timeMs: number }
    | { op: 'frameDamage'; timeMs: number; rects: DamageRect[] }
  )[];
  expectedDamageResults: {
    timeMs: number;
    expected: {
      shouldFollow: boolean;
      targetX: number | null;
      targetY: number | null;
      reason: string;
    };
  }[];
}

interface PredictiveEchoVector {
  id: string;
  config?: { activationRttMs?: number; retireTimeoutMs?: number; maxBufferLength?: number };
  steps: {
    input:
      | { op: 'setRtt'; rttMs: number }
      | { op: 'setPasswordMode'; enabled: boolean }
      | { op: 'key'; timeMs: number; key: string; ctrl?: boolean; alt?: boolean; meta?: boolean }
      | { op: 'click'; timeMs: number }
      | { op: 'sync'; timeMs: number; hasLocalizedDamage: boolean }
      | { op: 'tick'; timeMs: number };
    expectedText: string;
    expectedSuppressed: boolean;
  }[];
}

const parserSuite = parserSuiteJson as unknown as { vectors: ParserVector[] };
const coalescerSuite = coalescerSuiteJson as unknown as { vectors: InputCoalescerVector[] };
const governorSuite = governorSuiteJson as unknown as {
  epsilon: number;
  vectors: SyncGovernorVector[];
};
const cursorSuite = cursorSuiteJson as unknown as { vectors: CursorClassifierVector[] };
const damageSuite = damageSuiteJson as unknown as { vectors: DamageTrackerVector[] };
const echoSuite = echoSuiteJson as unknown as { vectors: PredictiveEchoVector[] };

describe('Cross-client protocol conformance corpus (94 vectors + desktop_burst.guac)', () => {
  it('loads all 94 vectors across all 6 suites', () => {
    const total =
      parserSuite.vectors.length +
      coalescerSuite.vectors.length +
      governorSuite.vectors.length +
      cursorSuite.vectors.length +
      damageSuite.vectors.length +
      echoSuite.vectors.length;
    expect(total).toBe(94);
    expect(parserSuite.vectors).toHaveLength(28);
    expect(coalescerSuite.vectors).toHaveLength(14);
    expect(governorSuite.vectors).toHaveLength(12);
    expect(cursorSuite.vectors).toHaveLength(14);
    expect(damageSuite.vectors).toHaveLength(12);
    expect(echoSuite.vectors).toHaveLength(14);
  });

  describe('GuacParser (28 vectors)', () => {
    for (const v of parserSuite.vectors) {
      it(v.id, async () => {
        const runStringChunks = (chunks: readonly string[]) => {
          const parser = new FastGuacParser({ throwOnError: true });
          const got: { opcode: string; args: string[] }[] = [];
          let caught: unknown = null;
          parser.oninstruction = (opcode, args) => got.push({ opcode, args });
          try {
            for (const c of chunks) parser.receive(c);
          } catch (err) {
            caught = err;
          }
          expect(got).toEqual(v.expected);
          if (v.expectError) {
            expect(caught).toBeInstanceOf(GuacParseError);
            expect((caught as GuacParseError).code).toBe(v.errorCode);
            expect(parser.hasError).toBe(true);
            // Subsequent input must be ignored until reset().
            const beforeCount = got.length;
            parser.receive('3.nop;');
            expect(got.length).toBe(beforeCount);
          } else {
            expect(caught).toBeNull();
            expect(parser.hasError).toBe(false);
          }
          return got;
        };

        const parsed = runStringChunks(v.chunks);

        if (v.chunksUtf16Hex) {
          runStringChunks(v.chunksUtf16Hex.map(utf16HexToString));
        }

        if (v.chunksHex) {
          const parser = new FastGuacParser({ throwOnError: true });
          const got: { opcode: string; args: string[] }[] = [];
          parser.oninstruction = (opcode, args) => got.push({ opcode, args });
          for (let i = 0; i < v.chunksHex.length; i++) {
            parser.receiveBytes(hexToBytes(v.chunksHex[i] ?? ''), i === v.chunksHex.length - 1);
          }
          expect(got).toEqual(v.expected);
        }

        if (v.expectedNested) {
          const nestedParsers = new Map<string, FastGuacParser>();
          const nestedResults: Record<string, { opcode: string; args: string[] }[]> = {};
          for (const inst of parsed) {
            if (inst.opcode !== 'nest') continue;
            const streamId = inst.args[0] ?? '0';
            const fragment = inst.args[1] ?? '';
            let np = nestedParsers.get(streamId);
            if (!np) {
              np = new FastGuacParser();
              const bucket: { opcode: string; args: string[] }[] = [];
              nestedResults[streamId] = bucket;
              np.oninstruction = (opcode, args) => bucket.push({ opcode, args });
              nestedParsers.set(streamId, np);
            }
            np.receive(fragment);
          }
          expect(nestedResults).toEqual(v.expectedNested);
        }

        if (v.payloadRawSha256) {
          const b64 = parsed[0]?.args[1] ?? '';
          const raw = base64ToBytes(b64);
          const sha = await sha256Hex(raw);
          expect(sha).toBe(v.payloadRawSha256);
        }

        if (!v.expectError) {
          // Verify fastToInstruction round-trip preserves exact instruction output.
          const reEncoded = parsed.map((i) => fastToInstruction([i.opcode, ...i.args])).join('');
          const roundTrip = runStringChunks([reEncoded]);
          expect(roundTrip).toEqual(v.expected);
        }
      });
    }
  });

  describe('InputCoalescer (14 vectors)', () => {
    for (const v of coalescerSuite.vectors) {
      it(v.id, () => {
        const c = new InputCoalescer();
        const emitted: CoalescedInstruction[] = [];
        for (const ev of v.events) {
          switch (ev.type) {
            case 'mouse':
              emitted.push(...c.enqueueMouse(ev.x, ev.y, ev.buttonMask));
              break;
            case 'key':
              emitted.push(...c.enqueueKey(ev.keysym, ev.pressed));
              break;
            case 'tick':
              emitted.push(...c.flushTick());
              break;
            case 'reset':
              c.reset();
              break;
          }
        }
        expect(emitted).toEqual(v.expected);
      });
    }
  });

  describe('SyncGovernor & LinkQualityEstimator (12 vectors)', () => {
    const eps = governorSuite.epsilon;
    for (const v of governorSuite.vectors) {
      it(v.id, () => {
        const gov = new SyncGovernor();
        for (const step of v.steps) {
          const inp = step.input;
          const exp = step.expected;
          switch (inp.op) {
            case 'rttSample': {
              const r = gov.onRttSample(inp.rttMs);
              expect(Math.abs(r.srttMs - (exp['srttMs'] as number))).toBeLessThanOrEqual(eps);
              expect(Math.abs(r.jitterMs - (exp['jitterMs'] as number))).toBeLessThanOrEqual(eps);
              expect(r.health).toBe(exp['health']);
              break;
            }
            case 'inboundActivity': {
              const r = gov.onInboundActivity(inp.nowMs);
              expect(r.liveness).toBe(exp['liveness']);
              break;
            }
            case 'syncPresented': {
              const r = gov.onSyncPresented(inp.timestamp, inp.nowMs);
              expect(r).toEqual(exp);
              break;
            }
            case 'setGestureActive': {
              const r = gov.setGestureActive(inp.active, inp.nowMs);
              expect(r).toEqual(exp);
              break;
            }
            case 'poll': {
              const r = gov.poll(inp.nowMs);
              expect(r).toEqual(exp);
              break;
            }
          }
        }
      });
    }
  });

  describe('CursorClassifier (14 vectors)', () => {
    for (const v of cursorSuite.vectors) {
      it(v.id, () => {
        const fromGrid = classifyAlphaGrid(v.alphaGrid, v.width, v.height, v.hotspotX, v.hotspotY);
        expect(fromGrid.cursorClass).toBe(v.expected.cursorClass);
        expect(fromGrid.confidence).toBeGreaterThanOrEqual(v.expected.minConfidence);
        expect(Math.abs(fromGrid.confidence - v.expected.referenceConfidence)).toBeLessThan(0.02);
        expect(magneticGain(fromGrid.cursorClass, v.moveDeltaPx)).toBe(v.expected.magneticGain);

        // Also validate RGBA bitmap path produces identical results.
        const rgba = new Uint8ClampedArray(v.width * v.height * 4);
        for (let y = 0; y < v.height; y++) {
          const row = v.alphaGrid[y] ?? '';
          for (let x = 0; x < v.width; x++) {
            const idx = (y * v.width + x) * 4;
            rgba[idx + 3] = row.charCodeAt(x) === 0x23 ? 255 : 0;
          }
        }
        const fromRgba = classifyRgbaBitmap(rgba, v.width, v.height, v.hotspotX, v.hotspotY);
        expect(fromRgba).toEqual(fromGrid);
      });
    }
  });

  describe('DamageTracker (12 vectors)', () => {
    for (const v of damageSuite.vectors) {
      it(v.id, () => {
        const dt = new DamageTracker();
        const got: {
          timeMs: number;
          expected: ReturnType<DamageTracker['onFrameDamage']>;
        }[] = [];
        for (const ev of v.events) {
          switch (ev.op) {
            case 'keyInput':
              dt.onKeyInput(ev.timeMs);
              break;
            case 'userPan':
              dt.onUserPan(ev.timeMs);
              break;
            case 'frameDamage':
              got.push({ timeMs: ev.timeMs, expected: dt.onFrameDamage(ev.timeMs, ev.rects) });
              break;
          }
        }
        expect(got).toEqual(v.expectedDamageResults);
      });
    }
  });

  describe('PredictiveEcho (14 vectors)', () => {
    for (const v of echoSuite.vectors) {
      it(v.id, () => {
        const echo = new PredictiveEcho(v.config);
        for (const step of v.steps) {
          const inp = step.input;
          switch (inp.op) {
            case 'setRtt':
              echo.setRtt(inp.rttMs);
              break;
            case 'setPasswordMode':
              echo.setPasswordMode(inp.enabled);
              break;
            case 'key':
              echo.onKey(inp.timeMs, inp.key, {
                ...(inp.ctrl !== undefined ? { ctrl: inp.ctrl } : {}),
                ...(inp.alt !== undefined ? { alt: inp.alt } : {}),
                ...(inp.meta !== undefined ? { meta: inp.meta } : {}),
              });
              break;
            case 'click':
              echo.onClick(inp.timeMs);
              break;
            case 'sync':
              echo.onSync(inp.timeMs, inp.hasLocalizedDamage);
              break;
            case 'tick':
              echo.tick(inp.timeMs);
              break;
          }
          expect(echo.text).toBe(step.expectedText);
          expect(echo.suppressed).toBe(step.expectedSuppressed);
        }
      });
    }
  });

  describe('Recorded Guacamole 1.6.0 trace replay (desktop_burst.guac)', () => {
    const rawTrace = desktopBurstRaw;

    it('replays all 211 instructions identically in single-buffer, 137-char, and 7-byte UTF-8 chunks', () => {
      const parseAll = (feed: (p: FastGuacParser) => void) => {
        const p = new FastGuacParser();
        const out: { opcode: string; args: string[] }[] = [];
        p.oninstruction = (opcode, args) => out.push({ opcode, args });
        feed(p);
        expect(p.hasError).toBe(false);
        return { out, chars: p.charsReceived, count: p.instructionsEmitted };
      };

      const whole = parseAll((p) => p.receive(rawTrace));
      expect(whole.out).toHaveLength(211);
      expect(whole.count).toBe(211);
      expect(whole.chars).toBe(rawTrace.length);

      const syncs = whole.out.filter((i) => i.opcode === 'sync');
      const imgs = whole.out.filter((i) => i.opcode === 'img');
      const ends = whole.out.filter((i) => i.opcode === 'end');
      expect(syncs).toHaveLength(21);
      expect(imgs).toHaveLength(30);
      expect(ends).toHaveLength(30);

      const chunked137 = parseAll((p) => {
        for (let i = 0; i < rawTrace.length; i += 137) {
          p.receive(rawTrace.slice(i, i + 137));
        }
      });
      expect(chunked137.out).toEqual(whole.out);

      const bytes = new TextEncoder().encode(rawTrace);
      const chunkedBytes = parseAll((p) => {
        for (let i = 0; i < bytes.byteLength; i += 7) {
          p.receiveBytes(bytes.subarray(i, i + 7), i + 7 >= bytes.byteLength);
        }
      });
      expect(chunkedBytes.out).toEqual(whole.out);
    });
  });
});
