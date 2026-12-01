import { describe, expect, it, vi } from 'vitest';
import { FastGuacParser } from '../../core/transport/FastGuacParser.ts';
import { PredictiveEcho } from '../../session/keys/PredictiveEcho.ts';
import { SyncGovernor } from '../../session/network/SyncGovernor.ts';
import { computeTouchLens } from '../../session/precision/TouchLens.ts';
import {
  CanvasHibernationCoordinator,
  evaluateHibernation,
  releaseCanvasElements,
} from '../sessions/CanvasHibernation.ts';
import { DEFAULT_SESSION_SETTINGS } from './settings.ts';
import { SessionController, type SessionElements } from './SessionController.ts';
import {
  SafeDisplayAdapter,
  captureDisplayCanvas,
  type CloseableImage,
  type DisplayLike,
  type ImageDecoderCtor,
  type LayerLike,
  type StreamLike,
} from './displayAdapter.ts';

function makeFakeDisplay() {
  const drawn: { layer: LayerLike; x: number; y: number; image: unknown }[] = [];
  const defaultCanvas = { width: 1280, height: 720 } as HTMLCanvasElement;
  const defaultLayer: LayerLike = {
    width: 1280,
    height: 720,
    x: 0,
    y: 0,
    children: {},
    getCanvas: () => defaultCanvas,
  };
  let flattenCalls = 0;
  const display: DisplayLike = {
    getDefaultLayer: () => defaultLayer,
    getWidth: () => 1280,
    getHeight: () => 720,
    flatten: () => {
      flattenCalls++;
      return { width: 1280, height: 720 } as HTMLCanvasElement;
    },
    drawStream: () => undefined,
    drawBlob: () => undefined,
    draw: () => undefined,
    drawImage: (layer, x, y, image) => {
      drawn.push({ layer, x, y, image });
    },
    flush: (cb) => {
      cb?.();
    },
    cancel: () => undefined,
    rect: () => undefined,
    copy: () => undefined,
  };
  return {
    display,
    defaultLayer,
    defaultCanvas,
    drawn,
    getFlattenCalls: () => flattenCalls,
  };
}

function flushMicrotasks(): Promise<void> {
  return new Promise((r) => setTimeout(r, 0));
}

describe('Pillar 5: Failure-mode & chaos hardening', () => {
  describe('SafeDisplayAdapter: resource cleanup & deadlock immunity', () => {
    it('closes VideoFrame & ImageDecoder in finally and never deadlocks on corrupt PNG/WebP blobs', async () => {
      const { display, defaultLayer, drawn } = makeFakeDisplay();
      const closedFrames: string[] = [];
      const closedDecoders: string[] = [];
      let callIdx = 0;

      class FakeImageDecoder {
        private readonly id: string;
        private readonly shouldFail: boolean;
        constructor(init: { type: string; data: ReadableStream<Uint8Array> | BufferSource }) {
          callIdx++;
          this.id = `dec-${callIdx}-${init.type}`;
          // First tile is corrupt WebP; second tile is valid PNG.
          this.shouldFail = callIdx === 1;
        }
        decode(): Promise<{ image: CloseableImage }> {
          if (this.shouldFail) {
            return Promise.reject(new Error('Corrupt WebP stream'));
          }
          const frameId = `frame-${this.id}`;
          return Promise.resolve({
            image: {
              displayWidth: 32,
              displayHeight: 24,
              close: () => closedFrames.push(frameId),
            },
          });
        }
        close(): void {
          closedDecoders.push(this.id);
        }
      }

      const flushes: { ts: number; damageCount: number }[] = [];
      const acks: number[] = [];
      const adapter = new SafeDisplayAdapter(display, {
        imageDecoderCtor: FakeImageDecoder as unknown as ImageDecoderCtor,
        onFrameFlushed: (ts, rects) => flushes.push({ ts, damageCount: rects.length }),
      });

      // Frame 1: corrupt WebP tile (must NOT deadlock or throw unhandled rejection).
      const stream1: StreamLike = { onblob: null, onend: null };
      display.drawStream(defaultLayer, 10, 20, stream1, 'image/webp');
      stream1.onblob?.('AAAA');
      stream1.onend?.();
      display.flush(() => acks.push(1000), 1000, 1);

      // Frame 2: valid PNG tile right behind the corrupt one.
      const stream2: StreamLike = { onblob: null, onend: null };
      display.drawStream(defaultLayer, 40, 50, stream2, 'image/png');
      stream2.onblob?.('AAAA');
      stream2.onend?.();
      display.flush(() => acks.push(1016), 1016, 1);

      await flushMicrotasks();

      expect(adapter.decodeErrors).toBe(1);
      expect(adapter.decodedFrames).toBe(1);
      expect(acks).toEqual([1000, 1016]);
      expect(flushes).toEqual([
        { ts: 1000, damageCount: 0 },
        { ts: 1016, damageCount: 1 },
      ]);
      expect(drawn).toHaveLength(1);
      expect(closedDecoders).toEqual(['dec-1-image/webp', 'dec-2-image/png']);
      expect(closedFrames).toEqual(['frame-dec-2-image/png']);
      expect(adapter.pendingFrameCount).toBe(0);
    });

    it('closes late-resolving ImageBitmap when display.cancel() fires mid-decode (zero leaks)', async () => {
      const { display, defaultLayer, drawn } = makeFakeDisplay();
      let resolveBitmap!: (img: CloseableImage) => void;
      let bitmapClosed = false;

      const adapter = new SafeDisplayAdapter(display, {
        imageDecoderCtor: null,
        createImageBitmapFn: () =>
          new Promise<CloseableImage>((res) => {
            resolveBitmap = res;
          }),
      });

      const blob = new Blob([new Uint8Array([1, 2, 3])], { type: 'image/png' });
      display.drawBlob(defaultLayer, 0, 0, blob);
      const ackFn = vi.fn();
      display.flush(ackFn, 2000, 1);
      expect(adapter.pendingFrameCount).toBe(1);

      // Disconnect/cancel mid-decode.
      display.cancel();
      expect(adapter.pendingFrameCount).toBe(0);

      // Late decode completes after cancel: must close immediately and never draw or ACK.
      resolveBitmap({
        width: 64,
        height: 64,
        close: () => {
          bitmapClosed = true;
        },
      });
      await flushMicrotasks();

      expect(bitmapClosed).toBe(true);
      expect(drawn).toHaveLength(0);
      expect(ackFn).not.toHaveBeenCalled();
    });

    it('captureDisplayCanvas avoids display.flatten() when no child layers exist', () => {
      const { display, defaultLayer, defaultCanvas, getFlattenCalls } = makeFakeDisplay();
      const fast = captureDisplayCanvas(display);
      expect(fast).toEqual({ canvas: defaultCanvas, disposable: false });
      expect(getFlattenCalls()).toBe(0);

      // With a child layer, falls back to flatten() and marks disposable=true.
      defaultLayer.children = { 1: {} };
      const slow = captureDisplayCanvas(display);
      expect(slow?.disposable).toBe(true);
      expect(getFlattenCalls()).toBe(1);
    });
  });

  describe('FastGuacParser: astral emoji chunk splits & error recovery', () => {
    it('handles astral emoji split across UTF-16 surrogates and recovers cleanly after reset()', () => {
      const parser = new FastGuacParser({ throwOnError: false });
      const out: { opcode: string; args: string[] }[] = [];
      const errors: string[] = [];
      parser.oninstruction = (opcode, args) => out.push({ opcode, args });
      parser.onerror = (err) => errors.push(err.code);

      // Split 🚀 (0xD83D 0xDE80) across two string chunks.
      parser.receive('4.echo,2.\uD83D');
      parser.receive('\uDE80!;');
      expect(out).toEqual([{ opcode: 'echo', args: ['🚀!'] }]);

      // Inject malformed terminator -> halts and ignores subsequent traffic until reset().
      parser.receive('3.nop!3.nop;');
      expect(errors).toEqual(['INVALID_TERMINATOR']);
      expect(parser.hasError).toBe(true);
      parser.receive('3.nop;');
      expect(out).toHaveLength(1);

      // Reset resumes cleanly.
      parser.reset();
      expect(parser.hasError).toBe(false);
      parser.receive('3.nop;');
      expect(out).toHaveLength(2);
    });
  });

  describe('PredictiveEcho: password leakage & focus-change guard', () => {
    it('never leaks masked password characters even across high RTT and mode toggles', () => {
      const echo = new PredictiveEcho();
      echo.setRtt(180);
      echo.onKey(1000, 'a');
      expect(echo.text).toBe('a');

      echo.setPasswordMode(true);
      expect(echo.text).toBe('');
      expect(echo.suppressed).toBe(true);

      for (const [i, ch] of [...'TopSecret!99'].entries()) {
        echo.onKey(1010 + i * 10, ch);
        expect(echo.text).toBe('');
      }
      echo.setPasswordMode(false);
      expect(echo.text).toBe('');
      expect(echo.suppressed).toBe(false);
    });
  });

  describe('SyncGovernor: 200 ms hard ceiling & <3s zombie probe', () => {
    it('enforces 200 ms max deferral ceiling under 400 ms RTT + rapid sync storms', () => {
      const gov = new SyncGovernor();
      gov.onRttSample(400);
      gov.onRttSample(450);
      gov.setGestureActive(true, 1000);

      const d1 = gov.onSyncPresented(1, 1000);
      expect(d1.action).toBe('defer');
      if (d1.action === 'defer') {
        expect(d1.delayMs).toBeLessThanOrEqual(200);
        expect(d1.scheduledAtMs).toBe(1200);
      }

      // Subsequent syncs at 1190 ms and 1200 ms cannot push scheduledAtMs past 1200 ms.
      const d2 = gov.onSyncPresented(2, 1190);
      expect(d2).toEqual({ action: 'defer', timestamp: 2, delayMs: 10, scheduledAtMs: 1200 });
      const d3 = gov.onSyncPresented(3, 1200);
      expect(d3).toEqual({ action: 'ack_now', timestamp: 3, delayMs: 0 });
    });

    it('emits proactive nop probe at 2500 ms (<3s) and marks zombie at 5000 ms', () => {
      const gov = new SyncGovernor();
      gov.onInboundActivity(0);
      expect(gov.poll(2499)).toEqual({ ackTimestamp: null, liveness: 'alive', shouldProbe: false });
      expect(gov.poll(2500)).toEqual({
        ackTimestamp: null,
        liveness: 'probing',
        shouldProbe: true,
      });
      expect(gov.poll(4999)).toEqual({
        ackTimestamp: null,
        liveness: 'probing',
        shouldProbe: false,
      });
      expect(gov.poll(5000)).toEqual({
        ackTimestamp: null,
        liveness: 'zombie',
        shouldProbe: false,
      });
    });
  });

  describe('CanvasHibernation: strict safety guards & restore lifecycle', () => {
    it('blocks hibernation during active transfer, PiP, audio, single session, or active view', () => {
      const base = {
        active: false,
        live: true,
        hiddenSinceMs: 1000,
        nowMs: 60_000,
        hasActiveTransfer: false,
        hasActivePip: false,
        hasActiveAudio: false,
        openSessionCount: 2,
      };
      expect(evaluateHibernation(base)).toEqual({ hibernate: true, reason: 'ELIGIBLE' });
      expect(evaluateHibernation({ ...base, active: true }).reason).toBe('ACTIVE_SESSION');
      expect(evaluateHibernation({ ...base, hasActiveTransfer: true }).reason).toBe(
        'ACTIVE_TRANSFER',
      );
      expect(evaluateHibernation({ ...base, hasActivePip: true }).reason).toBe('ACTIVE_PIP');
      expect(evaluateHibernation({ ...base, hasActiveAudio: true }).reason).toBe('ACTIVE_AUDIO');
      expect(evaluateHibernation({ ...base, openSessionCount: 1 }).reason).toBe('SINGLE_SESSION');
      expect(evaluateHibernation({ ...base, nowMs: 10_000 }).reason).toBe('NOT_HIDDEN_LONG_ENOUGH');
    });

    it('hibernates eligible background session, blocks transfer-active sibling, and restores on focus', () => {
      const coord = new CanvasHibernationCoordinator(30_000);
      let s1Active = true;
      let s2Active = false;
      let s3Active = false;
      let s2Hibernated = 0;
      let s2Restored = 0;
      let s3Hibernated = 0;

      coord.register(
        {
          id: 's1',
          isActive: () => s1Active,
          isLive: () => true,
          hasActiveTransfer: () => false,
          hasActivePip: () => false,
          hasActiveAudio: () => false,
          hibernate: () => 'data:image/jpeg;base64,s1',
          restore: () => undefined,
        },
        0,
      );
      coord.register(
        {
          id: 's2',
          isActive: () => s2Active,
          isLive: () => true,
          hasActiveTransfer: () => false,
          hasActivePip: () => false,
          hasActiveAudio: () => false,
          hibernate: () => {
            s2Hibernated++;
            return 'data:image/jpeg;base64,s2';
          },
          restore: () => {
            s2Restored++;
          },
        },
        0,
      );
      coord.register(
        {
          id: 's3',
          isActive: () => s3Active,
          isLive: () => true,
          hasActiveTransfer: () => true, // blocked!
          hasActivePip: () => false,
          hasActiveAudio: () => false,
          hibernate: () => {
            s3Hibernated++;
            return null;
          },
          restore: () => undefined,
        },
        0,
      );

      expect(coord.sweep(29_999)).toEqual([]);
      expect(coord.sweep(30_000)).toEqual(['s2']);
      expect(s2Hibernated).toBe(1);
      expect(s3Hibernated).toBe(0);
      expect(coord.isHibernated('s2')).toBe(true);
      expect(coord.snapshotOf('s2')).toBe('data:image/jpeg;base64,s2');

      // Focusing s2 triggers seamless restore.
      s1Active = false;
      s2Active = true;
      s3Active = false;
      coord.setSessionActive('s2', true, 35_000);
      expect(coord.isHibernated('s2')).toBe(false);
      expect(s2Restored).toBe(1);
    });

    it('releaseCanvasElements zeroes dimensions of backing canvases', () => {
      const c1 = { width: 1920, height: 1080 };
      const c2 = { width: 640, height: 480 };
      const fakeHost = { querySelectorAll: () => [c1, c2] } as unknown as ParentNode;
      expect(releaseCanvasElements(fakeHost)).toBe(2);
      expect(c1).toEqual({ width: 0, height: 0 });
      expect(c2).toEqual({ width: 0, height: 0 });
    });
  });

  describe('TouchLens: 3x magnifier crop & safe-area auto-flip clamping', () => {
    it('flips below finger near top notch and clamps horizontally within safe area', () => {
      const topLeft = computeTouchLens({
        screenPoint: { x: 20, y: 55 },
        remotePoint: { x: 10, y: 15 },
        viewportScale: 0.5,
        remoteSize: { width: 1920, height: 1080 },
        screenSize: { width: 390, height: 844 },
        insets: { top: 47, right: 0, bottom: 34, left: 0 },
      });
      expect(topLeft).not.toBeNull();
      if (!topLeft) throw new Error('expected topLeft placement');
      expect(topLeft.flippedBelow).toBe(true);
      expect(topLeft.left).toBeGreaterThanOrEqual(10);
      expect(topLeft.top).toBeGreaterThanOrEqual(47 + 10);
      expect(topLeft.sourceRect.x).toBeGreaterThanOrEqual(0);
      expect(topLeft.sourceRect.y).toBeGreaterThanOrEqual(0);

      const center = computeTouchLens({
        screenPoint: { x: 195, y: 400 },
        remotePoint: { x: 960, y: 540 },
        viewportScale: 0.5,
        remoteSize: { width: 1920, height: 1080 },
        screenSize: { width: 390, height: 844 },
        insets: { top: 47, right: 0, bottom: 34, left: 0 },
      });
      expect(center).not.toBeNull();
      if (!center) throw new Error('expected center placement');
      expect(center.flippedBelow).toBe(false);
      expect(center.centerY).toBeLessThan(400);
      expect(center.crosshairX).toBeCloseTo(0.5, 2);
      expect(center.crosshairY).toBeCloseTo(0.5, 2);
    });
  });

  describe('SessionController: cached DOMRect avoids per-pointermove layout thrash & invalidates on resize', () => {
    it('does not call stage.getBoundingClientRect on pointermove and refreshes on resize/invalidate', () => {
      const makeTarget = () => {
        const listeners = new Map<string, Set<(e: unknown) => void>>();
        return {
          listeners,
          style: {} as Record<string, string>,
          dataset: {} as Record<string, string>,
          value: '',
          selectionStart: 0,
          selectionEnd: 0,
          addEventListener(type: string, fn: (e: unknown) => void) {
            let set = listeners.get(type);
            if (!set) {
              set = new Set();
              listeners.set(type, set);
            }
            set.add(fn);
          },
          removeEventListener(type: string, fn: (e: unknown) => void) {
            listeners.get(type)?.delete(fn);
          },
          dispatch(type: string, event: unknown) {
            for (const fn of listeners.get(type) ?? []) fn(event);
          },
          setPointerCapture() {
            /* noop */
          },
          querySelector() {
            return null;
          },
          querySelectorAll() {
            return [];
          },
          contains() {
            return false;
          },
          setSelectionRange() {
            /* noop */
          },
          blur() {
            /* noop */
          },
          focus() {
            /* noop */
          },
        };
      };

      let rect = { left: 0, top: 0, width: 800, height: 600, right: 800, bottom: 600 };
      let stageRectCalls = 0;
      const stage = {
        ...makeTarget(),
        getBoundingClientRect: () => {
          stageRectCalls++;
          return rect;
        },
      };
      const chromeRoot = {
        ...makeTarget(),
        getBoundingClientRect: () => rect,
      };
      const gestureLayer = makeTarget();
      const displayHost = makeTarget();
      const cursor = makeTarget();
      const field = makeTarget();
      const safeAreaProbe = makeTarget();

      const resizeCallbacks: (() => void)[] = [];
      const g = globalThis as Record<string, unknown>;
      const prevWindow = g['window'];
      const prevDocument = g['document'];
      const prevGetComputedStyle = g['getComputedStyle'];
      const prevResizeObserver = g['ResizeObserver'];
      const prevRaf = g['requestAnimationFrame'];
      const prevCaf = g['cancelAnimationFrame'];

      const fakeWindow = {
        ...makeTarget(),
        devicePixelRatio: 1,
        innerWidth: 800,
        innerHeight: 600,
        visualViewport: null,
        navigator: { onLine: true },
      };
      const fakeDocument = {
        ...makeTarget(),
        activeElement: null,
        pointerLockElement: null,
        visibilityState: 'visible',
      };

      g['window'] = fakeWindow;
      g['document'] = fakeDocument;
      g['getComputedStyle'] = () => ({
        paddingTop: '0px',
        paddingRight: '0px',
        paddingBottom: '0px',
        paddingLeft: '0px',
      });
      g['ResizeObserver'] = class FakeResizeObserver {
        constructor(cb: () => void) {
          resizeCallbacks.push(cb);
        }
        observe() {
          /* noop */
        }
        disconnect() {
          /* noop */
        }
      };
      g['requestAnimationFrame'] = () => 1;
      g['cancelAnimationFrame'] = () => undefined;

      const controller = new SessionController(DEFAULT_SESSION_SETTINGS);
      try {
        controller.attach({
          stage: stage as unknown as HTMLElement,
          displayHost: displayHost as unknown as HTMLElement,
          gestureLayer: gestureLayer as unknown as HTMLElement,
          cursor: cursor as unknown as HTMLElement,
          field: field as unknown as HTMLTextAreaElement,
          chromeRoot: chromeRoot as unknown as HTMLElement,
          safeAreaProbe: safeAreaProbe as unknown as HTMLElement,
        } satisfies SessionElements);

        const callsAfterAttach = stageRectCalls;
        expect(callsAfterAttach).toBeGreaterThanOrEqual(1);

        // Dispatch 30 high-frequency pointermove events: must NEVER call getBoundingClientRect().
        for (let i = 0; i < 30; i++) {
          gestureLayer.dispatch('pointermove', {
            pointerId: 1,
            pointerType: 'mouse',
            clientX: 100 + i * 2,
            clientY: 80 + i,
            buttons: 0,
            button: 0,
            movementX: 2,
            movementY: 1,
            width: 1,
            height: 1,
            pressure: 0,
            cancelable: false,
            preventDefault: () => undefined,
          });
        }
        expect(stageRectCalls).toBe(callsAfterAttach);

        // Simulate container resize (e.g. split-screen / orientation change) via ResizeObserver.
        rect = { left: 120, top: 40, width: 640, height: 480, right: 760, bottom: 520 };
        expect(resizeCallbacks.length).toBeGreaterThan(0);
        for (const cb of resizeCallbacks) cb();
        expect(stageRectCalls).toBe(callsAfterAttach + 1);

        // Subsequent pointermove uses the updated cached rect without re-querying layout.
        gestureLayer.dispatch('pointermove', {
          pointerId: 1,
          pointerType: 'mouse',
          clientX: 200,
          clientY: 100,
          buttons: 0,
          button: 0,
          movementX: 1,
          movementY: 1,
          width: 1,
          height: 1,
          pressure: 0,
          cancelable: false,
          preventDefault: () => undefined,
        });
        expect(stageRectCalls).toBe(callsAfterAttach + 1);

        // Explicit invalidateStageRect() forces lazy re-read on next pointermove.
        controller.invalidateStageRect();
        gestureLayer.dispatch('pointermove', {
          pointerId: 1,
          pointerType: 'mouse',
          clientX: 210,
          clientY: 110,
          buttons: 0,
          button: 0,
          movementX: 1,
          movementY: 1,
          width: 1,
          height: 1,
          pressure: 0,
          cancelable: false,
          preventDefault: () => undefined,
        });
        expect(stageRectCalls).toBe(callsAfterAttach + 2);
      } finally {
        controller.detach();
        g['window'] = prevWindow;
        g['document'] = prevDocument;
        g['getComputedStyle'] = prevGetComputedStyle;
        g['ResizeObserver'] = prevResizeObserver;
        g['requestAnimationFrame'] = prevRaf;
        g['cancelAnimationFrame'] = prevCaf;
      }
    });
  });
});
