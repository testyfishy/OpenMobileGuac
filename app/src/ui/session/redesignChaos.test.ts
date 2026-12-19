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

interface TrackableCloseableImage extends CloseableImage {
  closed?: boolean;
}

function makeFakeDisplay(opts: { throwOnDraw?: boolean } = {}) {
  const drawn: {
    layer: LayerLike;
    x: number;
    y: number;
    image: unknown;
    wasOpenAtDraw: boolean;
  }[] = [];
  const defaultCanvas = { width: 1280, height: 720 } as HTMLCanvasElement;
  const defaultLayer: LayerLike = {
    width: 1280,
    height: 720,
    x: 0,
    y: 0,
    children: {},
    getCanvas: () => defaultCanvas,
  };
  // Mirror real Guacamole.Display: drawImage queues a task that executes ONLY during flush().
  let queuedTasks: (() => void)[] = [];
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
      queuedTasks.push(() => {
        const trackable = image as TrackableCloseableImage | null | undefined;
        const wasOpenAtDraw = trackable?.closed !== true;
        if (!wasOpenAtDraw) {
          throw new Error('InvalidStateError: VideoFrame/ImageBitmap closed before drawImage!');
        }
        if (opts.throwOnDraw) {
          throw new Error('Synthetic canvas drawImage failure');
        }
        drawn.push({ layer, x, y, image, wasOpenAtDraw });
      });
    },
    flush: (cb) => {
      const tasks = queuedTasks;
      queuedTasks = [];
      for (const task of tasks) task();
      cb?.();
    },
    cancel: () => {
      queuedTasks = [];
    },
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
          const img: TrackableCloseableImage = {
            displayWidth: 32,
            displayHeight: 24,
            closed: false,
            close: () => {
              img.closed = true;
              closedFrames.push(frameId);
            },
          };
          return Promise.resolve({ image: img });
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
      expect(drawn[0]?.wasOpenAtDraw).toBe(true);
      expect((drawn[0]?.image as TrackableCloseableImage | undefined)?.closed).toBe(true);
      expect(closedDecoders).toEqual(['dec-1-image/webp', 'dec-2-image/png']);
      expect(closedFrames).toEqual(['frame-dec-2-image/png']);
      expect(adapter.pendingFrameCount).toBe(0);
    });

    it('keeps ImageBitmap open during deferred flush draw and still closes it if drawImage throws', async () => {
      const { display, defaultLayer } = makeFakeDisplay({ throwOnDraw: true });
      const bmp: TrackableCloseableImage = {
        width: 48,
        height: 48,
        closed: false,
        close: () => {
          bmp.closed = true;
        },
      };
      const errors: string[] = [];
      const adapter = new SafeDisplayAdapter(display, {
        imageDecoderCtor: null,
        createImageBitmapFn: () => Promise.resolve(bmp),
        onDecodeError: (mime) => errors.push(mime),
      });

      const blob = new Blob([new Uint8Array([1, 2, 3])], { type: 'image/png' });
      display.drawBlob(defaultLayer, 0, 0, blob);
      const ackFn = vi.fn();
      display.flush(ackFn, 100, 1);
      await flushMicrotasks();

      expect(bmp.closed).toBe(true);
      expect(adapter.decodeErrors).toBe(1);
      expect(errors).toEqual(['draw']);
      expect(ackFn).toHaveBeenCalledTimes(1);
      expect(adapter.pendingFrameCount).toBe(0);
    });

    it('closes ImageDecoder and aborts ReadableStream immediately on mid-stream cancel() without double-closing', async () => {
      const { display, defaultLayer } = makeFakeDisplay();
      let decoderCloseCount = 0;
      let rejectDecode!: (err: unknown) => void;

      class HangingImageDecoder {
        constructor(_init: { type: string; data: ReadableStream<Uint8Array> | BufferSource }) {
          void _init;
        }
        decode(): Promise<{ image: CloseableImage }> {
          return new Promise((_, rej) => {
            rejectDecode = rej;
          });
        }
        close(): void {
          decoderCloseCount++;
        }
      }

      const adapter = new SafeDisplayAdapter(display, {
        imageDecoderCtor: HangingImageDecoder as unknown as ImageDecoderCtor,
        directLayerFlush: false,
      });

      const stream: StreamLike = { onblob: null, onend: null };
      display.drawStream(defaultLayer, 0, 0, stream, 'image/webp');
      stream.onblob?.('AAAA'); // stream.onend has NOT arrived yet!
      display.flush(() => undefined, 500, 1);
      expect(decoderCloseCount).toBe(0);

      // Cancel mid-stream: must close decoder immediately and detach stream callbacks.
      display.cancel();
      expect(decoderCloseCount).toBe(1);
      expect(stream.onblob).toBeNull();
      expect(stream.onend).toBeNull();
      expect(adapter.pendingFrameCount).toBe(0);

      // Late decode rejection after cancel must NOT double-close or increment decodeErrors.
      rejectDecode(new Error('aborted'));
      await flushMicrotasks();
      expect(decoderCloseCount).toBe(1);
      expect(adapter.decodeErrors).toBe(0);
    });

    it('revokes object URL immediately if blob fallback is cancelled before load/error', () => {
      const { display, defaultLayer } = makeFakeDisplay();
      const revoked: string[] = [];
      const g = globalThis as Record<string, unknown>;
      const prevImage = g['Image'];
      const origCreate = URL.createObjectURL;
      const origRevoke = URL.revokeObjectURL;

      URL.createObjectURL = () => 'blob:fake-url-1';
      URL.revokeObjectURL = (u: string) => {
        revoked.push(u);
      };
      g['Image'] = class FakeImage {
        onload: (() => void) | null = null;
        onerror: (() => void) | null = null;
        src = '';
      };

      try {
        new SafeDisplayAdapter(display, {
          imageDecoderCtor: null,
          createImageBitmapFn: null,
        });
        display.drawBlob(
          defaultLayer,
          0,
          0,
          new Blob([new Uint8Array([1])], { type: 'image/png' }),
        );
        display.flush(() => undefined, 600, 1);
        expect(revoked).toEqual([]);

        display.cancel();
        expect(revoked).toEqual(['blob:fake-url-1']);
      } finally {
        URL.createObjectURL = origCreate;
        URL.revokeObjectURL = origRevoke;
        g['Image'] = prevImage;
      }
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

  describe('SessionController: PredictiveEcho sticky modifiers, KeyBar suppression, publish, & SyncGovernor <=200ms timer', () => {
    it('suppresses PredictiveEcho on sticky Ctrl+key, KeyBar Tab/Esc/Combo, click, and TTL expiry with immediate publish', () => {
      vi.useFakeTimers();
      const g = globalThis as Record<string, unknown>;
      const prevDocument = g['document'];
      const prevRaf = g['requestAnimationFrame'];
      const prevCaf = g['cancelAnimationFrame'];
      g['document'] = { activeElement: null };
      g['requestAnimationFrame'] = () => 1;
      g['cancelAnimationFrame'] = () => undefined;
      try {
        const controller = new SessionController({
          ...DEFAULT_SESSION_SETTINGS,
          predictiveEcho: true,
        });
        // Configure high RTT (> 60 ms) so echo is active, using internal echo state via public APIs.
        const internals = controller as unknown as {
          echo: PredictiveEcho;
          els: {
            field: {
              value: string;
              selectionStart: number;
              selectionEnd: number;
              setSelectionRange: () => void;
            };
          };
          baseline: string;
          processField: (composing: boolean, flush?: boolean) => void;
          sendMouse: (states: readonly unknown[]) => void;
          startGovernorWatchdog: (live: () => boolean) => void;
          stopGovernorWatchdog: () => void;
          governor: SyncGovernor;
          pendingSyncAck: (() => void) | null;
          scheduleSyncAck: (delayMs: number, live: () => boolean) => void;
        };

        const fakeField = {
          value: '\u200B',
          selectionStart: 1,
          selectionEnd: 1,
          setSelectionRange: () => undefined,
        };
        internals.els = { field: fakeField };
        internals.baseline = '\u200B';
        internals.echo.setRtt(150);

        // 1. Normal typing populates predictiveEchoText in snapshot.
        fakeField.value = '\u200Bhi';
        internals.processField(false);
        expect(controller.getSnapshot().predictiveEchoText).toBe('hi');

        // 2. Sticky Ctrl (one-shot) + typing 'c' must NOT leak 'c' and must clear & suppress echo!
        controller.tapModifier('Ctrl');
        expect(controller.getSnapshot().predictiveEchoText).toBe('');
        // Even if a sync cleared suppression right after tapping Ctrl, the armed one-shot Ctrl
        // must STILL be read BEFORE textInputKeyEvents consumes it:
        internals.echo.onSync(performance.now(), false);
        fakeField.value = '\u200Bc';
        internals.baseline = '\u200B';
        internals.processField(false);
        expect(controller.getSnapshot().predictiveEchoText).toBe('');
        expect(internals.echo.suppressed).toBe(true);

        // 3. KeyBar Tab wipes buffer and suppresses subsequent typing (e.g. tabbing into password box).
        internals.echo.onSync(performance.now(), false);
        fakeField.value = '\u200Buser';
        internals.baseline = '\u200B';
        internals.processField(false);
        expect(controller.getSnapshot().predictiveEchoText).toBe('user');
        controller.pressKey('Tab');
        expect(controller.getSnapshot().predictiveEchoText).toBe('');
        expect(internals.echo.suppressed).toBe(true);

        // 4. KeyBar runCombo wipes buffer & suppresses echo.
        internals.echo.onSync(performance.now(), false);
        fakeField.value = '\u200Bab';
        internals.baseline = '\u200B';
        internals.processField(false);
        expect(controller.getSnapshot().predictiveEchoText).toBe('ab');
        controller.runCombo({ steps: [['Ctrl', 'c']] });
        expect(controller.getSnapshot().predictiveEchoText).toBe('');
        expect(internals.echo.suppressed).toBe(true);

        // 5. Click immediately publishes cleared predictiveEchoText.
        internals.echo.onSync(performance.now(), false);
        fakeField.value = '\u200Bxy';
        internals.baseline = '\u200B';
        internals.processField(false);
        expect(controller.getSnapshot().predictiveEchoText).toBe('xy');
        internals.sendMouse([
          { x: 10, y: 10, left: true, middle: false, right: false, up: false, down: false },
        ]);
        expect(controller.getSnapshot().predictiveEchoText).toBe('');

        // 6. TTL expiry publishes cleared predictiveEchoText via watchdog tick.
        internals.echo.onSync(performance.now(), false);
        fakeField.value = '\u200Bzz';
        internals.baseline = '\u200B';
        internals.processField(false);
        expect(controller.getSnapshot().predictiveEchoText).toBe('zz');
        internals.startGovernorWatchdog(() => true);
        vi.advanceTimersByTime(1750);
        expect(controller.getSnapshot().predictiveEchoText).toBe('');
        internals.stopGovernorWatchdog();

        // 7. Dedicated syncAckTimer flushes deferred SyncGovernor ACK within <=200ms (before 250ms watchdog).
        internals.governor.reset();
        internals.governor.onRttSample(400);
        internals.governor.setGestureActive(true, performance.now());
        const d = internals.governor.onSyncPresented(999, performance.now());
        expect(d.action).toBe('defer');
        if (d.action === 'defer') {
          expect(d.delayMs).toBeLessThanOrEqual(200);
          const sendAck = vi.fn();
          internals.pendingSyncAck = sendAck;
          internals.scheduleSyncAck(d.delayMs, () => true);
          vi.advanceTimersByTime(d.delayMs - 1);
          expect(sendAck).not.toHaveBeenCalled();
          vi.advanceTimersByTime(2);
          expect(sendAck).toHaveBeenCalledTimes(1);
        }
      } finally {
        vi.useRealTimers();
        g['document'] = prevDocument;
        g['requestAnimationFrame'] = prevRaf;
        g['cancelAnimationFrame'] = prevCaf;
      }
    });
  });
});
