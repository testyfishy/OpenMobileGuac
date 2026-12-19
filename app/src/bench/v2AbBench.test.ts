/**
 * OpenMobileGuac v2 VNC Optimization, Security Hardening (S1-S7), and Isolated + Composite
 * A/B Benchmark Verification Suite.
 *
 * Run fast verification in CI: `npm test`
 * Run full 15-round ABBA statistical report: `npm run bench:v2`
 */

import { afterEach, describe, expect, it, vi } from 'vitest';
import swiftPinnedTlsSrc from '../../plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/PinnedTlsPlugin.swift?raw';
import ktPinnedTlsCoreSrc from '../../plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/PinnedTlsCore.kt?raw';
import ktPinnedTlsPluginSrc from '../../plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/PinnedTlsPlugin.kt?raw';
import fileSaveSrc from '../ui/session/fileSave.ts?raw';
import nativeSvcSrc from '../ui/services/native.ts?raw';
import Guacamole from '../vendor/guacamole-common-js/index.js';
import { createFastGuacParser, fastToInstruction } from '../core/transport/FastGuacParser.ts';
import { FastWebSocketTunnel, type WebSocketLike } from '../core/transport/FastWebSocketTunnel.ts';
import {
  NativeBridgeTunnel,
  NativeSocketHub,
  type GuacamoleProtocolDeps,
} from '../core/transport/NativeBridgeTunnel.ts';
import { TunnelState } from '../core/transport/TunnelLike.ts';
import type { NativeSocketEvent, PinnedTlsPlugin } from '../core/tls/plugin.ts';
import { resetV2Flags } from '../core/v2Flags.ts';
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
import { readTextStream } from '../ui/session/clipboardText.ts';
import { TransferManager } from '../ui/session/transfers.ts';
import { ConnectionSecrets } from '../ui/services/connectionSecrets.ts';
import { MemorySecureStore } from '../core/storage/SecureStore.ts';
import { formatAbReportMarkdown, runV2AbBenchmarkSuite } from './v2AbBench.ts';

const deps: GuacamoleProtocolDeps = {
  fromWebSocketCode: (code) => Guacamole.Status.Code.fromWebSocketCode(code),
  makeStatus: (code, message) => new Guacamole.Status(code, message),
};

interface NodeProcessLike {
  readonly env?: Readonly<Record<string, string | undefined>>;
  readonly stdout?: { write(chunk: string): void };
}

function getNodeProcess(): NodeProcessLike | undefined {
  return (globalThis as { process?: NodeProcessLike }).process;
}

afterEach(() => {
  resetV2Flags();
  vi.useRealTimers();
});

describe('v2 Opt-1: FastWebSocketTunnel protocol parity & coalescing', () => {
  it('handles UUID handshake, coalesced outbound frames, watchdog timeout, and clean disconnect flush', async () => {
    vi.useFakeTimers();
    const sent: string[] = [];
    let closedCode: number | undefined;
    const mockWs: WebSocketLike = {
      readyState: 1,
      binaryType: 'blob',
      onopen: null,
      onmessage: null,
      onclose: null,
      onerror: null,
      send(data) {
        sent.push(data);
      },
      close(code) {
        closedCode = code;
      },
    };

    const tunnel = new FastWebSocketTunnel({
      url: 'ws://127.0.0.1:8080/websocket-tunnel',
      deps,
      coalesceOutbound: true,
      createSocket: () => mockWs,
    });

    const states: number[] = [];
    const rx: Array<[string, string[]]> = [];
    tunnel.onstatechange = (s) => states.push(s);
    tunnel.oninstruction = (op, args) => rx.push([op, args]);

    tunnel.connect('token=abc');
    mockWs.onopen?.({});
    mockWs.onmessage?.({ data: '0.,36.0a1b2c3d-0000-4000-8000-000000000000;' });
    expect(tunnel.uuid).toBe('0a1b2c3d-0000-4000-8000-000000000000');
    expect(states).toEqual([TunnelState.CONNECTING, TunnelState.OPEN]);

    // Same-tick instructions coalesce into 1 WebSocket frame.
    tunnel.sendMessage('mouse', 100, 200, 1);
    tunnel.sendMessage('key', 65, 1);
    tunnel.sendMessage('key', 65, 0);
    await vi.advanceTimersByTimeAsync(0);
    expect(sent).toEqual(['5.mouse,3.100,3.200,1.1;3.key,2.65,1.1;3.key,2.65,1.0;']);

    // Binary ArrayBuffer frames decode UTF-8 seamlessly.
    const bin = new TextEncoder().encode('4.sync,13.1700000000000,1.1;');
    mockWs.onmessage?.({ data: bin.buffer });
    expect(rx).toEqual([['sync', ['1700000000000', '1']]]);

    // Watchdog sends internal ping and flips to UNSTABLE after threshold without per-message timers.
    await vi.advanceTimersByTimeAsync(1750);
    expect(tunnel.state).toBe(TunnelState.UNSTABLE);
    expect(sent.some((s) => s.includes('0.,4.ping,'))).toBe(true);

    // Queued key-up + disconnect flushes synchronously on disconnect() before ws.close(1000).
    sent.length = 0;
    tunnel.sendMessage('key', 65, 0);
    tunnel.sendMessage('disconnect');
    tunnel.disconnect();
    expect(sent).toEqual(['3.key,2.65,1.0;10.disconnect;']);
    expect(closedCode).toBe(1000);
    expect(tunnel.state).toBe(TunnelState.CLOSED);
  });
});

describe('v2 Opt-2: Fast Base64 decoding parity', () => {
  it('matches legacy atob()+loop byte-for-byte across sizes, padding, whitespace, and invalid inputs', () => {
    for (const size of [0, 1, 2, 3, 4, 15, 16, 63, 64, 4608, 16384]) {
      const raw = new Uint8Array(size);
      for (let i = 0; i < size; i++) raw[i] = (i * 73 + 19) & 0xff;
      const b64 = bytesToBase64(raw);
      expect(base64ToBytesLut(b64)).toEqual(raw);
      expect(base64ToBytesFast(b64)).toEqual(raw);
      expect(base64ToBytesFast(b64)).toEqual(base64ToBytesLegacy(b64));
    }

    // Whitespace tolerance matches atob().
    const padded = 'SGVs\nbG8g\r\nV29ybGQ=';
    expect(base64ToBytesLut(padded)).toEqual(base64ToBytesLegacy(padded));
    expect(base64ToBytesFast(padded)).toEqual(base64ToBytesLegacy(padded));

    // Malformed Base64 must throw just like atob().
    expect(() => base64ToBytesLut('!!!invalid!!!')).toThrow();
    expect(() => base64ToBytesFast('!!!invalid!!!')).toThrow();
  });
});

describe('v2 Opt-3: SafeDisplayAdapter directLayerFlush & channelMask caching', () => {
  it('deduplicates channelMask writes, invalidates on push/pop/resize, and bypasses Display queue when stats off', async () => {
    let displayQueueDraws = 0;
    let displayFlushes = 0;
    let layerDraws = 0;
    let layerMasks = 0;
    let decoderCloseCount = 0;

    const layer: LayerLike = {
      width: 1280,
      height: 720,
      x: 0,
      y: 0,
      drawImage: () => {
        layerDraws++;
      },
      setChannelMask: () => {
        layerMasks++;
      },
    };
    const display: DisplayLike = {
      statisticWindow: 0,
      getDefaultLayer: () => layer,
      getWidth: () => 1280,
      getHeight: () => 720,
      flatten: () => ({ width: 1280, height: 720 }) as HTMLCanvasElement,
      drawStream: () => undefined,
      drawBlob: () => undefined,
      draw: () => undefined,
      drawImage: () => {
        displayQueueDraws++;
      },
      setChannelMask: () => undefined,
      push: () => undefined,
      flush: (cb) => {
        displayFlushes++;
        cb?.();
      },
      cancel: () => undefined,
    };

    class MockDecoder {
      constructor(init: { type: string; data: ReadableStream<Uint8Array> | BufferSource }) {
        expect(init.data).toBeInstanceOf(Uint8Array);
      }
      decode(): Promise<{ image: CloseableImage }> {
        return Promise.resolve({ image: { width: 32, height: 32, close: () => undefined } });
      }
      close(): void {
        decoderCloseCount++;
      }
    }

    const adapter = new SafeDisplayAdapter(display, {
      directLayerFlush: true,
      imageDecoderCtor: MockDecoder as unknown as ImageDecoderCtor,
    });

    // Frame 1: 3 identical setChannelMask(12) calls -> only 1 applied, 2 skipped!
    for (let i = 0; i < 3; i++) {
      (display['setChannelMask'] as (l: LayerLike, m: number) => void)(layer, 12);
      const s: StreamLike = { onblob: null, onend: null };
      display.drawStream(layer, i * 32, 0, s, 'image/jpeg');
      s.onblob?.('AAAA');
      s.onend?.();
    }
    display.flush(() => undefined, 1000, 1);
    await new Promise((r) => setTimeout(r, 0));

    expect(layerMasks).toBe(1);
    expect(adapter.skippedChannelMasks).toBe(2);
    expect(layerDraws).toBe(3);
    expect(displayQueueDraws).toBe(0);
    expect(displayFlushes).toBe(0);
    expect(adapter.directLayerFlushes).toBe(1);
    expect(decoderCloseCount).toBe(3);

    // `push` invalidates cached channelMask -> next setChannelMask(12) is NOT skipped!
    (display['push'] as (l: LayerLike) => void)(layer);
    (display['setChannelMask'] as (l: LayerLike, m: number) => void)(layer, 12);
    display.flush(() => undefined, 1016, 1);
    expect(displayFlushes).toBe(1);

    // Mid-stream cancel before onend allocates zero decoders; post-onend cancel closes cleanly.
    const midStream: StreamLike = { onblob: null, onend: null };
    display.drawStream(layer, 0, 0, midStream, 'image/webp');
    midStream.onblob?.('AAAA');
    display.cancel();
    expect(decoderCloseCount).toBe(3);
    expect(midStream.onblob).toBeNull();
    adapter.dispose();
  });
});

describe('v2 Opt-4, Opt-5, Opt-6 invariants', () => {
  it('Opt-4: SyncGovernor.markInboundActivity matches onInboundActivity state transitions', () => {
    const a = new SyncGovernor();
    const b = new SyncGovernor();
    a.onInboundActivity(100);
    b.markInboundActivity(100);
    expect(b.poll(2700)).toEqual(a.poll(2700));
    b.markInboundActivity(2800);
    a.onInboundActivity(2800);
    expect(b.getQuality()).toEqual(a.getQuality());
  });

  it('Opt-5: lazy next-surrogate cursor preserves exact Unicode & emoji semantics across chunk boundaries', () => {
    const batch =
      fastToInstruction(['name', '🚀 start']) +
      fastToInstruction(['blob', '1', 'QUFB'.repeat(200)]) +
      fastToInstruction(['blob', '2', '🎉mid']) +
      fastToInstruction(['blob', '3', 'QkJC'.repeat(200)]) +
      fastToInstruction(['name', 'end ✨']);

    const outLegacy: Array<[string, string[]]> = [];
    const outFast: Array<[string, string[]]> = [];

    const pA = createFastGuacParser({ asciiBlobFastPath: false });
    const pB = createFastGuacParser({ asciiBlobFastPath: true });
    pA.oninstruction = (op, args) => outLegacy.push([op, args]);
    pB.oninstruction = (op, args) => outFast.push([op, args]);

    // Feed whole batch and split-by-7-char chunks.
    pA.receive(batch);
    pB.receive(batch);
    expect(outFast).toEqual(outLegacy);

    outLegacy.length = 0;
    outFast.length = 0;
    for (let i = 0; i < batch.length; i += 7) {
      pA.receive(batch.slice(i, i + 7));
      pB.receive(batch.slice(i, i + 7));
    }
    expect(outFast).toEqual(outLegacy);
  });

  it('Opt-6: NativeBridgeTunnel accepts coalesced payload strings and coalesces outbound when enabled', async () => {
    vi.useFakeTimers();
    const holder: { listener: ((e: NativeSocketEvent) => void) | null } = { listener: null };
    const sent: Array<{ id: string; messages: readonly string[] }> = [];
    const plugin: PinnedTlsPlugin = {
      inspect: async () => ({ der: '' }),
      request: async () => ({ status: 200, headers: {}, data: '' }),
      systemRequest: async () => ({ status: 200, headers: {}, data: '' }),
      openSocket: async () => undefined,
      send: async (o) => {
        sent.push(o);
      },
      ack: async () => undefined,
      closeSocket: async () => undefined,
      addListener: async (_n, l) => {
        holder.listener = l;
        return { remove: async () => undefined };
      },
    };
    const hub = new NativeSocketHub(plugin);
    const tunnel = new NativeBridgeTunnel({
      hub,
      deps,
      url: 'wss://guac.local/websocket-tunnel',
      pins: ['a'.repeat(64)],
      coalesceOutbound: true,
      useWatchdogTimer: true,
    });
    const rx: Array<[string, string[]]> = [];
    tunnel.oninstruction = (op, args) => rx.push([op, args]);
    tunnel.connect('token=t');
    await vi.advanceTimersByTimeAsync(0);
    const id = [...(hub as unknown as { handlers: Map<string, unknown> }).handlers.keys()][0] ?? '';

    holder.listener?.({ id, type: 'open', protocol: 'guacamole' });
    holder.listener?.({
      id,
      type: 'messages',
      payload: '0.,36.0a1b2c3d-0000-4000-8000-000000000000;4.size,1.0,3.800,3.600;3.nop;',
    });
    expect(rx).toEqual([
      ['size', ['0', '800', '600']],
      ['nop', []],
    ]);

    tunnel.sendMessage('mouse', 10, 20, 0);
    tunnel.sendMessage('key', 65, 1);
    await vi.advanceTimersByTimeAsync(0);
    expect(sent).toEqual([{ id, messages: ['5.mouse,2.10,2.20,1.0;3.key,2.65,1.1;'] }]);
    tunnel.disconnect();
  });
});

describe('v2 Security Hardening Verification (S1-S7)', () => {
  it('S2: FastGuacParser blocks argument-bomb (>64 args) and oversized instruction DoS', () => {
    const parser = createFastGuacParser({ throwOnError: false });
    const bomb = `4.evil,${Array.from({ length: 70 }, () => '1.a').join(',')};`;
    parser.receive(bomb);
    expect(parser.hasError).toBe(true);
    expect(parser.lastError?.code).toBe('TOO_MANY_ARGS');

    const sizeParser = createFastGuacParser({ maxInstructionChars: 64, throwOnError: false });
    sizeParser.receive(`4.blob,1.0,100.${'A'.repeat(100)};`);
    expect(sizeParser.hasError).toBe(true);
    expect(sizeParser.lastError?.code).toBe('INSTRUCTION_TOO_LARGE');
  });

  it('S2: readTextStream aborts and drops clipboard payloads exceeding maxBytes', () => {
    // Vendored Guacamole.ArrayBufferReader calls `window.atob(data)`: ensure `window` exists in Node CI.
    const g = globalThis as unknown as { window?: { atob: typeof atob } };
    const prevWindow = g.window;
    if (!g.window) g.window = { atob: globalThis.atob.bind(globalThis) };
    try {
      const acks: Array<{ msg: string; code: number }> = [];
      const fakeStream = {
        onblob: null as ((b64: string) => void) | null,
        onend: null as (() => void) | null,
        sendAck: (msg: string, code: number) => acks.push({ msg, code }),
      };
      let received: string | null = null;
      readTextStream(
        fakeStream as unknown as InstanceType<typeof Guacamole.InputStream>,
        (text) => {
          received = text;
        },
        16,
      );
      fakeStream.onblob?.(bytesToBase64(new Uint8Array(24)));
      fakeStream.onend?.();
      expect(received).toBeNull();
      expect(acks.length).toBe(1);
      expect(acks[0]?.code).toBe(0x0300);
    } finally {
      if (prevWindow === undefined) delete g.window;
      else g.window = prevWindow;
    }
  });

  it('S3: TransferManager blocks upload() while viewOnly is active', () => {
    let createdStreams = 0;
    const fakeClient = {
      onfile: null,
      onfilesystem: null,
      createFileStream: () => {
        createdStreams++;
        return { onack: null, sendBlob: () => undefined, sendEnd: () => undefined };
      },
    };
    let viewOnly = true;
    const tm = new TransferManager({
      log: () => undefined,
      isViewOnly: () => viewOnly,
    });
    tm.install(fakeClient as unknown as InstanceType<typeof Guacamole.Client>);
    const f = new File(['secret'], 'test.txt', { type: 'text/plain' });
    tm.upload([f], null);
    expect(createdStreams).toBe(0);

    viewOnly = false;
    tm.upload([f], null);
    expect(createdStreams).toBe(1);
    tm.dispose();
  });

  it('S4: ConnectionSecrets never releases a secret wiped during the biometric gate', async () => {
    const secure = new MemorySecureStore();
    const target = {
      server: 'https://guac.example',
      dataSource: 'postgresql',
      type: 'c' as const,
      identifier: '1',
    };
    let wipeDuringGate = false;
    const store = new ConnectionSecrets({
      secure,
      mayUseStored: async () => {
        if (wipeDuringGate) await store.forgetAll(['p1']);
        return true;
      },
    });
    await store.remember('device', 'p1', target, ['password'], { password: 'top-secret' });
    wipeDuringGate = true;
    expect(await store.recall('device', 'p1', target, ['password'])).toBeNull();
  });

  it('S1, S5, S6, S7: native Swift/Kotlin & Capacitor security contracts are enforced in source', () => {
    // S1: iOS skips Filesystem.downloadFile
    expect(fileSaveSrc).toContain("Capacitor.getPlatform() === 'ios'");
    // S5: Android dims hidden activity
    expect(nativeSvcSrc).toContain("privacyModeOnActivityHidden: 'dim'");
    // S6: Native query-string redaction
    expect(swiftPinnedTlsSrc).toContain('static func sanitize(');
    expect(ktPinnedTlsCoreSrc).toContain('fun sanitize(');
    expect(ktPinnedTlsPluginSrc).toContain('Failure.sanitize(');
    // S7: TLS 1.2 minimum + pool eviction
    expect(swiftPinnedTlsSrc).toContain('tlsMinimumSupportedProtocolVersion = .TLSv12');
    expect(ktPinnedTlsCoreSrc).toContain('ConnectionSpec.MODERN_TLS');
    expect(ktPinnedTlsCoreSrc).toContain('connectionPool.evictAll()');
    // S2 + Opt-6 native contracts
    expect(swiftPinnedTlsSrc).toContain('text.utf8.count');
    expect(swiftPinnedTlsSrc).toContain('"payload": payload');
    expect(ktPinnedTlsCoreSrc).toContain('maxIncomingMessageChars');
    expect(ktPinnedTlsPluginSrc).toContain('.put("payload", payload)');
  });
});

describe('v2 Isolated & Composite A/B Performance Suite', () => {
  it('runs all 6 isolated A/B experiments and both composite VNC pipeline A/B tests with full parity', async () => {
    const nodeProc = getNodeProcess();
    const fullReport = nodeProc?.env?.['OMG_BENCH_REPORT'] === '1';
    const report = await runV2AbBenchmarkSuite({
      scale: fullReport ? 'full' : 'fast',
    });

    expect(report.isolated).toHaveLength(6);
    expect(report.composite).toHaveLength(2);

    // Every experiment must produce finite timings and maintain exact instruction/frame parity.
    for (const r of [...report.isolated, ...report.composite]) {
      expect(r.baseline.meanMs).toBeGreaterThanOrEqual(0);
      expect(r.candidate.meanMs).toBeGreaterThanOrEqual(0);
      expect(Number.isFinite(r.speedup)).toBe(true);
    }

    // Deterministic structural improvements must always hold (immune to noisy CI runners).
    for (const comp of report.composite) {
      expect(comp.structuralCounters['setTimeoutCalls']).toMatch(/-> 0$/);
      expect(comp.structuralCounters['displayTasksAndFrames']).toMatch(/-> 0$/);
      expect(comp.structuralCounters['channelMaskWrites']).toMatch(/-> 1$/);
      expect(comp.structuralCounters['readableStreams']).toMatch(/-> 0$/);
      if (fullReport) {
        expect(comp.speedup).toBeGreaterThan(1.0);
      }
    }

    if (fullReport) {
      // Print formatted markdown report cleanly when invoked via `npm run bench:v2`.
      nodeProc?.stdout?.write(`\n${formatAbReportMarkdown(report)}\n`);
    }
  }, 60_000);
});
