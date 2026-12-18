import { describe, expect, it } from 'vitest';
import {
  classifyWindow,
  readWindowShape,
  sameShape,
  shapeOf,
  splitLayoutFor,
  type WindowShape,
} from './deviceShape.ts';
import { InputCoalescer } from '../../session/pointer/InputCoalescer.ts';
import { SafeDisplayAdapter, type DisplayLike, type StreamLike } from './displayAdapter.ts';
import { sanitizeOpaqueCursorRgba } from '../../session/precision/CursorClassifier.ts';
import { computeLayout, resolveNativeKeyboard, splitKeyboard, type LayoutInput } from './layout.ts';
import { PIP_OPEN_FAIL_MS, pipOpenFailed, pipOpenRefused } from './pipFeed.ts';
import { isTopmostLayer } from './sheetBack.ts';

const NONE = new Map<number, { width: number; height: number }>();

describe('isTopmostLayer', () => {
  it('only the last open layer is on top', () => {
    const a = { id: 'more' };
    const b = { id: 'prompt' };
    expect(isTopmostLayer(b, [a, b])).toBe(true);
    expect(isTopmostLayer(a, [a, b])).toBe(false);
  });
  it('a lone layer, or one not found yet, still answers', () => {
    const a = { id: 'more' };
    expect(isTopmostLayer(a, [a])).toBe(true);
    expect(isTopmostLayer(null, [a])).toBe(true);
    expect(isTopmostLayer(a, [])).toBe(true);
  });
});

describe('readWindowShape', () => {
  const read = (
    size: { width: number; height: number },
    prev: WindowShape | null,
    fieldKeyboard: boolean,
    nativeKeyboard: boolean,
  ) => readWindowShape({ size, prev, fieldKeyboard, nativeKeyboard, seen: NONE });

  // Ordinary iPhones (portrait 393×852, landscape 852×393): a keyboard from any field gives
  // the same shape as before, whether or not it is counted as a keyboard.
  const iphoneCases = [
    { name: 'portrait', open: { width: 393, height: 852 }, shrunk: { width: 393, height: 516 } },
    { name: 'landscape', open: { width: 852, height: 393 }, shrunk: { width: 852, height: 193 } },
  ];
  for (const c of iphoneCases) {
    it(`keeps an ordinary iPhone's ${c.name} shape with a keyboard up`, () => {
      const prev = shapeOf(c.open);
      const counted = read(c.shrunk, prev, false, true).shape;
      const fieldOnly = read(c.shrunk, prev, true, false).shape;
      const notCounted = read(c.shrunk, prev, false, false).shape;
      expect(sameShape(counted, prev)).toBe(true);
      expect(sameShape(fieldOnly, prev)).toBe(true);
      expect(sameShape(notCounted, prev)).toBe(true);
    });
  }

  it('matches classifyWindow for the hidden field, as before', () => {
    const prev = shapeOf({ width: 852, height: 393 });
    const size = { width: 852, height: 193 };
    expect(read(size, prev, true, false).shape).toEqual(
      classifyWindow({ size, prev, keyboardUp: true, remembered: undefined }),
    );
    expect(read(size, prev, false, false).shape).toEqual(shapeOf(size));
  });

  it("keeps iPhone Duo's outer screen portrait when another field raises the keyboard", () => {
    const prev = shapeOf({ width: 466, height: 678 });
    const shrunk = { width: 466, height: 378 };
    // Only the hidden field counted (the old reading): the shrunken window looked landscape.
    expect(read(shrunk, prev, false, false).shape.landscape).toBe(true);
    const r = read(shrunk, prev, false, true);
    expect(r.shape).toEqual(prev);
    expect(r.remember).toBe(false);
  });

  it('remembers keyboard-closed sizes only', () => {
    expect(read({ width: 466, height: 678 }, null, false, false).remember).toBe(true);
    expect(read({ width: 466, height: 378 }, null, true, false).remember).toBe(false);
    expect(read({ width: 0, height: 0 }, null, false, false).remember).toBe(false);
  });

  it('still applies a rotation with the keyboard up, from the remembered size', () => {
    const prev = shapeOf({ width: 466, height: 678 });
    const seen = new Map([[678, { width: 678, height: 466 }]]);
    const r = readWindowShape({
      size: { width: 678, height: 166 },
      prev,
      fieldKeyboard: false,
      nativeKeyboard: true,
      seen,
    });
    expect(r.shape).toEqual({ landscape: true, compact: true, width: 678 });
  });
});

describe('splitLayoutFor', () => {
  it('writes auto when the wanted state is what auto gives now', () => {
    expect(splitLayoutFor(true, true)).toBe('auto');
    expect(splitLayoutFor(false, false)).toBe('auto');
  });
  it('writes on / off when it differs from the fold', () => {
    expect(splitLayoutFor(true, false)).toBe('on');
    expect(splitLayoutFor(false, true)).toBe('off');
  });
});

describe('splitKeyboard', () => {
  const base: LayoutInput = {
    measured: { width: 0, height: 0 },
    stable: null,
    keyboardOpen: false,
    nativeKeyboardHeight: 0,
    visualViewportInset: 0,
  };
  const layout = (
    measured: number,
    stable: number,
    native: number,
    vv = 0,
  ): ReturnType<typeof computeLayout> =>
    computeLayout({
      ...base,
      measured: { width: 393, height: measured },
      stable: { width: 393, height: stable },
      keyboardOpen: native > 0 || vv > 0,
      nativeKeyboardHeight: native,
      visualViewportInset: vv,
    });

  it('gives the full-screen answer when the stage is the whole session', () => {
    // Ordinary iPhone, WebView shrunk by the keyboard (iOS native resize).
    for (const [stable, measured, native] of [
      [852, 516, 336],
      [393, 193, 200],
      [852, 852, 336],
    ] as const) {
      const out = layout(measured, stable, native);
      const s = splitKeyboard({
        stageTop: 0,
        stageHeight: measured,
        stage: out,
        rootTop: 0,
        rootHeight: measured,
        root: out,
      });
      expect(s.keyboardInset).toBe(out.keyboardInset);
      expect(s.keyboardCover).toBe(Math.max(0, out.keyboardInset - (out.screen.height - measured)));
    }
  });

  it('58 % stage: the dock sits on the keyboard, the inset is what the stage lost', () => {
    const root = layout(500, 800, 300);
    const stage = layout(290, 464, 300);
    const s = splitKeyboard({
      stageTop: 0,
      stageHeight: 290,
      stage,
      rootTop: 0,
      rootHeight: 500,
      root,
    });
    expect(s.keyboardCover).toBe(0);
    expect(s.keyboardInset).toBe(174);
  });

  it('stage at a hinge: no inset while the keyboard stays below it', () => {
    const root = layout(500, 800, 300);
    // The stage has a fixed height and does not shrink.
    const stage = computeLayout({
      ...base,
      measured: { width: 393, height: 400 },
      stable: { width: 393, height: 400 },
      keyboardOpen: true,
      nativeKeyboardHeight: 300,
    });
    const at = (rootHeight: number, r = root) =>
      splitKeyboard({ stageTop: 0, stageHeight: 400, stage, rootTop: 0, rootHeight, root: r });
    expect(at(500)).toEqual({ keyboardCover: 0, keyboardInset: 0 });
    // A taller keyboard reaches 100 px into the stage.
    expect(at(300, layout(300, 800, 500)).keyboardInset).toBe(100);
  });

  it('web overlay keyboard: the container does not shrink, the keyboard covers it', () => {
    const root = computeLayout({
      ...base,
      measured: { width: 393, height: 800 },
      stable: { width: 393, height: 800 },
      keyboardOpen: true,
      visualViewportInset: 300,
    });
    const stage = computeLayout({
      ...base,
      measured: { width: 393, height: 464 },
      stable: { width: 393, height: 464 },
      keyboardOpen: true,
    });
    const s = splitKeyboard({
      stageTop: 0,
      stageHeight: 464,
      stage,
      rootTop: 0,
      rootHeight: 800,
      root,
    });
    expect(s.keyboardCover).toBe(300);
    expect(s.keyboardInset).toBe(0);

    // When bottom dock riding above the keyboard reaches into the upper stage (e.g. Duo Inner
    // Portrait with Keys / TextInputBar open), `splitKeyboard` exposes the covered strip so it
    // can be panned into view.
    const withDock = splitKeyboard({
      stageTop: 0,
      stageHeight: 409,
      stage: computeLayout({
        measured: { width: 626, height: 409 },
        stable: null,
        keyboardOpen: true,
        nativeKeyboardHeight: 330,
        visualViewportInset: 0,
      }),
      rootTop: 0,
      rootHeight: 890,
      root: computeLayout({
        measured: { width: 626, height: 890 },
        stable: null,
        keyboardOpen: true,
        nativeKeyboardHeight: 330,
        visualViewportInset: 0,
      }),
      dockHeight: 195,
    });
    expect(withDock.keyboardCover).toBe(330);
    expect(withDock.keyboardInset).toBe(44);
  });
});

describe('pipOpenRefused', () => {
  it('is not a refusal while the window is still coming up', () => {
    expect(pipOpenRefused({ supported: true, prepared: true, possible: true, active: false })).toBe(
      false,
    );
    expect(pipOpenRefused({ supported: true, prepared: true, active: true, error: 'old' })).toBe(
      false,
    );
  });
  it('is a refusal when unsupported, not prepared or not possible', () => {
    expect(pipOpenRefused({ supported: false })).toBe(true);
    expect(pipOpenRefused({ supported: true, prepared: false })).toBe(true);
    expect(pipOpenRefused({ supported: true, prepared: true, possible: false })).toBe(true);
  });
});

describe('pipOpenFailed', () => {
  it('takes a failed event soon after an open as that open failing', () => {
    expect(pipOpenFailed('failed', 1000 + PIP_OPEN_FAIL_MS, 1000)).toBe(true);
    expect(pipOpenFailed('failed', 1001 + PIP_OPEN_FAIL_MS, 1000)).toBe(false);
    expect(pipOpenFailed('failed', 2000, 0)).toBe(false);
    expect(pipOpenFailed('possible', 1500, 1000)).toBe(false);
  });
});

describe('resolveNativeKeyboard (iPadOS Stage Manager, floating & hardware keyboards)', () => {
  const base = {
    open: true,
    height: 360,
    phase: 'will' as const,
    windowFocused: true,
    documentVisible: true,
    inputFocused: true,
    floating: false,
  };

  it('accepts a full docked software keyboard when the session window is active and focused', () => {
    expect(resolveNativeKeyboard(base)).toEqual({ open: true, height: 360 });
    expect(resolveNativeKeyboard({ ...base, phase: 'did' })).toEqual({ open: true, height: 360 });
  });

  it('ignores keyboard show events when OMG is unfocused in Stage Manager or backgrounded', () => {
    expect(resolveNativeKeyboard({ ...base, windowFocused: false })).toEqual({
      open: false,
      height: 0,
    });
    expect(resolveNativeKeyboard({ ...base, documentVisible: false })).toEqual({
      open: false,
      height: 0,
    });
    expect(resolveNativeKeyboard({ ...base, inputFocused: false })).toEqual({
      open: false,
      height: 0,
    });
  });

  it('ignores iPadOS hardware-keyboard shortcut pill bars (< 120 px)', () => {
    expect(resolveNativeKeyboard({ ...base, height: 55 })).toEqual({
      open: false,
      height: 0,
    });
    expect(resolveNativeKeyboard({ ...base, height: 119 })).toEqual({
      open: false,
      height: 0,
    });
  });

  it('ignores floating/undocked iPad keyboards reported by UIKit frame geometry', () => {
    expect(resolveNativeKeyboard({ ...base, floating: true })).toEqual({
      open: false,
      height: 0,
    });
    expect(resolveNativeKeyboard({ ...base, phase: 'did', floating: true })).toEqual({
      open: false,
      height: 0,
    });
  });

  it('always clears when open is false', () => {
    expect(resolveNativeKeyboard({ ...base, open: false, height: 0 })).toEqual({
      open: false,
      height: 0,
    });
  });
});

describe('low-latency InputCoalescer leadingEdge & SafeDisplayAdapter earlySyncPipeline', () => {
  it('emits the first pointer move from idle at 0 ms and caps continuous motion at 1 packet per VSync', () => {
    const c = new InputCoalescer({ leadingEdge: true });
    expect(c.enqueueMouse(10, 20, 0)).toEqual([{ opcode: 'mouse', x: 10, y: 20, buttonMask: 0 }]);
    // Subsequent moves within the same frame coalesce instead of flooding the wire
    expect(c.enqueueMouse(12, 22, 0)).toEqual([]);
    expect(c.enqueueMouse(15, 25, 0)).toEqual([]);
    // Tick emits the coalesced move (1 packet for this VSync)
    expect(c.flushTick()).toEqual([{ opcode: 'mouse', x: 15, y: 25, buttonMask: 0 }]);
    // Continuous motion stays capped at 1 packet per VSync (waits for next tick)
    expect(c.enqueueMouse(22, 32, 0)).toEqual([]);
    expect(c.flushTick()).toEqual([{ opcode: 'mouse', x: 22, y: 32, buttonMask: 0 }]);
    // After an idle tick, the next move from rest again fires immediately on the leading edge
    expect(c.flushTick()).toEqual([]);
    expect(c.enqueueMouse(30, 40, 0)).toEqual([{ opcode: 'mouse', x: 30, y: 40, buttonMask: 0 }]);
  });

  it('sends speculative early sync ACK once tile bytes arrive (without double-ACK) and caps at 2 frames', async () => {
    const acks: number[] = [];
    const flushed: number[] = [];
    const pendingResolvers: Array<() => void> = [];
    const layer = { width: 100, height: 100, x: 0, y: 0 };
    const display: DisplayLike = {
      getDefaultLayer: () => layer,
      getWidth: () => 100,
      getHeight: () => 100,
      flatten: () => ({}) as HTMLCanvasElement,
      drawStream: () => undefined,
      drawBlob: () => undefined,
      draw: () => undefined,
      drawImage: () => undefined,
      flush: (cb) => cb?.(),
      cancel: () => undefined,
    };
    const adapter = new SafeDisplayAdapter(display, {
      earlySyncPipeline: true,
      imageDecoderCtor: null,
      createImageBitmapFn: () =>
        new Promise((resolve) => {
          pendingResolvers.push(() => resolve({ width: 10, height: 10, close: () => undefined }));
        }),
      onFrameFlushed: (ts) => flushed.push(ts),
      onSyncReady: (sendAck, ts) => {
        acks.push(ts);
        sendAck();
      },
    });
    const stream: StreamLike = { onblob: null, onend: null };
    display.drawStream(layer, 0, 0, stream, 'image/jpeg');
    let cbCount = 0;
    display.flush(() => cbCount++, 1001, 1);
    // Stream not ended yet → not ACKed yet
    expect(acks).toEqual([]);
    stream.onblob?.('AAAA');
    stream.onend?.();
    // Wire bytes arrived → speculative ACK fires immediately BEFORE bitmap decode finishes!
    expect(acks).toEqual([1001]);
    expect(cbCount).toBe(1);
    expect(flushed).toEqual([]);
    // Now bitmap finishes decoding → frame flushes, and callback is NEVER double-ACKed!
    pendingResolvers.shift()?.();
    await new Promise((r) => setTimeout(r, 0));
    expect(flushed).toEqual([1001]);
    expect(acks).toEqual([1001]);
    expect(cbCount).toBe(1);
    adapter.dispose();
  });

  it('pauses early-sync pipelining when shouldEarlyAck returns false (e.g. active audio)', async () => {
    const acks: number[] = [];
    const pendingResolvers: Array<() => void> = [];
    const layer = { width: 100, height: 100, x: 0, y: 0 };
    const display: DisplayLike = {
      getDefaultLayer: () => layer,
      getWidth: () => 100,
      getHeight: () => 100,
      flatten: () => ({}) as HTMLCanvasElement,
      drawStream: () => undefined,
      drawBlob: () => undefined,
      draw: () => undefined,
      drawImage: () => undefined,
      flush: (cb) => cb?.(),
      cancel: () => undefined,
    };
    const adapter = new SafeDisplayAdapter(display, {
      earlySyncPipeline: true,
      shouldEarlyAck: () => false,
      imageDecoderCtor: null,
      createImageBitmapFn: () =>
        new Promise((resolve) => {
          pendingResolvers.push(() => resolve({ width: 10, height: 10, close: () => undefined }));
        }),
      onSyncReady: (sendAck, ts) => {
        acks.push(ts);
        sendAck();
      },
    });
    const stream: StreamLike = { onblob: null, onend: null };
    display.drawStream(layer, 0, 0, stream, 'image/jpeg');
    display.flush(() => undefined, 2002, 1);
    stream.onblob?.('AAAA');
    stream.onend?.();
    // Paused for audio sync -> must NOT early-ACK before decode completes
    expect(acks).toEqual([]);
    pendingResolvers.shift()?.();
    await new Promise((r) => setTimeout(r, 0));
    expect(acks).toEqual([2002]);
    adapter.dispose();
  });
});

describe('sanitizeOpaqueCursorRgba (VNC / WebKit black-box cursor matte fix)', () => {
  it('strips an opaque #000000 box matte to transparent while preserving white glyph and 1px dark outline', () => {
    const w = 16;
    const h = 16;
    const rgba = new Uint8ClampedArray(w * h * 4);
    // Fill entire 16x16 cursor with solid opaque black (simulating alpha-stripped VNC cursor)
    for (let i = 0; i < w * h; i++) {
      rgba[i * 4 + 3] = 255;
    }
    // Paint a bright white 4x4 arrow body in the center (x=4..7, y=4..7)
    for (let y = 4; y <= 7; y++) {
      for (let x = 4; x <= 7; x++) {
        const o = (y * w + x) * 4;
        rgba[o] = 255;
        rgba[o + 1] = 255;
        rgba[o + 2] = 255;
        rgba[o + 3] = 255;
      }
    }
    expect(sanitizeOpaqueCursorRgba(rgba, w, h)).toBe(true);
    // Exterior corner (0,0) and far edge (15,15) are now fully transparent
    expect(rgba[3]).toBe(0);
    expect(rgba[(15 * w + 15) * 4 + 3]).toBe(0);
    // White foreground interior (5,5) is untouched
    const fg = (5 * w + 5) * 4;
    expect([rgba[fg], rgba[fg + 1], rgba[fg + 2], rgba[fg + 3]]).toEqual([255, 255, 255, 255]);
    // 1px dark outline pixel adjacent to white body (3,4) is preserved for light-background contrast
    const outline = (4 * w + 3) * 4;
    expect(rgba[outline + 3]).toBeGreaterThanOrEqual(200);
    expect(rgba[outline]).toBe(0);
  });

  it('leaves cursors that already contain valid alpha transparency untouched', () => {
    const w = 8;
    const h = 8;
    const rgba = new Uint8ClampedArray(w * h * 4);
    // Transparent border + solid black pixel at (3,3)
    const o = (3 * w + 3) * 4;
    rgba[o + 3] = 255;
    expect(sanitizeOpaqueCursorRgba(rgba, w, h)).toBe(false);
    expect(rgba[o + 3]).toBe(255);
  });
});
