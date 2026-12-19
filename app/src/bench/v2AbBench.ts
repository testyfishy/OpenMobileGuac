/**
 * Deterministic Isolated & Composite A/B Benchmark Suite for OpenMobileGuac v2 VNC Engine.
 *
 * Measures each optimization (Opt-1 through Opt-6) in strict isolation (`A = OFF` vs `B = ON`)
 * using symmetric ABBA interleaved rounds (`A, B, B, A, ...`) after JIT warmup, plus a full
 * end-to-end composite pipeline benchmark (`V1_BASELINE_FLAGS` vs `V2_CANDIDATE_FLAGS`) over
 * realistic synthetic VNC workloads:
 * - W1: High-motion VNC scroll / video burst (60 frames x 24 tiles, ~10 MB Base64 wire stream)
 * - W2: Dense IDE + emoji coalesced stream (100 frames x 12 tiles + copy/rect/cfill + UTF-16 emoji)
 * - W3: Native pinned-TLS bridge burst (80 frames x 20 small+large WebSocket frames)
 */

import Guacamole from '../vendor/guacamole-common-js/index.js';
import { createFastGuacParser, fastToInstruction } from '../core/transport/FastGuacParser.ts';
import { FastWebSocketTunnel, type WebSocketLike } from '../core/transport/FastWebSocketTunnel.ts';
import {
  NativeBridgeTunnel,
  NativeSocketHub,
  type GuacamoleProtocolDeps,
} from '../core/transport/NativeBridgeTunnel.ts';
import type { NativeSocketEvent, PinnedTlsPlugin } from '../core/tls/plugin.ts';
import { V1_BASELINE_FLAGS, V2_CANDIDATE_FLAGS, withV2FlagsAsync } from '../core/v2Flags.ts';
import { SyncGovernor } from '../session/network/SyncGovernor.ts';
import {
  base64ToBytesFast,
  base64ToBytesLegacy,
  base64ToBytesLut,
  bytesToBase64,
} from '../session/transfer/savedFiles.ts';
import {
  SafeDisplayAdapter,
  type CloseableImage,
  type DisplayLike,
  type ImageDecoderCtor,
  type LayerLike,
  type StreamLike,
} from '../ui/session/displayAdapter.ts';

export interface TimingStats {
  readonly rounds: number;
  readonly meanMs: number;
  readonly p50Ms: number;
  readonly p95Ms: number;
  readonly p99Ms: number;
  readonly minMs: number;
  readonly maxMs: number;
}

export interface AbExperimentResult {
  readonly id: string;
  readonly name: string;
  readonly workload: string;
  readonly baseline: TimingStats;
  readonly candidate: TimingStats;
  /** `baseline.meanMs / candidate.meanMs` (> 1.0 means candidate is faster). */
  readonly speedup: number;
  /** Positive percentage means candidate reduced wall time by this %. */
  readonly latencyReductionPct: number;
  readonly structuralCounters: Readonly<Record<string, string | number>>;
  readonly verdict: 'KEEP' | 'TUNE' | 'DROP';
}

export interface V2BenchmarkReport {
  readonly runtime: {
    readonly nodeVersion: string;
    readonly hasNativeFromBase64: boolean;
    readonly rounds: number;
    readonly warmupRounds: number;
  };
  readonly isolated: readonly AbExperimentResult[];
  readonly composite: readonly AbExperimentResult[];
}

// ---- Deterministic PRNG & VNC Workload Generators ----------------------------------------

function mulberry32(seed: number): () => number {
  let a = seed >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = Math.imul(a ^ (a >>> 15), 1 | a);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

function generateBase64Tiles(count: number, rawBytesPerTile: number, seed: number): string[] {
  const rand = mulberry32(seed);
  const tiles: string[] = [];
  for (let i = 0; i < count; i++) {
    const buf = new Uint8Array(rawBytesPerTile);
    for (let j = 0; j < rawBytesPerTile; j++) {
      buf[j] = (rand() * 256) | 0;
    }
    tiles.push(bytesToBase64(buf));
  }
  return tiles;
}

export interface SyntheticVncWorkload {
  readonly name: string;
  readonly frames: number;
  readonly tilesPerFrame: number;
  /** Individual WebSocket frames as sent by guacd / Guacamole server. */
  readonly wsFrames: readonly string[];
  /** Coalesced batches (1 batch per frame, with emoji metadata for W2). */
  readonly coalescedBatches: readonly string[];
  /** Raw Base64 tile payloads for isolated decode tests. */
  readonly base64Tiles: readonly string[];
  readonly totalWireBytes: number;
  readonly totalInstructions: number;
}

export function buildVncWorkload(opts: {
  readonly name: string;
  readonly frames: number;
  readonly tilesPerFrame: number;
  readonly rawTileBytes: number;
  readonly includeEmojiHeader: boolean;
  readonly seed: number;
}): SyntheticVncWorkload {
  // Reuse a 32-tile realistic pool (varied contents, fast deterministic generation).
  const pool = generateBase64Tiles(32, opts.rawTileBytes, opts.seed);
  const wsFrames: string[] = [];
  const coalescedBatches: string[] = [];
  const base64Tiles: string[] = [];
  let totalWireBytes = 0;
  let totalInstructions = 0;
  let streamId = 1;

  for (let f = 0; f < opts.frames; f++) {
    const frameParts: string[] = [];
    if (opts.includeEmojiHeader) {
      // Realistic IDE / browser window title containing astral Unicode emoji at start of batch.
      const titleInstr = fastToInstruction(['name', `VS Code — 🚀 OpenMobileGuac v2 (${f}) ✨`]);
      wsFrames.push(titleInstr);
      frameParts.push(titleInstr);
      totalInstructions++;
    }

    for (let t = 0; t < opts.tilesPerFrame; t++) {
      const b64 = pool[(f * opts.tilesPerFrame + t) & 31] ?? '';
      base64Tiles.push(b64);
      const x = (t % 8) * 160;
      const y = Math.floor(t / 8) * 120;
      const sid = String(streamId++);

      // guacd sends `img` (which triggers `setChannelMask(0, 12)` in Client.js), `blob`, `end`.
      const imgInstr = fastToInstruction(['img', sid, '12', '0', 'image/jpeg', x, y]);
      const blobInstr = fastToInstruction(['blob', sid, b64]);
      const endInstr = fastToInstruction(['end', sid]);
      wsFrames.push(imgInstr, blobInstr, endInstr);
      frameParts.push(imgInstr, blobInstr, endInstr);
      totalInstructions += 3;

      if (t % 4 === 0) {
        // Scroll copy + rect/cfill instructions typical of VNC CopyRect / Solid rects.
        const copyInstr = fastToInstruction([
          'copy',
          '0',
          '0',
          '64',
          '1280',
          '656',
          '12',
          '0',
          '0',
          '0',
        ]);
        const rectInstr = fastToInstruction(['rect', '0', x, y, 64, 32]);
        const fillInstr = fastToInstruction(['cfill', '12', '0', '30', '30', '34', '255']);
        wsFrames.push(copyInstr, rectInstr, fillInstr);
        frameParts.push(copyInstr, rectInstr, fillInstr);
        totalInstructions += 3;
      }
    }

    const syncInstr = fastToInstruction(['sync', String(1700000000000 + f * 16), '1']);
    wsFrames.push(syncInstr);
    frameParts.push(syncInstr);
    totalInstructions++;

    const batch = frameParts.join('');
    coalescedBatches.push(batch);
    totalWireBytes += batch.length;
  }

  return {
    name: opts.name,
    frames: opts.frames,
    tilesPerFrame: opts.tilesPerFrame,
    wsFrames,
    coalescedBatches,
    base64Tiles,
    totalWireBytes,
    totalInstructions,
  };
}

// ---- Statistical Interleaved ABBA Runner -------------------------------------------------

function percentile(sorted: readonly number[], p: number): number {
  if (sorted.length === 0) return 0;
  const idx = Math.min(sorted.length - 1, Math.max(0, Math.ceil((p / 100) * sorted.length) - 1));
  return sorted[idx] ?? 0;
}

function summarizeTimings(samples: readonly number[]): TimingStats {
  const sorted = [...samples].sort((a, b) => a - b);
  let sum = 0;
  for (const s of sorted) sum += s;
  return {
    rounds: sorted.length,
    meanMs: sorted.length > 0 ? sum / sorted.length : 0,
    p50Ms: percentile(sorted, 50),
    p95Ms: percentile(sorted, 95),
    p99Ms: percentile(sorted, 99),
    minMs: sorted[0] ?? 0,
    maxMs: sorted[sorted.length - 1] ?? 0,
  };
}

async function runInterleavedAb(opts: {
  readonly id: string;
  readonly name: string;
  readonly workload: string;
  readonly warmupRounds: number;
  readonly measuredRounds: number;
  readonly runA: () => Promise<void> | void;
  readonly runB: () => Promise<void> | void;
  readonly getCounters: () => Record<string, string | number>;
}): Promise<AbExperimentResult> {
  for (let w = 0; w < opts.warmupRounds; w++) {
    await opts.runA();
    await opts.runB();
  }

  const samplesA: number[] = [];
  const samplesB: number[] = [];

  for (let r = 0; r < opts.measuredRounds; r++) {
    // Symmetric ABBA alternation neutralizes CPU thermal/clock drift across rounds.
    const bFirst = (r & 1) === 1;
    if (bFirst) {
      const t0 = performance.now();
      await opts.runB();
      samplesB.push(performance.now() - t0);

      const t1 = performance.now();
      await opts.runA();
      samplesA.push(performance.now() - t1);
    } else {
      const t0 = performance.now();
      await opts.runA();
      samplesA.push(performance.now() - t0);

      const t1 = performance.now();
      await opts.runB();
      samplesB.push(performance.now() - t1);
    }
  }

  const baseline = summarizeTimings(samplesA);
  const candidate = summarizeTimings(samplesB);
  const speedup = candidate.meanMs > 0 ? baseline.meanMs / candidate.meanMs : 1;
  const latencyReductionPct =
    baseline.meanMs > 0 ? ((baseline.meanMs - candidate.meanMs) / baseline.meanMs) * 100 : 0;

  const verdict: 'KEEP' | 'TUNE' | 'DROP' =
    speedup >= 1.08 ? 'KEEP' : speedup >= 0.98 ? 'TUNE' : 'DROP';

  return {
    id: opts.id,
    name: opts.name,
    workload: opts.workload,
    baseline,
    candidate,
    speedup,
    latencyReductionPct,
    structuralCounters: opts.getCounters(),
    verdict,
  };
}

// ---- Shared Protocol Helpers & Realistic Emulators ---------------------------------------

const protocolDeps: GuacamoleProtocolDeps = {
  fromWebSocketCode: (code) => Guacamole.Status.Code.fromWebSocketCode(code),
  makeStatus: (code, message) => new Guacamole.Status(code, message),
};

function makeMockWebSocket(): {
  readonly socket: WebSocketLike;
  readonly sent: string[];
  emitOpen(): void;
  emitMessage(data: string): void;
} {
  const sent: string[] = [];
  const socket: WebSocketLike = {
    readyState: 1,
    binaryType: 'blob',
    onopen: null,
    onmessage: null,
    onclose: null,
    onerror: null,
    send(data: string) {
      sent.push(data);
    },
    close() {
      // no-op
    },
  };
  return {
    socket,
    sent,
    emitOpen: () => socket.onopen?.({}),
    emitMessage: (data: string) => socket.onmessage?.({ data }),
  };
}

/**
 * Mirrors vendored `Guacamole.Display`'s exact `Task` / `Frame` closure queue + `Layer`
 * composite-op counter so Opt-3 benchmarks reflect real DOM/JS closure overhead accurately.
 */
function makeRealisticDisplayEmulator(): {
  readonly display: DisplayLike;
  readonly layer: LayerLike;
  readonly stats: {
    displayTasksAllocated: number;
    displayFramesAllocated: number;
    layerDrawCalls: number;
    layerMaskWrites: number;
    layerCopyCalls: number;
    layerRectCalls: number;
    layerFillCalls: number;
  };
} {
  const stats = {
    displayTasksAllocated: 0,
    displayFramesAllocated: 0,
    layerDrawCalls: 0,
    layerMaskWrites: 0,
    layerCopyCalls: 0,
    layerRectCalls: 0,
    layerFillCalls: 0,
  };

  const layer: LayerLike = {
    width: 1920,
    height: 1080,
    x: 0,
    y: 0,
    drawImage: () => {
      stats.layerDrawCalls++;
    },
    setChannelMask: () => {
      stats.layerMaskWrites++;
    },
    copy: () => {
      stats.layerCopyCalls++;
    },
    rect: () => {
      stats.layerRectCalls++;
    },
    fillColor: () => {
      stats.layerFillCalls++;
    },
  };

  // Matches vendored Display.js Task + Frame closure allocation structure.
  let tasks: Array<{ execute: () => void; cancel: () => void }> = [];
  const scheduleTask = (fn: () => void) => {
    stats.displayTasksAllocated++;
    tasks.push({
      execute: () => fn(),
      cancel: () => undefined,
    });
  };

  const display: DisplayLike = {
    statisticWindow: 0,
    getDefaultLayer: () => layer,
    getWidth: () => 1920,
    getHeight: () => 1080,
    flatten: () => ({ width: 1920, height: 1080 }) as HTMLCanvasElement,
    drawStream: () => undefined,
    drawBlob: () => undefined,
    draw: () => undefined,
    drawImage: (l, x, y, image) => {
      scheduleTask(() => l.drawImage?.(x, y, image));
    },
    setChannelMask: (l: LayerLike, mask: number) => {
      scheduleTask(() => l.setChannelMask?.(mask));
    },
    copy: (
      src: LayerLike,
      sx: number,
      sy: number,
      sw: number,
      sh: number,
      dst: LayerLike,
      dx: number,
      dy: number,
    ) => {
      scheduleTask(() => dst.copy?.(src, sx, sy, sw, sh, dx, dy));
    },
    rect: (l: LayerLike, x: number, y: number, w: number, h: number) => {
      scheduleTask(() => l.rect?.(x, y, w, h));
    },
    fillColor: (l: LayerLike, r: number, g: number, b: number, a: number) => {
      scheduleTask(() => l.fillColor?.(r, g, b, a));
    },
    flush: (cb?: () => void) => {
      stats.displayFramesAllocated++;
      const frameTasks = tasks;
      tasks = [];
      const frame = {
        flush: () => {
          for (const t of frameTasks) t.execute();
          cb?.();
        },
        cancel: () => undefined,
      };
      frame.flush();
    },
    cancel: () => {
      tasks = [];
    },
  };

  return { display, layer, stats };
}

function makeBenchImageDecoderCtor(counters: {
  readableStreamsCreated: number;
  bufferSourceDecodes: number;
}): ImageDecoderCtor {
  return class BenchImageDecoder {
    constructor(init: { type: string; data: ReadableStream<Uint8Array> | BufferSource }) {
      if (init.data instanceof ReadableStream) {
        counters.readableStreamsCreated++;
      } else {
        counters.bufferSourceDecodes++;
      }
    }
    decode(): Promise<{ image: CloseableImage }> {
      const img: CloseableImage = {
        displayWidth: 160,
        displayHeight: 120,
        close: () => undefined,
      };
      return Promise.resolve({ image: img });
    }
    close(): void {
      // no-op
    }
  } as unknown as ImageDecoderCtor;
}

// ---- Isolated A/B Experiments (Opt-1 .. Opt-6) -------------------------------------------

function withMockBrowserGlobals<T>(
  wsCtor: typeof WebSocket,
  onSetTimeout: () => void,
  fn: () => T,
): T {
  const g = globalThis as unknown as {
    window?: Record<string, unknown>;
    WebSocket?: typeof WebSocket;
    setTimeout: typeof setTimeout;
    clearTimeout: typeof clearTimeout;
  };
  const origWindow = g.window;
  const origWebSocket = g.WebSocket;
  const origSetTimeout = g.setTimeout;
  const origClearTimeout = g.clearTimeout;

  const wrappedSetTimeout = ((...args: Parameters<typeof setTimeout>) => {
    onSetTimeout();
    return origSetTimeout(...args);
  }) as typeof setTimeout;

  g.WebSocket = wsCtor;
  g.setTimeout = wrappedSetTimeout;
  g.window = {
    ...(origWindow ?? {}),
    WebSocket: wsCtor,
    setTimeout: wrappedSetTimeout,
    clearTimeout: origClearTimeout,
    location: { protocol: 'http:', host: '127.0.0.1:8080', pathname: '/' },
  };

  try {
    return fn();
  } finally {
    g.setTimeout = origSetTimeout;
    g.clearTimeout = origClearTimeout;
    if (origWebSocket === undefined) delete g.WebSocket;
    else g.WebSocket = origWebSocket;
    if (origWindow === undefined) delete g.window;
    else g.window = origWindow;
  }
}

async function withMockBrowserGlobalsAsync<T>(
  wsCtor: typeof WebSocket,
  onSetTimeout: () => void,
  fn: () => Promise<T>,
): Promise<T> {
  const g = globalThis as unknown as {
    window?: Record<string, unknown>;
    WebSocket?: typeof WebSocket;
    setTimeout: typeof setTimeout;
    clearTimeout: typeof clearTimeout;
  };
  const origWindow = g.window;
  const origWebSocket = g.WebSocket;
  const origSetTimeout = g.setTimeout;
  const origClearTimeout = g.clearTimeout;

  const wrappedSetTimeout = ((...args: Parameters<typeof setTimeout>) => {
    onSetTimeout();
    return origSetTimeout(...args);
  }) as typeof setTimeout;

  g.WebSocket = wsCtor;
  g.setTimeout = wrappedSetTimeout;
  g.window = {
    ...(origWindow ?? {}),
    WebSocket: wsCtor,
    setTimeout: wrappedSetTimeout,
    clearTimeout: origClearTimeout,
    location: { protocol: 'http:', host: '127.0.0.1:8080', pathname: '/' },
  };

  try {
    return await fn();
  } finally {
    g.setTimeout = origSetTimeout;
    g.clearTimeout = origClearTimeout;
    if (origWebSocket === undefined) delete g.WebSocket;
    else g.WebSocket = origWebSocket;
    if (origWindow === undefined) delete g.window;
    else g.window = origWindow;
  }
}

async function benchOpt1(
  w1: SyntheticVncWorkload,
  warmupRounds: number,
  measuredRounds: number,
): Promise<AbExperimentResult> {
  let timersA = 0;
  let timersB = 0;
  let txFramesA = 0;
  let txFramesB = 0;
  let rxCountA = 0;
  let rxCountB = 0;

  const origSetTimeout = globalThis.setTimeout;
  const origClearTimeout = globalThis.clearTimeout;

  const runA = () => {
    let timers = 0;
    const mock = makeMockWebSocket();
    const FakeWsCtor = function FakeWs() {
      return mock.socket;
    } as unknown as typeof WebSocket;

    withMockBrowserGlobals(
      FakeWsCtor,
      () => {
        timers++;
      },
      () => {
        const tunnel = new Guacamole.WebSocketTunnel('ws://127.0.0.1:8080/websocket-tunnel');
        let count = 0;
        tunnel.oninstruction = () => {
          count++;
        };
        tunnel.connect('token=bench');
        mock.emitOpen();
        mock.emitMessage('0.,36.0a1b2c3d-0000-4000-8000-000000000000;');
        for (let i = 0; i < w1.wsFrames.length; i++) {
          mock.emitMessage(w1.wsFrames[i] ?? '');
          if ((i & 31) === 0) {
            // Burst of 3 same-tick outbound instructions (mouse + key down + key up).
            tunnel.sendMessage('mouse', i & 1023, (i * 3) & 511, 1);
            tunnel.sendMessage('key', 65, 1);
            tunnel.sendMessage('key', 65, 0);
          }
        }
        tunnel.disconnect();
        timersA = timers;
        txFramesA = mock.sent.length;
        rxCountA = count;
      },
    );
  };

  const runB = async () => {
    let timers = 0;
    const mock = makeMockWebSocket();
    globalThis.setTimeout = ((...args: Parameters<typeof setTimeout>) => {
      timers++;
      return origSetTimeout(...args);
    }) as typeof setTimeout;

    try {
      const tunnel = new FastWebSocketTunnel({
        url: 'ws://127.0.0.1:8080/websocket-tunnel',
        deps: protocolDeps,
        coalesceOutbound: true,
        createSocket: () => mock.socket,
      });
      let count = 0;
      tunnel.oninstruction = () => {
        count++;
      };
      tunnel.connect('token=bench');
      mock.emitOpen();
      mock.emitMessage('0.,36.0a1b2c3d-0000-4000-8000-000000000000;');
      for (let i = 0; i < w1.wsFrames.length; i++) {
        mock.emitMessage(w1.wsFrames[i] ?? '');
        if ((i & 31) === 0) {
          tunnel.sendMessage('mouse', i & 1023, (i * 3) & 511, 1);
          tunnel.sendMessage('key', 65, 1);
          tunnel.sendMessage('key', 65, 0);
        }
      }
      await Promise.resolve();
      tunnel.disconnect();
      timersB = timers;
      txFramesB = mock.sent.length;
      rxCountB = count;
    } finally {
      globalThis.setTimeout = origSetTimeout;
      globalThis.clearTimeout = origClearTimeout;
    }
  };

  return runInterleavedAb({
    id: 'Opt-1',
    name: 'FastWebSocketTunnel (FastGuacParser + 1 watchdog + TX coalescing)',
    workload: `${w1.name} (${w1.wsFrames.length} WS frames, ${(w1.totalWireBytes / 1024 / 1024).toFixed(2)} MB)`,
    warmupRounds,
    measuredRounds,
    runA,
    runB,
    getCounters: () => ({
      rxInstructionsParity: `${rxCountA} vs ${rxCountB}`,
      setTimeoutCalls: `${timersA} -> ${timersB} (-${timersA > 0 ? (((timersA - timersB) / timersA) * 100).toFixed(1) : '0'}%)`,
      outboundWsFrames: `${txFramesA} -> ${txFramesB}`,
    }),
  });
}

async function benchOpt2(
  w1: SyntheticVncWorkload,
  warmupRounds: number,
  measuredRounds: number,
): Promise<AbExperimentResult> {
  let bytesA = 0;
  let bytesB = 0;
  let lutMeanMs = 0;

  const hasNative =
    typeof (Uint8Array as unknown as { fromBase64?: unknown }).fromBase64 === 'function';

  // Quick calibration of LUT fallback vs native so report shows both numbers transparently.
  const tLut0 = performance.now();
  for (const tile of w1.base64Tiles) base64ToBytesLut(tile);
  lutMeanMs = performance.now() - tLut0;

  return runInterleavedAb({
    id: 'Opt-2',
    name: `Fast Base64 Decode (${hasNative ? 'Uint8Array.fromBase64' : '256-entry Int8Array LUT'})`,
    workload: `${w1.base64Tiles.length} VNC tile payloads (~${((w1.base64Tiles.length * 4608) / 1024 / 1024).toFixed(2)} MB decoded)`,
    warmupRounds,
    measuredRounds,
    runA: () => {
      let total = 0;
      for (const tile of w1.base64Tiles) total += base64ToBytesLegacy(tile).byteLength;
      bytesA = total;
    },
    runB: () => {
      let total = 0;
      for (const tile of w1.base64Tiles) total += base64ToBytesFast(tile).byteLength;
      bytesB = total;
    },
    getCounters: () => ({
      decodedBytesParity: `${bytesA} vs ${bytesB}`,
      activeImplementation: hasNative ? 'native Uint8Array.fromBase64' : 'Int8Array LUT',
      lutFallbackSinglePassMs: Number(lutMeanMs.toFixed(2)),
    }),
  });
}

async function benchOpt3(
  w1: SyntheticVncWorkload,
  warmupRounds: number,
  measuredRounds: number,
): Promise<AbExperimentResult> {
  let tasksA = 0;
  let tasksB = 0;
  let masksWrittenA = 0;
  let masksWrittenB = 0;
  let masksSkippedB = 0;
  let streamsA = 0;
  let streamsB = 0;
  let directFlushesB = 0;

  const runVariant = async (directLayerFlush: boolean) => {
    const emu = makeRealisticDisplayEmulator();
    const decCounters = { readableStreamsCreated: 0, bufferSourceDecodes: 0 };
    const adapter = new SafeDisplayAdapter(emu.display, {
      directLayerFlush,
      imageDecoderCtor: makeBenchImageDecoderCtor(decCounters),
    });

    // Keep Base64 decode identical (fast) so Opt-3 isolates purely Display/Layer/ReadableStream wins.
    const smallB64 = w1.base64Tiles[0]?.slice(0, 64) ?? 'AAAA';
    let tileIdx = 0;
    for (let f = 0; f < w1.frames; f++) {
      for (let t = 0; t < w1.tilesPerFrame; t++) {
        (emu.display['setChannelMask'] as (l: LayerLike, m: number) => void)(emu.layer, 12);
        const stream: StreamLike = { onblob: null, onend: null };
        emu.display.drawStream(
          emu.layer,
          (t % 8) * 160,
          Math.floor(t / 8) * 120,
          stream,
          'image/jpeg',
        );
        stream.onblob?.(smallB64);
        stream.onend?.();
        if (t % 4 === 0) {
          (emu.display['copy'] as (...a: unknown[]) => void)(
            emu.layer,
            0,
            64,
            1280,
            656,
            emu.layer,
            0,
            0,
          );
          (emu.display['rect'] as (...a: unknown[]) => void)(emu.layer, 0, 0, 64, 32);
          (emu.display['fillColor'] as (...a: unknown[]) => void)(emu.layer, 30, 30, 34, 255);
        }
        tileIdx++;
      }
      emu.display.flush(() => undefined, 1700000000000 + f * 16, 1);
    }
    // Drain async ImageDecoder microtasks.
    await new Promise((r) => setTimeout(r, 0));
    adapter.dispose();

    if (!directLayerFlush) {
      tasksA = emu.stats.displayTasksAllocated + emu.stats.displayFramesAllocated;
      masksWrittenA = emu.stats.layerMaskWrites;
      streamsA = decCounters.readableStreamsCreated;
    } else {
      tasksB = emu.stats.displayTasksAllocated + emu.stats.displayFramesAllocated;
      masksWrittenB = emu.stats.layerMaskWrites;
      masksSkippedB = adapter.skippedChannelMasks;
      streamsB = decCounters.readableStreamsCreated;
      directFlushesB = adapter.directLayerFlushes;
    }
    void tileIdx;
  };

  return runInterleavedAb({
    id: 'Opt-3',
    name: 'Direct Layer Flush + channelMask Cache + BufferSource ImageDecoder',
    workload: `${w1.frames} frames x ${w1.tilesPerFrame} tiles (${w1.frames * w1.tilesPerFrame} tiles)`,
    warmupRounds,
    measuredRounds,
    runA: () => runVariant(false),
    runB: () => runVariant(true),
    getCounters: () => ({
      displayQueueTasksAndFrames: `${tasksA} -> ${tasksB}`,
      layerChannelMaskWrites: `${masksWrittenA} -> ${masksWrittenB} (skipped ${masksSkippedB})`,
      readableStreamsAllocated: `${streamsA} -> ${streamsB}`,
      directLayerFlushes: directFlushesB,
    }),
  });
}

async function benchOpt4(
  w1: SyntheticVncWorkload,
  warmupRounds: number,
  measuredRounds: number,
): Promise<AbExperimentResult> {
  const INSTRUCTIONS = 24_000;
  const FRAMES = 200;
  let perfCallsA = 0;
  let perfCallsB = 0;
  let livenessAllocsA = 0;
  let livenessAllocsB = 0;
  let statsRecomputesA = 0;
  let statsRecomputesB = 0;

  // Synthetic realistic instruction args matching guacd traffic.
  const blobArgs = ['1', 'A'.repeat(120)];
  const syncArgs = ['1700000000000', '1'];

  const runA = () => {
    const gov = new SyncGovernor();
    const stats = { rxBytes: 0, rxInstr: 0 };
    const timingWindow: Array<{ ts: number; dur: number; frames: number }> = [];
    let perfCalls = 0;
    let allocs = 0;
    let statsCalc = 0;
    const cursorStyle = { transform: '', webkitTransform: '', left: '', top: '' };

    for (let i = 0; i < INSTRUCTIONS; i++) {
      const isSync = i % 120 === 119;
      const opcode = isSync ? 'sync' : 'blob';
      const args = isSync ? syncArgs : blobArgs;

      // v1 countTraffic: 2 clock calls + allocating `{ liveness }` on every single instruction.
      const nowPerf = performance.now();
      const nowWall = Date.now();
      perfCalls += 2;
      void nowWall;
      const res = gov.onInboundActivity(nowPerf);
      void res.liveness;
      allocs++;
      stats.rxInstr++;
      let n = opcode.length + 3;
      for (const a of args) n += a.length + 3;
      stats.rxBytes += n;

      if (isSync) {
        // v1 Display.statisticWindow = 5000: splice + 2x reduce + new Statistics on every frame.
        timingWindow.push({ ts: nowPerf, dur: 16, frames: 1 });
        while (timingWindow.length > 60) timingWindow.splice(0, 1);
        const totalDur = timingWindow.reduce((s, x) => s + x.dur, 0);
        const totalFrames = timingWindow.reduce((s, x) => s + x.frames, 0);
        void { serverFps: totalFrames / Math.max(1, totalDur), clientFps: 60 };
        statsCalc++;
        // v1 attached cursor layer CSS transform mutation.
        cursorStyle.transform = `translate(${i & 1023}px, ${(i * 2) & 511}px)`;
        cursorStyle.webkitTransform = cursorStyle.transform;
      }
    }
    perfCallsA = perfCalls;
    livenessAllocsA = allocs;
    statsRecomputesA = statsCalc;
  };

  const runB = () => {
    const gov = new SyncGovernor();
    const stats = { rxBytes: 0, rxInstr: 0 };
    let perfCalls = 0;
    let batchTick = 0;

    for (let i = 0; i < INSTRUCTIONS; i++) {
      const isSync = i % 120 === 119;
      const opcode = isSync ? 'sync' : 'blob';
      const args = isSync ? syncArgs : blobArgs;

      // v2 Opt-4: sample clock once every 16 instructions or on `sync` + zero-alloc markInboundActivity.
      if ((batchTick & 15) === 0 || isSync) {
        const nowPerf = performance.now();
        const nowWall = Date.now();
        perfCalls += 2;
        void nowWall;
        gov.markInboundActivity(nowPerf);
      }
      batchTick++;
      stats.rxInstr++;
      let n = opcode.length + 3;
      for (const a of args) n += a.length + 3;
      stats.rxBytes += n;
      // Display.statisticWindow = 0 while InfoSheet closed + cursor detached via showCursor(false).
    }
    perfCallsB = perfCalls;
    livenessAllocsB = 0;
    statsRecomputesB = 0;
  };

  void w1;
  return runInterleavedAb({
    id: 'Opt-4',
    name: 'Zero-Thrash Hot Path (batched clock + zero-alloc governor + lazy stats + detached cursor)',
    workload: `${INSTRUCTIONS} VNC instructions / ${FRAMES} frames`,
    warmupRounds,
    measuredRounds,
    runA,
    runB,
    getCounters: () => ({
      clockSyscalls: `${perfCallsA} -> ${perfCallsB} (-${(((perfCallsA - perfCallsB) / perfCallsA) * 100).toFixed(1)}%)`,
      livenessObjectsAllocated: `${livenessAllocsA} -> ${livenessAllocsB}`,
      idleDisplayStatsRecomputes: `${statsRecomputesA} -> ${statsRecomputesB}`,
    }),
  });
}

async function benchOpt5(
  w2: SyntheticVncWorkload,
  warmupRounds: number,
  measuredRounds: number,
): Promise<AbExperimentResult> {
  let instrA = 0;
  let instrB = 0;

  return runInterleavedAb({
    id: 'Opt-5',
    name: 'FastGuacParser Lazy Next-Surrogate Cursor (ASCII blob O(1) immunity in emoji batches)',
    workload: `${w2.name} (${w2.coalescedBatches.length} emoji-mixed batches, ${(w2.totalWireBytes / 1024 / 1024).toFixed(2)} MB)`,
    warmupRounds,
    measuredRounds,
    runA: () => {
      const p = createFastGuacParser({ asciiBlobFastPath: false });
      let c = 0;
      p.oninstruction = () => {
        c++;
      };
      for (const batch of w2.coalescedBatches) p.receive(batch);
      instrA = c;
    },
    runB: () => {
      const p = createFastGuacParser({ asciiBlobFastPath: true });
      let c = 0;
      p.oninstruction = () => {
        c++;
      };
      for (const batch of w2.coalescedBatches) p.receive(batch);
      instrB = c;
    },
    getCounters: () => ({
      parsedInstructionsParity: `${instrA} vs ${instrB}`,
      emojiBatchesParsed: w2.coalescedBatches.length,
    }),
  });
}

async function benchOpt6(
  w3: SyntheticVncWorkload,
  warmupRounds: number,
  measuredRounds: number,
): Promise<AbExperimentResult> {
  let ipcCountA = 0;
  let ipcCountB = 0;
  let maxBatchBytesA = 0;
  let maxBatchBytesB = 0;
  let timersA = 0;
  let timersB = 0;
  let instrA = 0;
  let instrB = 0;

  const origSetTimeout = globalThis.setTimeout;

  const makeMockPlugin = (eventsOut: {
    listener: ((e: NativeSocketEvent) => void) | null;
  }): PinnedTlsPlugin =>
    ({
      inspect: async () => ({ der: '' }),
      request: async () => ({ status: 200, headers: {}, data: '' }),
      systemRequest: async () => ({ status: 200, headers: {}, data: '' }),
      openSocket: async () => undefined,
      send: async () => undefined,
      ack: async () => undefined,
      closeSocket: async () => undefined,
      addListener: async (_name, listener) => {
        eventsOut.listener = listener;
        return { remove: async () => undefined };
      },
    }) as PinnedTlsPlugin;

  const runVariant = async (coalesced: boolean) => {
    let timers = 0;
    let ipcCalls = 0;
    let maxBatch = 0;
    const holder: { listener: ((e: NativeSocketEvent) => void) | null } = { listener: null };
    const plugin = makeMockPlugin(holder);
    const hub = new NativeSocketHub(plugin);
    const tunnel = new NativeBridgeTunnel({
      hub,
      deps: protocolDeps,
      url: 'wss://127.0.0.1:8443/websocket-tunnel',
      pins: ['0'.repeat(64)],
      coalesceOutbound: coalesced,
      useWatchdogTimer: coalesced,
    });

    let rxInstr = 0;
    tunnel.oninstruction = () => {
      rxInstr++;
    };

    globalThis.setTimeout = ((...args: Parameters<typeof setTimeout>) => {
      timers++;
      return origSetTimeout(...args);
    }) as typeof setTimeout;

    try {
      tunnel.connect('token=bench');
      await Promise.resolve();
      const id = 't1-bench';
      // Grab actual socket id via attach order: NativeSocketHub has single handler.
      const anyHub = hub as unknown as { handlers: Map<string, (e: NativeSocketEvent) => void> };
      const activeId = [...anyHub.handlers.keys()][0] ?? id;
      const emit = (ev: NativeSocketEvent) => {
        ipcCalls++;
        // Model Capacitor bridge JSON marshaling cost accurately (native -> WKWebView JSON stringify/parse).
        const wireJson = JSON.stringify(ev);
        if (wireJson.length > maxBatch) maxBatch = wireJson.length;
        const parsed = JSON.parse(wireJson) as NativeSocketEvent;
        holder.listener?.(parsed);
      };

      emit({ id: activeId, type: 'open', protocol: 'guacamole' });
      emit({
        id: activeId,
        type: 'messages',
        messages: ['0.,36.0a1b2c3d-0000-4000-8000-000000000000;'],
      });

      if (!coalesced) {
        // v1 native behavior: idle socket flushes EVERY small WS frame individually in a `messages[]` array.
        for (const frame of w3.wsFrames) {
          emit({ id: activeId, type: 'messages', messages: [frame] });
        }
      } else {
        // v2 Opt-6 native behavior: 1.5 ms / 64 KB / `4.sync,` micro-batch coalesced into 1 `payload` string <= 256 KB.
        const MAX_DELIVER = 256 * 1024;
        const FLUSH_BYTES = 64 * 1024;
        const pending: string[] = [];
        let pendingBytes = 0;
        const flush = () => {
          while (pending.length > 0) {
            let take = 0;
            let bytes = 0;
            while (take < pending.length) {
              const len = (pending[take] ?? '').length;
              if (take > 0 && bytes + len > MAX_DELIVER) break;
              bytes += len;
              take++;
            }
            const chunk = pending.splice(0, take);
            pendingBytes = Math.max(0, pendingBytes - bytes);
            emit({
              id: activeId,
              type: 'messages',
              payload: chunk.length === 1 ? (chunk[0] ?? '') : chunk.join(''),
            });
          }
        };
        for (const frame of w3.wsFrames) {
          pending.push(frame);
          pendingBytes += frame.length;
          if (pendingBytes >= FLUSH_BYTES || frame.includes('4.sync,')) {
            flush();
          }
        }
        flush();
      }

      tunnel.disconnect();
      if (!coalesced) {
        ipcCountA = ipcCalls;
        maxBatchBytesA = maxBatch;
        timersA = timers;
        instrA = rxInstr;
      } else {
        ipcCountB = ipcCalls;
        maxBatchBytesB = maxBatch;
        timersB = timers;
        instrB = rxInstr;
      }
    } finally {
      globalThis.setTimeout = origSetTimeout;
    }
  };

  return runInterleavedAb({
    id: 'Opt-6',
    name: 'Native Bridge Coalescing (single payload string + 256 KB cap + watchdog timer)',
    workload: `${w3.name} (${w3.wsFrames.length} native WS frames across JSON bridge)`,
    warmupRounds,
    measuredRounds,
    runA: () => runVariant(false),
    runB: () => runVariant(true),
    getCounters: () => ({
      parsedInstructionsParity: `${instrA} vs ${instrB}`,
      bridgeIpcCrossings: `${ipcCountA} -> ${ipcCountB} (-${(((ipcCountA - ipcCountB) / ipcCountA) * 100).toFixed(1)}%)`,
      setTimeoutCalls: `${timersA} -> ${timersB}`,
      maxBridgePayloadBytes: `${maxBatchBytesA} -> ${maxBatchBytesB} (cap <= 262144)`,
    }),
  });
}

// ---- Composite End-to-End Pipeline A/B Benchmark -----------------------------------------

async function benchComposite(
  workload: SyntheticVncWorkload,
  id: string,
  useCoalescedBatches: boolean,
  warmupRounds: number,
  measuredRounds: number,
): Promise<AbExperimentResult> {
  const origSetTimeout = globalThis.setTimeout;

  const counters = {
    timersA: 0,
    timersB: 0,
    displayTasksA: 0,
    displayTasksB: 0,
    masksWrittenA: 0,
    masksWrittenB: 0,
    readableStreamsA: 0,
    readableStreamsB: 0,
    txFramesA: 0,
    txFramesB: 0,
    framesFlushedA: 0,
    framesFlushedB: 0,
    decodedTilesA: 0,
    decodedTilesB: 0,
  };

  const runFullPipeline = async (v2: boolean) => {
    await withV2FlagsAsync(v2 ? V2_CANDIDATE_FLAGS : V1_BASELINE_FLAGS, async () => {
      let timers = 0;
      const mockWs = makeMockWebSocket();
      const FakeWsCtor = function FakeWs() {
        return mockWs.socket;
      } as unknown as typeof WebSocket;

      const emu = makeRealisticDisplayEmulator();
      const decCounters = { readableStreamsCreated: 0, bufferSourceDecodes: 0 };
      const gov = new SyncGovernor();
      const adapter = new SafeDisplayAdapter(emu.display, {
        directLayerFlush: v2,
        earlySyncPipeline: true,
        imageDecoderCtor: makeBenchImageDecoderCtor(decCounters),
        onFrameFlushed: () => {
          if (v2) counters.framesFlushedB++;
          else counters.framesFlushedA++;
        },
        onSyncReady: (sendAck, ts) => {
          const dec = gov.onSyncPresented(ts, performance.now());
          if (dec.action === 'ack_now') sendAck();
        },
      });

      const streams = new Map<string, StreamLike>();
      let batchTick = 0;
      let rxBytes = 0;
      let activeTunnel: { sendMessage(...elements: unknown[]): void } | null = null;

      const handleInstruction = (opcode: string, args: string[]) => {
        if (v2) {
          if ((batchTick & 15) === 0 || opcode === 'sync') {
            gov.markInboundActivity(performance.now());
          }
          batchTick++;
        } else {
          void Date.now();
          gov.onInboundActivity(performance.now());
        }
        let n = opcode.length + 3;
        for (const a of args) n += a.length + 3;
        rxBytes += n;

        if (opcode === 'img') {
          const sid = args[0] ?? '';
          const mask = Number(args[1] ?? 12);
          const mime = args[3] ?? 'image/jpeg';
          const x = Number(args[4] ?? 0);
          const y = Number(args[5] ?? 0);
          (emu.display['setChannelMask'] as (l: LayerLike, m: number) => void)(emu.layer, mask);
          const stream: StreamLike = { onblob: null, onend: null };
          streams.set(sid, stream);
          emu.display.drawStream(emu.layer, x, y, stream, mime);
        } else if (opcode === 'blob') {
          const s = streams.get(args[0] ?? '');
          s?.onblob?.(args[1] ?? '');
        } else if (opcode === 'end') {
          const sid = args[0] ?? '';
          const s = streams.get(sid);
          streams.delete(sid);
          s?.onend?.();
        } else if (opcode === 'copy') {
          (emu.display['copy'] as (...a: unknown[]) => void)(
            emu.layer,
            Number(args[1]),
            Number(args[2]),
            Number(args[3]),
            Number(args[4]),
            emu.layer,
            Number(args[7]),
            Number(args[8]),
          );
        } else if (opcode === 'rect') {
          (emu.display['rect'] as (...a: unknown[]) => void)(
            emu.layer,
            Number(args[1]),
            Number(args[2]),
            Number(args[3]),
            Number(args[4]),
          );
        } else if (opcode === 'cfill') {
          (emu.display['fillColor'] as (...a: unknown[]) => void)(
            emu.layer,
            Number(args[2]),
            Number(args[3]),
            Number(args[4]),
            Number(args[5]),
          );
        } else if (opcode === 'sync') {
          const ts = Number(args[0] ?? 0);
          emu.display.flush(
            () => {
              activeTunnel?.sendMessage('sync', ts);
            },
            ts,
            Number(args[1] ?? 1),
          );
        }
      };

      await withMockBrowserGlobalsAsync(
        FakeWsCtor,
        () => {
          timers++;
        },
        async () => {
          const tunnel = v2
            ? new FastWebSocketTunnel({
                url: 'ws://127.0.0.1:8080/websocket-tunnel',
                deps: protocolDeps,
                coalesceOutbound: true,
                createSocket: () => mockWs.socket,
              })
            : new Guacamole.WebSocketTunnel('ws://127.0.0.1:8080/websocket-tunnel');

          activeTunnel = tunnel;
          tunnel.oninstruction = handleInstruction;
          tunnel.connect('token=bench');
          mockWs.emitOpen();
          mockWs.emitMessage('0.,36.0a1b2c3d-0000-4000-8000-000000000000;');

          if (v2) counters.framesFlushedB = 0;
          else counters.framesFlushedA = 0;

          const wireInputs = useCoalescedBatches ? workload.coalescedBatches : workload.wsFrames;
          for (let i = 0; i < wireInputs.length; i++) {
            mockWs.emitMessage(wireInputs[i] ?? '');
            if ((i & 31) === 0) {
              tunnel.sendMessage('mouse', i & 1023, (i * 2) & 511, 0);
              tunnel.sendMessage('key', 65, 1);
              tunnel.sendMessage('key', 65, 0);
            }
          }
          await new Promise((r) => origSetTimeout(r, 0));
          tunnel.disconnect();
          adapter.dispose();

          if (!v2) {
            counters.timersA = timers;
            counters.displayTasksA =
              emu.stats.displayTasksAllocated + emu.stats.displayFramesAllocated;
            counters.masksWrittenA = emu.stats.layerMaskWrites;
            counters.readableStreamsA = decCounters.readableStreamsCreated;
            counters.txFramesA = mockWs.sent.length;
            counters.decodedTilesA = adapter.decodedFrames;
          } else {
            counters.timersB = timers;
            counters.displayTasksB =
              emu.stats.displayTasksAllocated + emu.stats.displayFramesAllocated;
            counters.masksWrittenB = emu.stats.layerMaskWrites;
            counters.readableStreamsB = decCounters.readableStreamsCreated;
            counters.txFramesB = mockWs.sent.length;
            counters.decodedTilesB = adapter.decodedFrames;
          }
          void rxBytes;
        },
      );
    });
  };

  return runInterleavedAb({
    id,
    name: `Composite End-to-End VNC Pipeline (v1.2.1 vs v2) — ${workload.name}`,
    workload: `${workload.frames} frames, ${workload.base64Tiles.length} tiles, ${(workload.totalWireBytes / 1024 / 1024).toFixed(2)} MB wire`,
    warmupRounds,
    measuredRounds,
    runA: () => runFullPipeline(false),
    runB: () => runFullPipeline(true),
    getCounters: () => ({
      framesFlushedParity: `${counters.framesFlushedA} vs ${counters.framesFlushedB}`,
      decodedTilesParity: `${counters.decodedTilesA} vs ${counters.decodedTilesB}`,
      setTimeoutCalls: `${counters.timersA} -> ${counters.timersB}`,
      displayTasksAndFrames: `${counters.displayTasksA} -> ${counters.displayTasksB}`,
      channelMaskWrites: `${counters.masksWrittenA} -> ${counters.masksWrittenB}`,
      readableStreams: `${counters.readableStreamsA} -> ${counters.readableStreamsB}`,
      outboundWsFrames: `${counters.txFramesA} -> ${counters.txFramesB}`,
    }),
  });
}

// ---- Main Suite Entrypoint & Markdown Formatter ------------------------------------------

export async function runV2AbBenchmarkSuite(options?: {
  readonly warmupRounds?: number;
  readonly measuredRounds?: number;
  readonly scale?: 'fast' | 'full';
}): Promise<V2BenchmarkReport> {
  const scale = options?.scale ?? 'full';
  const warmupRounds = options?.warmupRounds ?? (scale === 'fast' ? 1 : 3);
  const measuredRounds = options?.measuredRounds ?? (scale === 'fast' ? 5 : 15);

  const w1 = buildVncWorkload({
    name: 'W1 High-Motion VNC Scroll/Video',
    frames: scale === 'fast' ? 20 : 60,
    tilesPerFrame: scale === 'fast' ? 12 : 24,
    rawTileBytes: 4608, // ~6 KB Base64 chunk (guacd standard 6048-byte blob chunk)
    includeEmojiHeader: false,
    seed: 0x20261218,
  });

  const w2 = buildVncWorkload({
    name: 'W2 IDE + Emoji Coalesced Stream',
    frames: scale === 'fast' ? 25 : 80,
    tilesPerFrame: scale === 'fast' ? 8 : 12,
    rawTileBytes: 4608,
    includeEmojiHeader: true,
    seed: 0x2026cafe,
  });

  const w3 = buildVncWorkload({
    name: 'W3 Native Pinned-TLS Bridge Burst',
    frames: scale === 'fast' ? 20 : 60,
    tilesPerFrame: scale === 'fast' ? 8 : 16,
    rawTileBytes: 3072,
    includeEmojiHeader: false,
    seed: 0x2026beef,
  });

  const isolated: AbExperimentResult[] = [
    await benchOpt1(w1, warmupRounds, measuredRounds),
    await benchOpt2(w1, warmupRounds, measuredRounds),
    await benchOpt3(w1, warmupRounds, measuredRounds),
    await benchOpt4(w1, warmupRounds, measuredRounds),
    await benchOpt5(w2, warmupRounds, measuredRounds),
    await benchOpt6(w3, warmupRounds, measuredRounds),
  ];

  const composite: AbExperimentResult[] = [
    await benchComposite(w1, 'Composite-W1', false, warmupRounds, measuredRounds),
    await benchComposite(w2, 'Composite-W2', true, warmupRounds, measuredRounds),
  ];

  const nodeProcess = (globalThis as { process?: { readonly version?: string } }).process;
  return {
    runtime: {
      nodeVersion: nodeProcess?.version ?? 'browser',
      hasNativeFromBase64:
        typeof (Uint8Array as unknown as { fromBase64?: unknown }).fromBase64 === 'function',
      rounds: measuredRounds,
      warmupRounds,
    },
    isolated,
    composite,
  };
}

export function formatAbReportMarkdown(report: V2BenchmarkReport): string {
  const lines: string[] = [];
  lines.push(
    `Runtime: Node ${report.runtime.nodeVersion} | Uint8Array.fromBase64: ${report.runtime.hasNativeFromBase64 ? 'YES (native SIMD)' : 'NO (Int8Array LUT)'} | Rounds: ${report.runtime.rounds} interleaved ABBA (warmup: ${report.runtime.warmupRounds})`,
  );
  lines.push('');
  lines.push('### Isolated Optimization A/B Results (A = v1.2.1 OFF, B = v2 ON)');
  lines.push('');
  lines.push(
    '| ID | Optimization | A Mean (ms) | B Mean (ms) | A p95 (ms) | B p95 (ms) | Speedup | Time Saved | Verdict |',
  );
  lines.push('|---|---|---:|---:|---:|---:|---:|---:|---|');
  for (const r of report.isolated) {
    lines.push(
      `| ${r.id} | ${r.name} | ${r.baseline.meanMs.toFixed(2)} | ${r.candidate.meanMs.toFixed(2)} | ${r.baseline.p95Ms.toFixed(2)} | ${r.candidate.p95Ms.toFixed(2)} | **${r.speedup.toFixed(2)}x** | ${r.latencyReductionPct >= 0 ? '-' : '+'}${Math.abs(r.latencyReductionPct).toFixed(1)}% | **${r.verdict}** |`,
    );
  }
  lines.push('');
  lines.push('### Composite End-to-End VNC Pipeline A/B Results');
  lines.push('');
  lines.push(
    '| ID | Workload | A Mean (ms) | B Mean (ms) | A p95 (ms) | B p95 (ms) | Speedup | Time Saved | Verdict |',
  );
  lines.push('|---|---|---:|---:|---:|---:|---:|---:|---|');
  for (const r of report.composite) {
    lines.push(
      `| ${r.id} | ${r.workload} | ${r.baseline.meanMs.toFixed(2)} | ${r.candidate.meanMs.toFixed(2)} | ${r.baseline.p95Ms.toFixed(2)} | ${r.candidate.p95Ms.toFixed(2)} | **${r.speedup.toFixed(2)}x** | ${r.latencyReductionPct >= 0 ? '-' : '+'}${Math.abs(r.latencyReductionPct).toFixed(1)}% | **${r.verdict}** |`,
    );
  }
  lines.push('');
  lines.push('### Structural Resource Counters');
  for (const r of [...report.isolated, ...report.composite]) {
    const pairs = Object.entries(r.structuralCounters)
      .map(([k, v]) => `${k}=${String(v)}`)
      .join(' | ');
    lines.push(`- **${r.id}**: ${pairs}`);
  }
  return lines.join('\n');
}
