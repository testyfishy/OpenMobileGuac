/**
 * OpenMobileGuac v2.4 Direct VNC Engine Verification & A/B Suite:
 * - Feature flags (`directWorkerLoopback`, `offscreenWorkerCanvas`, `fastFlatZlib`)
 * - Opt-11: `FastZlibInflater` bit-exact parity vs `node:zlib` & `LegacyZlibInflater`,
 *   32 KiB sliding-window boundary wrapping, RLE / overlapping / copyWithin paths, `reset()`,
 *   and malformed input error handling
 * - Opt-9: Direct-to-worker loopback binary WebSocket (`connectLoopback`, microtask outbound
 *   coalescing, connect timeout -> `loopbackFailed` -> `ackTcp` fallback, VeNCrypt STARTTLS
 *   over live loopback, and clean close handling)
 * - Opt-10: `OffscreenCanvas` direct worker painting (`fill`, `copy`, `raw`, `bitmap` + zero
 *   GPU texture leaks, `desktopSize`, `cursor`, `captureSnapshot`, `captureDisplayCanvas`
 *   safety, and fallback when worker unavailable)
 * - Full v2.4 A/B Benchmark Suite (`npm run bench:v24`)
 */

import { afterEach, describe, expect, it, vi } from 'vitest';
import type { PluginListenerHandle } from '@capacitor/core';
import type { NativeTcpEvent, OpenTcpResult, PinnedTlsPlugin } from '../tls/plugin.ts';
import { TunnelState } from '../transport/TunnelLike.ts';
import { resetV2Flags, setV2Flags, V1_BASELINE_FLAGS, V2_CANDIDATE_FLAGS } from '../v2Flags.ts';
import { bytesToBase64 } from '../../session/transfer/savedFiles.ts';
import {
  captureDisplayCanvas,
  SafeDisplayAdapter,
  type DisplayLike,
  type LayerLike,
} from '../../ui/session/displayAdapter.ts';
import { DirectVncTunnel } from './DirectVncTunnel.ts';
import { RFB_ENCODING, RFB_SECURITY, VENCRYPT_SUBTYPE } from './RfbProtocol.ts';
import { RfbWorkerClient, type RfbWorkerLike } from './RfbWorkerClient.ts';
import {
  attachRfbWorkerScope,
  type AttachRfbWorkerOptions,
  type LoopbackWebSocketLike,
  type RfbWorkerCommand,
  type RfbWorkerEvent,
  type RfbWorkerScopeLike,
} from './rfbWorker.ts';
import {
  deflateStoredZlib,
  FastZlibInflater,
  LegacyZlibInflater,
  ZlibInflater,
} from './zlibInflate.ts';
import { formatV24AbReportMarkdown, runV24AbBenchmarkSuite } from '../../bench/v24AbBench.ts';

interface NodeDeflateStream {
  on(event: 'data', listener: (chunk: Uint8Array) => void): void;
  on(event: 'error', listener: (err: unknown) => void): void;
  write(chunk: Uint8Array): void;
  flush(kind: number, cb: () => void): void;
  end(cb: () => void): void;
}

interface NodeZlibLike {
  readonly constants: { readonly Z_SYNC_FLUSH: number };
  deflateSync(buf: Uint8Array, options?: { readonly level?: number }): Uint8Array;
  createDeflate(options?: { readonly level?: number }): NodeDeflateStream;
}

const NODE_ZLIB_SPECIFIER = 'node:zlib';
const zlib = (await import(/* @vite-ignore */ NODE_ZLIB_SPECIFIER)) as unknown as NodeZlibLike;

interface NodeProcessLike {
  readonly env?: Readonly<Record<string, string | undefined>>;
  readonly stdout?: { write(chunk: string): void };
}

function getNodeProcess(): NodeProcessLike | undefined {
  return (globalThis as { process?: NodeProcessLike }).process;
}

function concatBytes(...parts: readonly Uint8Array[]): Uint8Array<ArrayBuffer> {
  let total = 0;
  for (const p of parts) total += p.byteLength;
  const out = new Uint8Array(total);
  let off = 0;
  for (const p of parts) {
    out.set(p, off);
    off += p.byteLength;
  }
  return out;
}

function buildServerInit(width: number, height: number, name: string): Uint8Array<ArrayBuffer> {
  const nameBytes = new TextEncoder().encode(name);
  const out = new Uint8Array(24 + nameBytes.length);
  const dv = new DataView(out.buffer);
  dv.setUint16(0, width, false);
  dv.setUint16(2, height, false);
  dv.setUint32(20, nameBytes.length, false);
  out.set(nameBytes, 24);
  return out;
}

function makeRectHeader(
  x: number,
  y: number,
  w: number,
  h: number,
  encoding: number,
): Uint8Array<ArrayBuffer> {
  const hdr = new Uint8Array(12);
  const dv = new DataView(hdr.buffer);
  dv.setUint16(0, x, false);
  dv.setUint16(2, y, false);
  dv.setUint16(4, w, false);
  dv.setUint16(6, h, false);
  dv.setInt32(8, encoding, false);
  return hdr;
}

function encodeCompactLen(len: number): Uint8Array<ArrayBuffer> {
  if (len < 0x80) return new Uint8Array([len]);
  if (len < 0x4000) return new Uint8Array([(len & 0x7f) | 0x80, (len >>> 7) & 0x7f]);
  return new Uint8Array([(len & 0x7f) | 0x80, ((len >>> 7) & 0x7f) | 0x80, (len >>> 14) & 0xff]);
}

function buildUpdate(...rects: readonly Uint8Array[]): Uint8Array<ArrayBuffer> {
  const head = new Uint8Array(4);
  head[0] = 0;
  new DataView(head.buffer).setUint16(2, rects.length, false);
  return concatBytes(head, ...rects);
}

function syncFlushChunks(inputs: readonly Uint8Array[], level = 6): Promise<Uint8Array[]> {
  return new Promise((resolve, reject) => {
    const def = zlib.createDeflate({ level });
    const results: Uint8Array[] = [];
    let current: Uint8Array[] = [];
    def.on('data', (chunk: Uint8Array) => current.push(new Uint8Array(chunk)));
    def.on('error', reject);
    let idx = 0;
    const step = () => {
      if (idx >= inputs.length) {
        def.end(() => resolve(results));
        return;
      }
      const chunk = inputs[idx++];
      if (!chunk) return;
      def.write(chunk);
      def.flush(zlib.constants.Z_SYNC_FLUSH, () => {
        results.push(concatBytes(...current));
        current = [];
        step();
      });
    };
    step();
  });
}

function createPairedWorker(opts?: AttachRfbWorkerOptions) {
  const toWorkerLog: Array<{
    readonly cmd: RfbWorkerCommand;
    readonly transfer: readonly Transferable[];
  }> = [];
  const toMainLog: Array<{
    readonly event: RfbWorkerEvent;
    readonly transfer: readonly Transferable[];
  }> = [];

  const scope: RfbWorkerScopeLike = {
    onmessage: null,
    postMessage(event, transfer) {
      toMainLog.push({ event, transfer: transfer ? [...transfer] : [] });
      worker.onmessage?.({ data: event });
    },
  };

  const worker: RfbWorkerLike = {
    onmessage: null,
    onerror: null,
    postMessage(cmd, transfer) {
      toWorkerLog.push({ cmd, transfer: transfer ? [...transfer] : [] });
      scope.onmessage?.({ data: cmd });
    },
    terminate() {
      // no-op in test harness
    },
  };

  attachRfbWorkerScope(scope, opts);
  return { worker, scope, toWorkerLog, toMainLog };
}

interface MockLoopbackSocket extends LoopbackWebSocketLike {
  readyState: number;
  readonly sent: Uint8Array[];
  closedCount: number;
  emitOpen(): void;
  emitBinary(data: Uint8Array): void;
  emitError(): void;
  emitClose(code?: number, reason?: string): void;
}

function createMockLoopbackSocket(): MockLoopbackSocket {
  const sent: Uint8Array[] = [];
  const sock: MockLoopbackSocket = {
    readyState: 0,
    binaryType: 'blob',
    onopen: null,
    onmessage: null,
    onclose: null,
    onerror: null,
    sent,
    closedCount: 0,
    send(data) {
      if (data instanceof ArrayBuffer) sent.push(new Uint8Array(data));
      else sent.push(new Uint8Array(data));
    },
    close() {
      sock.closedCount++;
      sock.readyState = 3;
    },
    emitOpen() {
      sock.readyState = 1;
      sock.onopen?.({});
    },
    emitBinary(data) {
      const copy = new Uint8Array(data.byteLength);
      copy.set(data);
      sock.onmessage?.({ data: copy.buffer });
    },
    emitError() {
      sock.onerror?.({});
    },
    emitClose(code = 1006, reason = '') {
      sock.readyState = 3;
      sock.onclose?.({ code, reason });
    },
  };
  return sock;
}

afterEach(() => {
  resetV2Flags();
  vi.useRealTimers();
  vi.restoreAllMocks();
});

describe('v2.4 Feature Flags (Opt-9, Opt-10, Opt-11)', () => {
  it('disables all three flags in V1_BASELINE_FLAGS and enables them in V2_CANDIDATE_FLAGS', () => {
    expect(V1_BASELINE_FLAGS.directWorkerLoopback).toBe(false);
    expect(V1_BASELINE_FLAGS.offscreenWorkerCanvas).toBe(false);
    expect(V1_BASELINE_FLAGS.fastFlatZlib).toBe(false);

    expect(V2_CANDIDATE_FLAGS.directWorkerLoopback).toBe(true);
    expect(V2_CANDIDATE_FLAGS.offscreenWorkerCanvas).toBe(true);
    expect(V2_CANDIDATE_FLAGS.fastFlatZlib).toBe(true);
  });
});

describe('v2.4 Opt-11: Flat-Buffer FastZlibInflater Parity & Hardening', () => {
  it('matches node:zlib bit-for-bit across stored, fixed, dynamic, RLE, overlapping, and copyWithin paths', () => {
    const pattern2 = new Uint8Array(1024);
    for (let i = 0; i < pattern2.length; i++) pattern2[i] = i % 2 === 0 ? 0xaa : 0x55;
    const pattern3 = new Uint8Array(1024);
    for (let i = 0; i < pattern3.length; i++) pattern3[i] = (i % 3) + 10;
    const bigBlock = new Uint8Array(12000);
    for (let i = 0; i < 4000; i++) bigBlock[i] = (i * 19 + 7) & 0xff;
    // Duplicate a 4000-byte block twice so LZ77 emits long non-overlapping distance>=length matches
    bigBlock.set(bigBlock.subarray(0, 4000), 4000);
    bigBlock.set(bigBlock.subarray(0, 4000), 8000);

    const samples: Uint8Array[] = [
      new Uint8Array(0),
      new TextEncoder().encode('A'),
      new Uint8Array(4096).fill(0x7e), // distance=1 RLE fill
      pattern2, // distance=2 overlapping copy
      pattern3, // distance=3 overlapping copy
      bigBlock, // distance>=length && length>=16 copyWithin
      new TextEncoder().encode('OpenMobileGuac v2.4 Flat-Buffer FastZlib! '.repeat(250)),
    ];

    for (const level of [0, 1, 6, 9] as const) {
      for (const src of samples) {
        const compressed = new Uint8Array(zlib.deflateSync(src, { level }));
        const fast = new FastZlibInflater();
        const legacy = new LegacyZlibInflater();
        const outFast = fast.inflate(compressed, src.byteLength);
        const outLegacy = legacy.inflate(compressed, src.byteLength);
        expect(outFast).toEqual(src);
        expect(outLegacy).toEqual(src);
      }
    }
  });

  it('maintains bit-exact 32 KiB persistent sliding dictionary across >96 KiB multi-rect Z_SYNC_FLUSH streams and reset()', async () => {
    const sharedTail = new Uint8Array(16 * 1024);
    for (let i = 0; i < sharedTail.length; i++) sharedTail[i] = (i * 41 + (i >> 4)) & 0xff;

    const rects: Uint8Array[] = [];
    for (let r = 0; r < 6; r++) {
      const chunk = new Uint8Array(20 * 1024);
      // Reuse sharedTail across rects so later rects back-reference across the 32 KiB window boundary
      chunk.set(sharedTail, 0);
      for (let j = sharedTail.length; j < chunk.length; j++) {
        chunk[j] = (r * 31 + j) & 0xff;
      }
      rects.push(chunk);
    }

    const compressed = await syncFlushChunks(rects, 6);
    const fast = new FastZlibInflater();
    const legacy = new LegacyZlibInflater();
    for (let i = 0; i < compressed.length; i++) {
      const c = compressed[i];
      const expected = rects[i];
      expect(c).toBeDefined();
      expect(expected).toBeDefined();
      if (!c || !expected) continue;
      expect(fast.inflate(c)).toEqual(expected);
      expect(legacy.inflate(c)).toEqual(expected);
    }

    // After reset(), a brand-new stream with fresh zlib header decodes cleanly
    fast.reset();
    const fresh = new TextEncoder().encode('fresh stream after reset '.repeat(30));
    const freshZ = new Uint8Array(zlib.deflateSync(fresh, { level: 6 }));
    expect(fast.inflate(freshZ)).toEqual(fresh);
  });

  it('enforces maxOutputBytes, rejects malformed headers/blocks, and supports deflateStoredZlib + flag toggle', () => {
    const payload = new Uint8Array(2048).fill(0x42);
    const compressed = new Uint8Array(zlib.deflateSync(payload, { level: 6 }));

    // maxOutputBytes enforced strictly even for small limit
    const capped = new FastZlibInflater(512);
    expect(() => capped.inflate(compressed)).toThrow(/maximum allowed size/i);

    // Truncated / bad zlib headers
    expect(() => new FastZlibInflater().inflate(new Uint8Array([0x78]))).toThrow(
      /Truncated zlib header/i,
    );
    expect(() => new FastZlibInflater().inflate(new Uint8Array([0x78, 0x00]))).toThrow(
      /Invalid zlib header/i,
    );
    // Invalid block type 3 (bfinal=1, btype=11 -> 0b111 = 7)
    expect(() => new FastZlibInflater().inflate(new Uint8Array([0x78, 0x01, 0x07]))).toThrow(
      /Invalid DEFLATE block type 3/i,
    );
    // Invalid stored block nlen
    expect(() =>
      new FastZlibInflater().inflate(new Uint8Array([0x78, 0x01, 0x01, 0x04, 0x00, 0x00, 0x00])),
    ).toThrow(/Invalid DEFLATE stored block length/i);
    // Calling inflate after BFINAL=1 throws
    const finished = new FastZlibInflater();
    expect(finished.inflate(compressed)).toEqual(payload);
    expect(() => finished.inflate(compressed)).toThrow(/already finished/i);

    // deflateStoredZlib roundtrip + ZlibInflater flag toggle
    const raw = new TextEncoder().encode('Clipboard UTF-8 🚀 test!');
    const stored = deflateStoredZlib(raw);
    setV2Flags({ fastFlatZlib: false });
    expect(new ZlibInflater().inflate(stored)).toEqual(raw);
    setV2Flags({ fastFlatZlib: true });
    expect(new ZlibInflater().inflate(stored)).toEqual(raw);
  });

  it('P0 #1 regression: rejects invalid <=10-bit lit (286/287) and dist (30/31) symbols when maxBits > 10 without NaN bypass', () => {
    class BitWriter {
      private bytes: number[] = [0x78, 0x01]; // valid RFC 1950 zlib header
      private bitBuf = 0;
      private bitCount = 0;

      writeBits(val: number, n: number): void {
        this.bitBuf |= (val & ((1 << n) - 1)) << this.bitCount;
        this.bitCount += n;
        while (this.bitCount >= 8) {
          this.bytes.push(this.bitBuf & 0xff);
          this.bitBuf >>>= 8;
          this.bitCount -= 8;
        }
      }

      finish(extraZeroBytes: number): Uint8Array {
        if (this.bitCount > 0) {
          this.bytes.push(this.bitBuf & 0xff);
          this.bitBuf = 0;
          this.bitCount = 0;
        }
        for (let i = 0; i < extraZeroBytes; i++) this.bytes.push(0);
        return new Uint8Array(this.bytes);
      }
    }

    // Helper: write a dynamic block header with fixed 4-bit CL alphabet (symbols 0..15 all length 4 -> code = sym reversed)
    const writeDynamicHeader = (
      bw: BitWriter,
      litLens: readonly number[],
      distLens: readonly number[],
    ) => {
      const CL_ORDER_ARR = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];
      bw.writeBits(1, 1); // BFINAL = 1
      bw.writeBits(2, 2); // BTYPE = 2 (dynamic)
      bw.writeBits(litLens.length - 257, 5);
      bw.writeBits(distLens.length - 1, 5);
      bw.writeBits(19 - 4, 4); // hclen = 19
      // Assign length 4 to symbols 0..15 and 0 to 16..18 (16 symbols of length 4 -> exact Kraft sum 1!)
      for (const sym of CL_ORDER_ARR) {
        bw.writeBits(sym < 16 ? 4 : 0, 3);
      }
      const writeClSym = (s: number) => {
        // Canonical 4-bit code for symbol s is s itself; reverse 4 bits for LSB-first bitstream
        const rev4 = ((s & 1) << 3) | ((s & 2) << 1) | ((s & 4) >>> 1) | ((s & 8) >>> 3);
        bw.writeBits(rev4, 4);
      };
      for (const l of litLens) writeClSym(l);
      for (const d of distLens) writeClSym(d);
    };

    // Case A: litMaxBits = 11 AND invalid symbol 286 has 1-bit code `0` (fast loop + tail loop)
    for (const padBytes of [12, 0]) {
      const litLens = new Array<number>(287).fill(0);
      litLens[286] = 1; // invalid length symbol (<=10 bits, left 0 in litFast!)
      litLens[256] = 2; // EOB
      for (let b = 3; b <= 10; b++) litLens[b] = b;
      litLens[65] = 11;
      litLens[66] = 11;
      const distLens = [1];

      const bw = new BitWriter();
      writeDynamicHeader(bw, litLens, distLens);
      bw.writeBits(0, 1); // emits invalid symbol 286!
      const stream = bw.finish(padBytes);
      expect(() => new FastZlibInflater().inflate(stream)).toThrow(/Invalid DEFLATE/i);
    }

    // Case B: distMaxBits = 11 AND invalid distance symbol 30 has 1-bit code `0` (fast loop + tail loop)
    for (const padBytes of [12, 0]) {
      const litLens = new Array<number>(258).fill(0);
      litLens[65] = 1; // 'A' -> code 0
      litLens[256] = 2; // EOB -> code 10
      litLens[257] = 2; // length=3 -> code 11
      const distLens = new Array<number>(31).fill(0);
      distLens[30] = 1; // invalid distance symbol 30 (<=10 bits, left 0 in distFast!)
      for (let b = 2; b <= 10; b++) distLens[b - 2] = b;
      distLens[9] = 11;
      distLens[10] = 11;

      const bw = new BitWriter();
      writeDynamicHeader(bw, litLens, distLens);
      bw.writeBits(0, 1); // literal 'A' (so outPos = 1)
      bw.writeBits(0b11, 2); // length symbol 257 (length = 3)
      bw.writeBits(0, 1); // invalid distance symbol 30!
      const stream = bw.finish(padBytes);
      expect(() => new FastZlibInflater().inflate(stream)).toThrow(/Invalid DEFLATE/i);
    }
  });
});

describe('v2.4 Opt-9: Direct-to-Worker Loopback Binary WebSocket', () => {
  it('connects inside worker, coalesces same-tick outbound writes, and skips Base64 bridge on DirectVncTunnel', async () => {
    let capturedUrl = '';
    let capturedProtocols: readonly string[] = [];
    const mockWs = createMockLoopbackSocket();

    const pair = createPairedWorker({
      createWebSocket: (url, protocols) => {
        capturedUrl = url;
        capturedProtocols = protocols;
        return mockWs;
      },
    });

    const openCalls: Array<Record<string, unknown>> = [];
    const sendTcpCalls: unknown[] = [];
    const ackTcpCalls: string[] = [];

    const plugin: PinnedTlsPlugin = {
      inspect: async () => ({ der: '' }),
      request: async () => ({ status: 200, headers: {}, data: '' }),
      systemRequest: async () => ({ status: 200, headers: {}, data: '' }),
      openSocket: async () => undefined,
      send: async () => undefined,
      ack: async () => undefined,
      closeSocket: async () => undefined,
      addListener: (async () => ({
        remove: async () => undefined,
      })) as unknown as PinnedTlsPlugin['addListener'],
      openTcp: async (opts): Promise<OpenTcpResult> => {
        openCalls.push(opts as unknown as Record<string, unknown>);
        return { wsUrl: 'ws://127.0.0.1:54321/rfb', wsToken: 'deadbeef01234567' };
      },
      sendTcp: async (opts) => {
        sendTcpCalls.push(opts);
      },
      ackTcp: async ({ id }) => {
        ackTcpCalls.push(id);
      },
      closeTcp: async () => undefined,
    };

    const instructions: Array<[string, string[]]> = [];
    const states: number[] = [];
    const tunnel = new DirectVncTunnel({
      target: { scheme: 'tcp', host: '192.168.1.50', port: 5900, url: 'vnc://192.168.1.50:5900' },
      nativePlugin: plugin,
      createRfbWorker: () => pair.worker,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
    });
    tunnel.oninstruction = (op, args) => instructions.push([op, args]);
    tunnel.onstatechange = (s) => states.push(s);

    tunnel.connect();
    await new Promise((r) => setTimeout(r, 0));

    expect(openCalls).toHaveLength(1);
    expect(openCalls[0]?.['loopback']).toBe(true);
    expect(capturedUrl).toBe('ws://127.0.0.1:54321/rfb');
    expect(capturedProtocols).toEqual(['omg.deadbeef01234567']);
    expect(mockWs.binaryType).toBe('arraybuffer');

    // Open loopback WS -> P1 #5: stays CONNECTING until RFB handshake/ServerInit completes!
    mockWs.emitOpen();
    expect(tunnel.state).toBe(TunnelState.CONNECTING);
    expect(tunnel.getRfbStats().loopbackActive).toBe(true);

    // Complete RFB 3.8 handshake directly over worker binary WS -> transitions OPEN on ServerInit
    mockWs.emitBinary(new TextEncoder().encode('RFB 003.008\n'));
    mockWs.emitBinary(new Uint8Array([1, RFB_SECURITY.NONE]));
    mockWs.emitBinary(new Uint8Array([0, 0, 0, 0]));
    mockWs.emitBinary(buildServerInit(1280, 720, 'LoopbackMac'));
    await Promise.resolve();

    expect(tunnel.state).toBe(TunnelState.OPEN);

    expect(
      instructions.some(([op, args]) => op === 'size' && args[1] === '1280' && args[2] === '720'),
    ).toBe(true);
    expect(sendTcpCalls).toHaveLength(0);
    expect(ackTcpCalls).toHaveLength(0);

    // Multiple pointer/key events in same microtask coalesce into ONE ws.send()!
    mockWs.sent.length = 0;
    tunnel.sendMessage('mouse', 100, 200, 1);
    tunnel.sendMessage('key', 0x61, 1);
    tunnel.sendMessage('key', 0x61, 0);
    await Promise.resolve();
    expect(mockWs.sent).toHaveLength(1);
    expect(mockWs.sent[0]?.byteLength).toBe(6 + 8 + 8);

    // Post-open loopback close shuts tunnel cleanly
    mockWs.emitClose(1006, 'peer reset');
    expect(tunnel.state).toBe(TunnelState.CLOSED);
    expect(states).toContain(TunnelState.OPEN);
  });

  it('falls back seamlessly to classic ackTcp Base64 bridge when loopback connect times out or fails', async () => {
    vi.useFakeTimers();
    const mockWs = createMockLoopbackSocket();
    const pair = createPairedWorker({
      createWebSocket: () => mockWs,
    });

    const listenerHolder: { fn: ((ev: NativeTcpEvent) => void) | null } = { fn: null };
    const ackIds: string[] = [];
    const sentTcp: Array<{ id: string; data: string }> = [];

    const plugin: PinnedTlsPlugin = {
      inspect: async () => ({ der: '' }),
      request: async () => ({ status: 200, headers: {}, data: '' }),
      systemRequest: async () => ({ status: 200, headers: {}, data: '' }),
      openSocket: async () => undefined,
      send: async () => undefined,
      ack: async () => undefined,
      closeSocket: async () => undefined,
      addListener: (async (
        _ev: string,
        listener: (ev: NativeTcpEvent) => void,
      ): Promise<PluginListenerHandle> => {
        listenerHolder.fn = listener;
        return { remove: async () => undefined };
      }) as unknown as PinnedTlsPlugin['addListener'],
      openTcp: async (): Promise<OpenTcpResult> => ({
        wsUrl: 'ws://127.0.0.1:54322/rfb',
        wsToken: 'timeouttoken',
      }),
      sendTcp: async (o) => {
        sentTcp.push(o);
      },
      ackTcp: async ({ id }) => {
        ackIds.push(id);
      },
      closeTcp: async () => undefined,
    };

    const tunnel = new DirectVncTunnel({
      target: { scheme: 'tcp', host: '192.168.1.51', port: 5900, url: 'vnc://192.168.1.51:5900' },
      nativePlugin: plugin,
      createRfbWorker: () => pair.worker,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
    });

    tunnel.connect();
    await vi.advanceTimersByTimeAsync(0);
    // P1 #8: default loopback timeout is 2500 ms -> still waiting at 1500 ms!
    await vi.advanceTimersByTimeAsync(1500);
    expect(ackIds).toHaveLength(0);
    // Advance remaining 1000 ms (total 2500 ms) to trigger loopback timeout -> fallback!
    await vi.advanceTimersByTimeAsync(1000);

    expect(mockWs.closedCount).toBe(1);
    expect(ackIds).toHaveLength(1);
    expect(tunnel.getRfbStats().loopbackActive).toBe(false);
    expect(tunnel.state).toBe(TunnelState.CONNECTING);

    // Classic Base64 TCP events now complete the handshake without error!
    const tcpId = ackIds[0] ?? '';
    listenerHolder.fn?.({
      id: tcpId,
      type: 'data',
      data: bytesToBase64(new TextEncoder().encode('RFB 003.008\n')),
    });
    listenerHolder.fn?.({
      id: tcpId,
      type: 'data',
      data: bytesToBase64(new Uint8Array([1, 1, 0, 0, 0, 0])),
    });
    listenerHolder.fn?.({
      id: tcpId,
      type: 'data',
      data: bytesToBase64(buildServerInit(800, 600, 'FallbackBox')),
    });
    await vi.advanceTimersByTimeAsync(0);

    expect(tunnel.state).toBe(TunnelState.OPEN);
    expect(sentTcp.length).toBeGreaterThan(0);
    tunnel.disconnect();
  });

  it('keeps loopback WebSocket open across VeNCrypt STARTTLS upgrade and resumes cleanly', async () => {
    const mockWs = createMockLoopbackSocket();
    const pair = createPairedWorker({ createWebSocket: () => mockWs });
    let upgradeCalls = 0;

    const plugin: PinnedTlsPlugin = {
      inspect: async () => ({ der: '' }),
      request: async () => ({ status: 200, headers: {}, data: '' }),
      systemRequest: async () => ({ status: 200, headers: {}, data: '' }),
      openSocket: async () => undefined,
      send: async () => undefined,
      ack: async () => undefined,
      closeSocket: async () => undefined,
      addListener: (async () => ({
        remove: async () => undefined,
      })) as unknown as PinnedTlsPlugin['addListener'],
      openTcp: async (): Promise<OpenTcpResult> => ({
        wsUrl: 'ws://127.0.0.1:54323/rfb',
        wsToken: 'tlstoken',
      }),
      upgradeTcpTls: async () => {
        upgradeCalls++;
      },
      closeTcp: async () => undefined,
    };

    const instructions: Array<[string, string[]]> = [];
    const tunnel = new DirectVncTunnel({
      target: { scheme: 'tcp', host: '192.168.1.52', port: 5900, url: 'vnc://192.168.1.52:5900' },
      nativePlugin: plugin,
      createRfbWorker: () => pair.worker,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
    });
    tunnel.oninstruction = (op, args) => instructions.push([op, args]);

    tunnel.connect();
    await new Promise((r) => setTimeout(r, 0));
    mockWs.emitOpen();

    // Server negotiates VeNCrypt 0.2 -> TLSNone (257)
    mockWs.emitBinary(new TextEncoder().encode('RFB 003.008\n'));
    mockWs.emitBinary(new Uint8Array([1, RFB_SECURITY.VENCRYPT]));
    mockWs.emitBinary(new Uint8Array([0, 2])); // VeNCrypt v0.2
    mockWs.emitBinary(new Uint8Array([0])); // Version accepted
    const subtypes = new Uint8Array(5);
    subtypes[0] = 1;
    new DataView(subtypes.buffer).setUint32(1, VENCRYPT_SUBTYPE.TLS_NONE, false);
    mockWs.emitBinary(subtypes);
    mockWs.emitBinary(new Uint8Array([1])); // Subtype accepted -> triggers STARTTLS!

    await new Promise((r) => setTimeout(r, 0));
    expect(upgradeCalls).toBe(1);
    expect(mockWs.closedCount).toBe(0); // Loopback WS stayed open across TLS upgrade!

    // Post-TLS SecurityResult OK + ServerInit arrive over same loopback WS
    mockWs.emitBinary(new Uint8Array([0, 0, 0, 0]));
    mockWs.emitBinary(buildServerInit(1024, 768, 'TlsLoopbackBox'));
    await Promise.resolve();

    expect(instructions.some(([op, args]) => op === 'name' && args[0] === 'TlsLoopbackBox')).toBe(
      true,
    );
    tunnel.disconnect();
  });
});

describe('v2.4 Opt-10: OffscreenCanvas Direct Worker Painting & Snapshot', () => {
  it('paints fill, copy, raw (ZRLE), and bitmap (TightJPEG) directly inside worker with zero main-thread pixel transfers', async () => {
    const ops: string[] = [];
    const mockBitmapClose = vi.fn<() => void>();
    const origCreateBitmap = globalThis.createImageBitmap;
    globalThis.createImageBitmap = vi.fn(async () => ({
      width: 32,
      height: 32,
      close: mockBitmapClose,
    })) as unknown as typeof createImageBitmap;

    try {
      const mockOffscreen = {
        width: 0,
        height: 0,
        getContext: () => ({
          fillStyle: '#000',
          fillRect: (x: number, y: number, w: number, h: number) =>
            ops.push(`fill:${x},${y},${w},${h}`),
          drawImage: (...args: unknown[]) => {
            if (args.length >= 9) {
              ops.push(
                `copy:${String(args[1])},${String(args[2])}->${String(args[5])},${String(args[6])}`,
              );
            } else {
              ops.push(
                `bitmap:${String(args[1])},${String(args[2])},${String(args[3])},${String(args[4])}`,
              );
            }
          },
          createImageData: (w: number, h: number) => ({
            width: w,
            height: h,
            data: new Uint8ClampedArray(w * h * 4),
          }),
          putImageData: (_img: unknown, x: number, y: number) => ops.push(`raw:${x},${y}`),
        }),
        convertToBlob: async () => ({
          arrayBuffer: async () => new Uint8Array([0xff, 0xd8, 0xff, 0xd9]).buffer,
        }),
      };

      const pair = createPairedWorker();
      const paintedEvents: Array<{
        width: number;
        height: number;
        damagedPixels: number;
        rectsCount: number;
        rects: readonly { x: number; y: number; width: number; height: number }[];
        desktopSizeChanged?: boolean;
        hasCursor: boolean;
      }> = [];
      let offscreenReadyCount = 0;

      const client = new RfbWorkerClient({
        worker: pair.worker,
        callbacks: {
          sendBytes: () => undefined,
          onReady: () => undefined,
          onFrame: () => {
            throw new Error('Expected framePainted, not main-thread frame transfer');
          },
          onOffscreenReady: () => {
            offscreenReadyCount++;
          },
          onFramePainted: (info) => {
            paintedEvents.push({
              width: info.width,
              height: info.height,
              damagedPixels: info.damagedPixels,
              rectsCount: info.rectsCount,
              rects: info.rects,
              ...(info.desktopSizeChanged ? { desktopSizeChanged: true } : {}),
              hasCursor: info.cursor !== undefined,
            });
          },
          onClipboard: () => undefined,
          onError: (m) => {
            throw new Error(m);
          },
        },
      });

      client.attachCanvas(mockOffscreen as unknown as OffscreenCanvas, 640, 480);
      expect(offscreenReadyCount).toBe(1);

      // Complete handshake
      client.feed(new TextEncoder().encode('RFB 003.008\n'));
      client.feed(new Uint8Array([1, 1, 0, 0, 0, 0]));
      client.feed(buildServerInit(800, 600, 'OffscreenBox'));
      expect(mockOffscreen.width).toBe(800);
      expect(mockOffscreen.height).toBe(600);

      // Frame 1: Fill + Copy + ZRLE Raw + TightJPEG + DesktopSize
      const fillRect = concatBytes(
        makeRectHeader(10, 20, 40, 30, RFB_ENCODING.TIGHT),
        new Uint8Array([0x80, 1, 2, 3]),
      );
      const copyRect = concatBytes(
        makeRectHeader(50, 60, 40, 30, RFB_ENCODING.COPY_RECT),
        new Uint8Array([0, 10, 0, 20]),
      );
      const zrleComp = new Uint8Array(zlib.deflateSync(new Uint8Array([1, 9, 8, 7]), { level: 6 }));
      const zrleLen = new Uint8Array(4);
      new DataView(zrleLen.buffer).setUint32(0, zrleComp.byteLength, false);
      const zrleRect = concatBytes(
        makeRectHeader(0, 0, 16, 16, RFB_ENCODING.ZRLE),
        zrleLen,
        zrleComp,
      );
      const jpegBytes = new Uint8Array([0xff, 0xd8, 0x00, 0xff, 0xd9]);
      const jpegRect = concatBytes(
        makeRectHeader(100, 100, 32, 32, RFB_ENCODING.TIGHT),
        new Uint8Array([0x90]),
        encodeCompactLen(jpegBytes.byteLength),
        jpegBytes,
      );
      const resizeRect = makeRectHeader(0, 0, 1024, 768, RFB_ENCODING.DESKTOP_SIZE);

      client.feed(buildUpdate(fillRect, copyRect, zrleRect, jpegRect, resizeRect));
      await new Promise((r) => setTimeout(r, 0));

      expect(paintedEvents).toHaveLength(1);
      expect(paintedEvents[0]?.width).toBe(1024);
      expect(paintedEvents[0]?.height).toBe(768);
      expect(paintedEvents[0]?.rectsCount).toBe(4);
      expect(paintedEvents[0]?.rects).toHaveLength(4);
      expect(paintedEvents[0]?.desktopSizeChanged).toBe(true);
      expect(paintedEvents[0]?.hasCursor).toBe(false);
      // Verify bitmap was drawn AND immediately closed on worker thread (zero GPU texture leaks)
      expect(mockBitmapClose).toHaveBeenCalledTimes(1);
      // Verify ZERO pixel Transferables were posted to main thread for framePainted
      const paintedLog = pair.toMainLog.find((m) => m.event.type === 'framePainted');
      expect(paintedLog?.transfer).toHaveLength(0);
      expect(ops).toContain('fill:10,20,40,30');
      expect(ops).toContain('copy:10,20->50,60');
      expect(ops).toContain('raw:0,0');
      expect(ops).toContain('bitmap:100,100,32,32');

      // Snapshot capture returns valid JPEG data URL directly from worker OffscreenCanvas
      const snap = await client.captureSnapshot(320);
      expect(snap).toMatch(/^data:image\/jpeg;base64,/);

      client.dispose();
    } finally {
      globalThis.createImageBitmap = origCreateBitmap;
    }
  });

  it('wires OffscreenCanvas cleanly through DirectVncTunnel before connect(), triggers fallback when worker disabled, and guards captureDisplayCanvas()', async () => {
    const pair = createPairedWorker();
    const mockOffscreen = {
      width: 0,
      height: 0,
      getContext: () => ({
        fillStyle: '#000',
        fillRect: () => undefined,
        drawImage: () => undefined,
        putImageData: () => undefined,
      }),
      convertToBlob: async () => ({
        arrayBuffer: async () => new Uint8Array([0xff, 0xd8, 0xff, 0xd9]).buffer,
      }),
    };

    const ws = createMockLoopbackSocket();
    const instructions: Array<[string, string[]]> = [];
    const tunnel = new DirectVncTunnel({
      target: { scheme: 'ws', host: '127.0.0.1', port: 6080, url: 'ws://127.0.0.1:6080' },
      createRfbWorker: () => pair.worker,
      createWebSocket: () => ws as unknown as WebSocket,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
    });
    tunnel.oninstruction = (op, args) => instructions.push([op, args]);

    // Attach before connect() -> preserved across startConnection() and transferred to worker
    const accepted = tunnel.attachOffscreenCanvas(
      mockOffscreen as unknown as OffscreenCanvas,
      0,
      0,
    );
    expect(accepted).toBe(true);
    tunnel.connect();
    expect(tunnel.isOffscreenActive()).toBe(true);
    expect(tunnel.getRfbStats().offscreenActive).toBe(true);

    ws.emitBinary(new TextEncoder().encode('RFB 003.008\n'));
    ws.emitBinary(new Uint8Array([1, 1, 0, 0, 0, 0]));
    ws.emitBinary(buildServerInit(640, 360, 'TunnelOffscreen'));
    ws.emitBinary(buildUpdate(makeRectHeader(0, 0, 960, 540, RFB_ENCODING.DESKTOP_SIZE)));
    await Promise.resolve();

    expect(
      instructions.some(([op, args]) => op === 'size' && args[1] === '960' && args[2] === '540'),
    ).toBe(true);
    const snap = await tunnel.captureSnapshot(320);
    expect(snap).toMatch(/^data:image\/jpeg;base64,/);
    tunnel.disconnect();
    expect(tunnel.isOffscreenActive()).toBe(false);

    // Fallback when useWorker is false
    const onFallback = vi.fn();
    const noWorkerTunnel = new DirectVncTunnel({
      target: { scheme: 'ws', host: '127.0.0.1', port: 6080, url: 'ws://127.0.0.1:6080' },
      useWorker: false,
      createWebSocket: () => ws as unknown as WebSocket,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
    });
    expect(
      noWorkerTunnel.attachOffscreenCanvas(
        mockOffscreen as unknown as OffscreenCanvas,
        0,
        0,
        onFallback,
      ),
    ).toBe(false);
    expect(onFallback).toHaveBeenCalledTimes(1);

    // captureDisplayCanvas safely returns null when an OffscreenCanvas overlay is present on layer 0
    const layer: LayerLike = {
      width: 640,
      height: 360,
      getCanvas: () => ({ width: 640, height: 360 }) as HTMLCanvasElement,
      getElement: () =>
        ({
          querySelector: (sel: string) => (sel.includes('data-omg-offscreen') ? {} : null),
        }) as unknown as HTMLElement,
    };
    const display: DisplayLike = {
      getDefaultLayer: () => layer,
      getWidth: () => 640,
      getHeight: () => 360,
      flatten: () => {
        throw new Error('InvalidStateError');
      },
      drawStream: () => undefined,
      drawBlob: () => undefined,
      draw: () => undefined,
      drawImage: () => undefined,
      flush: () => undefined,
      cancel: () => undefined,
    };
    expect(captureDisplayCanvas(display)).toBeNull();
  });

  it('P1 #4 & P2 #13: handles worker 2D null fallback, forwards undecoded JPEG + damage rects, and releases/restores VRAM', async () => {
    // 1. Worker getContext('2d') returns null -> emits offscreenFailed -> DirectVncTunnel falls back cleanly!
    const nullPair = createPairedWorker();
    const ws1 = createMockLoopbackSocket();
    const onFallback = vi.fn();
    const onReady = vi.fn();
    const tunnel1 = new DirectVncTunnel({
      target: { scheme: 'ws', host: '127.0.0.1', port: 6080, url: 'ws://127.0.0.1:6080' },
      createRfbWorker: () => nullPair.worker,
      createWebSocket: () => ws1 as unknown as WebSocket,
      makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
    });
    const nullCanvas = {
      width: 640,
      height: 480,
      getContext: () => null,
    };
    tunnel1.attachOffscreenCanvas(
      nullCanvas as unknown as OffscreenCanvas,
      640,
      480,
      onFallback,
      onReady,
    );
    tunnel1.connect();
    expect(onFallback).toHaveBeenCalledTimes(1);
    expect(onReady).not.toHaveBeenCalled();
    expect(tunnel1.isOffscreenActive()).toBe(false);
    expect(nullCanvas.width).toBe(0);
    expect(nullCanvas.height).toBe(0);
    tunnel1.disconnect();

    // 2. Undecoded JPEG fallback (createImageBitmap throws) + damage rects into SafeDisplayAdapter + releaseCanvas VRAM zeroing
    const origCreateBitmap = globalThis.createImageBitmap;
    globalThis.createImageBitmap = vi.fn(async () => {
      throw new Error('decode failed');
    }) as unknown as typeof createImageBitmap;

    try {
      const pair2 = createPairedWorker();
      const ws2 = createMockLoopbackSocket();
      const validCanvas = {
        width: 0,
        height: 0,
        getContext: () => ({
          fillStyle: '#000',
          fillRect: () => undefined,
          drawImage: () => undefined,
          putImageData: () => undefined,
        }),
      };

      const flushedDamage: Array<readonly { x: number; y: number; w: number; h: number }[]> = [];
      const layer: LayerLike = { width: 800, height: 600, x: 0, y: 0 };
      const display: DisplayLike = {
        statisticWindow: 0,
        getDefaultLayer: () => layer,
        getWidth: () => 800,
        getHeight: () => 600,
        flatten: () => ({ width: 800, height: 600 }) as HTMLCanvasElement,
        drawStream: () => undefined,
        drawBlob: () => undefined,
        draw: () => undefined,
        drawImage: () => undefined,
        flush: (cb) => cb?.(),
        cancel: () => undefined,
      };
      const adapter = new SafeDisplayAdapter(display, {
        onFrameFlushed: (_ts, rects) => flushedDamage.push(rects),
      });

      const drawnJpegs: Array<{ x: number; y: number; w: number; h: number }> = [];
      const onReady2 = vi.fn();
      const tunnel2 = new DirectVncTunnel({
        target: { scheme: 'ws', host: '127.0.0.1', port: 6080, url: 'ws://127.0.0.1:6080' },
        createRfbWorker: () => pair2.worker,
        createWebSocket: () => ws2 as unknown as WebSocket,
        makeStatus: (code, message) => ({ code, message, isError: () => code !== 0 }),
      });
      tunnel2.oninstruction = (op, args) => {
        if (op === 'sync') display.flush(() => undefined, Number(args[0] ?? 0), 1);
      };
      tunnel2.attachDisplaySink({
        blitRgba: () => undefined,
        fillRect: () => undefined,
        copyRect: () => undefined,
        drawJpeg: (x, y, w, h) => drawnJpegs.push({ x, y, w, h }),
        setCursor: () => undefined,
        recordDamage: (rects) => adapter.recordExternalDamage(rects),
      });
      tunnel2.attachOffscreenCanvas(
        validCanvas as unknown as OffscreenCanvas,
        0,
        0,
        undefined,
        onReady2,
      );
      tunnel2.connect();
      ws2.emitOpen();
      expect(onReady2).toHaveBeenCalledTimes(1);

      ws2.emitBinary(new TextEncoder().encode('RFB 003.008\n'));
      ws2.emitBinary(new Uint8Array([1, 1, 0, 0, 0, 0]));
      ws2.emitBinary(buildServerInit(800, 600, 'DamageAndJpegBox'));

      // Send a TightFill + TightJPEG (whose createImageBitmap rejects -> forwarded via drawJpeg!)
      const fill = concatBytes(
        makeRectHeader(12, 24, 30, 40, RFB_ENCODING.TIGHT),
        new Uint8Array([0x80, 10, 20, 30]),
      );
      const jpegBytes = new Uint8Array([0xff, 0xd8, 0x01, 0xff, 0xd9]);
      const jpeg = concatBytes(
        makeRectHeader(100, 120, 64, 48, RFB_ENCODING.TIGHT),
        new Uint8Array([0x90]),
        encodeCompactLen(jpegBytes.byteLength),
        jpegBytes,
      );
      ws2.emitBinary(buildUpdate(fill, jpeg));
      await new Promise((r) => setTimeout(r, 0));

      // Verify undecoded JPEG was forwarded (not dropped) AND damage rects reached SafeDisplayAdapter!
      expect(drawnJpegs).toEqual([{ x: 100, y: 120, w: 64, h: 48 }]);
      const lastFlush = flushedDamage[flushedDamage.length - 1] ?? [];
      expect(lastFlush).toContainEqual({ x: 12, y: 24, w: 30, h: 40 });
      expect(lastFlush).toContainEqual({ x: 100, y: 120, w: 64, h: 48 });

      // Release OffscreenCanvas VRAM on hibernation -> worker zeroes width/height!
      expect(validCanvas.width).toBe(800);
      tunnel2.releaseOffscreenCanvas();
      expect(validCanvas.width).toBe(0);
      expect(validCanvas.height).toBe(0);
      expect(tunnel2.isOffscreenActive()).toBe(false);

      // Restore with a fresh canvas + full non-incremental refresh request!
      ws2.sent.length = 0;
      const freshCanvas = {
        width: 0,
        height: 0,
        getContext: () => ({
          fillStyle: '#000',
          fillRect: () => undefined,
          drawImage: () => undefined,
          putImageData: () => undefined,
        }),
      };
      expect(
        tunnel2.attachOffscreenCanvas(freshCanvas as unknown as OffscreenCanvas, 800, 600),
      ).toBe(true);
      expect(freshCanvas.width).toBe(800);
      tunnel2.requestFullRefresh();
      await Promise.resolve();
      // FramebufferUpdateRequest (type 3, incremental = 0)
      expect(ws2.sent.some((b) => b[0] === 3 && b[1] === 0)).toBe(true);

      adapter.dispose();
      tunnel2.disconnect();
    } finally {
      globalThis.createImageBitmap = origCreateBitmap;
    }
  });
});

describe('v2.4 A/B Performance Suite', () => {
  it('runs Opt-11 (3 Zlib workloads), Opt-9, Opt-10, and Composite v2.3 vs v2.4 A/B benchmarks with full parity', async () => {
    const nodeProc = getNodeProcess();
    const fullReport = nodeProc?.env?.['OMG_BENCH_V24_REPORT'] === '1';
    const report = await runV24AbBenchmarkSuite({
      scale: fullReport ? 'full' : 'fast',
    });

    expect(report.opt11Zlib).toHaveLength(3);
    for (const r of [
      ...report.opt11Zlib,
      report.opt9Transport,
      report.opt10MainThread,
      report.composite,
    ]) {
      expect(r.baseline.meanMs).toBeGreaterThanOrEqual(0);
      expect(r.candidate.meanMs).toBeGreaterThanOrEqual(0);
      expect(Number.isFinite(r.speedup)).toBe(true);
    }

    // Structural invariants that always hold deterministically
    expect(report.opt10MainThread.counters['mainThreadPixelBlits']).toMatch(/-> 0$/);
    expect(report.composite.counters['mainThreadBlits']).toMatch(/-> 0$/);
    if (fullReport) {
      nodeProc?.stdout?.write(`\n${formatV24AbReportMarkdown(report)}\n`);
      for (const r of report.opt11Zlib) {
        expect(r.speedup).toBeGreaterThan(1.0);
      }
      expect(report.opt9Transport.speedup).toBeGreaterThan(1.0);
      expect(report.opt10MainThread.speedup).toBeGreaterThan(1.0);
      expect(report.composite.speedup).toBeGreaterThan(1.0);
    }
  }, 60_000);
});
