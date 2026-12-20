/**
 * OpenMobileGuac v2.1 Feature & Integration Test Suite:
 * - Opt-7: Off-main-thread Web Worker TileDecodePool + SafeDisplayAdapter integration
 * - Opt-8: Opaque `{ alpha: false }` primary layer without touching vendored Guacamole
 * - Direct Native RFB/VNC: RFC 6143 DES auth, RFB 3.8 handshake, Raw/CopyRect/DesktopSize,
 *   32-bit BMP encoder, DirectVncTunnel (`TunnelLike`), and native TCP_NODELAY contracts
 * - Daily-Driver UX: iPad Magic Keyboard `commandKey: 'auto'` and per-device layout profiles
 */

import { describe, expect, it } from 'vitest';
import swiftPinnedTlsSrc from '../../../plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/PinnedTlsPlugin.swift?raw';
import ktPinnedTlsPluginSrc from '../../../plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/PinnedTlsPlugin.kt?raw';
import iosWorkflowSrc from '../../../../.github/workflows/ios.yml?raw';
import androidWorkflowSrc from '../../../../.github/workflows/android.yml?raw';
import Guacamole from '../../vendor/guacamole-common-js/index.js';
import { vncDesEncryptChallenge } from './vncDes.ts';
import { parseDirectVncTarget } from './directVncUrl.ts';
import { encodeBgraToBmp, RFB_ENCODING, RfbClient, type RfbRect } from './RfbProtocol.ts';
import { DirectVncTunnel } from './DirectVncTunnel.ts';
import { TunnelState } from '../transport/TunnelLike.ts';
import { TileDecodePool, type TileWorkerLike } from '../../ui/session/TileDecodePool.ts';
import type { TileWorkerRequest, TileWorkerResponse } from '../../ui/session/tileDecodeWorker.ts';
import {
  SafeDisplayAdapter,
  type DisplayLike,
  type LayerLike,
  type StreamLike,
} from '../../ui/session/displayAdapter.ts';
import { withOpaquePrimaryCanvas } from '../../ui/session/opaqueCanvas.ts';
import { KEYSYM } from '../../session/keys/KeyModel.ts';
import { mapCommandKey, resolveCommandKeyMode } from '../../session/keys/HardwareKeyboard.ts';
import { classifyDeviceProfile, deviceProfileDefaults } from '../../ui/session/deviceProfile.ts';

function buildServerInit(width: number, height: number, name: string): Uint8Array {
  const nameBytes = new TextEncoder().encode(name);
  const out = new Uint8Array(24 + nameBytes.length);
  const dv = new DataView(out.buffer);
  dv.setUint16(0, width, false);
  dv.setUint16(2, height, false);
  dv.setUint32(20, nameBytes.length, false);
  out.set(nameBytes, 24);
  return out;
}

describe('v2.1 Direct Native RFB/VNC Protocol & Tunnel', () => {
  it('parses LAN TCP, display-number, IPv6, vnc://, ws://, and wss:// targets cleanly', () => {
    expect(parseDirectVncTarget('192.168.1.50')).toEqual({
      scheme: 'tcp',
      host: '192.168.1.50',
      port: 5900,
      url: 'vnc://192.168.1.50:5900',
    });
    expect(parseDirectVncTarget('192.168.1.50:2')).toEqual({
      scheme: 'tcp',
      host: '192.168.1.50',
      port: 5902,
      url: 'vnc://192.168.1.50:5902',
    });
    expect(parseDirectVncTarget('vnc://[::1]:5905')).toEqual({
      scheme: 'tcp',
      host: '::1',
      port: 5905,
      url: 'vnc://[::1]:5905',
    });
    expect(parseDirectVncTarget('ws://10.0.0.5:6080/websockify')?.scheme).toBe('ws');
    expect(parseDirectVncTarget('wss://vnc.example.com/ws')?.port).toBe(443);
    expect(parseDirectVncTarget('')).toBeNull();
    expect(parseDirectVncTarget('bad host:5900')).toBeNull();
  });

  it('encrypts 16-byte VNC auth challenges deterministically per RFC 6143 DES', () => {
    const challenge = new Uint8Array([
      0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32,
      0x10,
    ]);
    const enc1 = vncDesEncryptChallenge(challenge, 'secret12');
    const enc2 = vncDesEncryptChallenge(challenge, 'secret12');
    const encOther = vncDesEncryptChallenge(challenge, 'different');
    expect(enc1.byteLength).toBe(16);
    expect(enc1).toEqual(enc2);
    expect(enc1).not.toEqual(challenge);
    expect(enc1).not.toEqual(encOther);
    expect(() => vncDesEncryptChallenge(new Uint8Array(8), 'pw')).toThrow();
  });

  it('encodes 32-bit BGRA pixels into a valid top-down BMP with opaque alpha', () => {
    const bgra = new Uint8Array([0x10, 0x20, 0x30, 0x00, 0x40, 0x50, 0x60, 0x00]);
    const bmp = encodeBgraToBmp(bgra, 2, 1);
    expect(bmp[0]).toBe(0x42); // 'B'
    expect(bmp[1]).toBe(0x4d); // 'M'
    const dv = new DataView(bmp.buffer);
    expect(dv.getUint32(2, true)).toBe(54 + 8);
    expect(dv.getInt32(18, true)).toBe(2);
    expect(dv.getInt32(22, true)).toBe(-1); // top-down
    expect(dv.getUint16(28, true)).toBe(32);
    expect(bmp[54]).toBe(0x10);
    expect(bmp[57]).toBe(0xff); // alpha forced opaque
    expect(bmp[61]).toBe(0xff);
  });

  it('completes RFB 3.8 VNC Auth handshake, decodes Raw/CopyRect/DesktopSize & clipboard across split chunks', () => {
    const sent: Uint8Array[] = [];
    const frames: Array<readonly RfbRect[]> = [];
    const clipboards: string[] = [];
    let readyInfo: { width: number; height: number; name: string } | null = null;
    const errors: string[] = [];

    const client = new RfbClient({
      password: 'mypassword',
      callbacks: {
        sendBytes: (b) => sent.push(b),
        onReady: (info) => {
          readyInfo = info;
        },
        onFrame: (rects) => frames.push(rects),
        onClipboard: (t) => clipboards.push(t),
        onError: (m) => errors.push(m),
      },
    });

    // 1. Server sends RFB 3.8 banner (split across 2 chunks)
    client.feed(new TextEncoder().encode('RFB 003.'));
    client.feed(new TextEncoder().encode('008\n'));
    expect(new TextDecoder().decode(sent[0])).toBe('RFB 003.008\n');

    // 2. Server offers VNC Auth (2)
    client.feed(new Uint8Array([1, 2]));
    expect(sent[1]).toEqual(new Uint8Array([2]));

    // 3. Server sends 16-byte challenge -> client replies with 16-byte DES response
    const challenge = new Uint8Array(16).fill(0x5a);
    client.feed(challenge);
    expect(sent[2]).toEqual(vncDesEncryptChallenge(challenge, 'mypassword'));

    // 4. Server sends SecurityResult OK (0) + ServerInit (1280x720, "Lab")
    client.feed(new Uint8Array([0, 0, 0, 0]));
    client.feed(buildServerInit(1280, 720, 'Lab'));
    expect(readyInfo).toEqual({ width: 1280, height: 720, name: 'Lab' });
    expect(errors).toEqual([]);

    // 5. Server sends FramebufferUpdate with 2 rects: CopyRect + 2x1 Raw
    const update = new Uint8Array(4 + 16 + 12 + 8);
    const dv = new DataView(update.buffer);
    update[0] = 0; // FramebufferUpdate
    dv.setUint16(2, 2, false); // 2 rects
    // Rect 1: CopyRect (10,20, 64x32 from 0,0)
    dv.setUint16(4, 10, false);
    dv.setUint16(6, 20, false);
    dv.setUint16(8, 64, false);
    dv.setUint16(10, 32, false);
    dv.setInt32(12, RFB_ENCODING.COPY_RECT, false);
    dv.setUint16(16, 0, false);
    dv.setUint16(18, 0, false);
    // Rect 2: Raw 2x1 at (5,6)
    dv.setUint16(20, 5, false);
    dv.setUint16(22, 6, false);
    dv.setUint16(24, 2, false);
    dv.setUint16(26, 1, false);
    dv.setInt32(28, RFB_ENCODING.RAW, false);
    update.set([1, 2, 3, 0, 4, 5, 6, 0], 32);
    client.feed(update);

    expect(frames).toHaveLength(1);
    expect(frames[0]?.[0]).toEqual({
      kind: 'copy',
      srcX: 0,
      srcY: 0,
      x: 10,
      y: 20,
      width: 64,
      height: 32,
    });
    expect(frames[0]?.[1]?.kind).toBe('raw');

    // 6. Server sends ServerCutText
    const text = 'hello vnc';
    const cut = new Uint8Array(8 + text.length);
    cut[0] = 3;
    new DataView(cut.buffer).setUint32(4, text.length, false);
    cut.set(new TextEncoder().encode(text), 8);
    client.feed(cut);
    expect(clipboards).toEqual(['hello vnc']);

    // 7. Outbound pointer & key events serialize to valid RFB messages
    sent.length = 0;
    client.sendPointerEvent(120, 340, 1);
    client.sendKeyEvent(0x0061, true);
    expect(sent[0]?.[0]).toBe(5);
    expect(sent[0]?.[1]).toBe(1);
    expect(sent[1]?.[0]).toBe(4);
    expect(sent[1]?.[1]).toBe(1);
  });

  it('DirectVncTunnel bridges RFB over WebSocket cleanly into Guacamole TunnelLike instructions', async () => {
    const wsSent: Uint8Array[] = [];
    let onMsg: ((ev: { data: ArrayBuffer }) => void) | null = null;
    const fakeWs = {
      readyState: 1,
      binaryType: 'arraybuffer',
      set onmessage(fn: ((ev: { data: ArrayBuffer }) => void) | null) {
        onMsg = fn;
      },
      get onmessage() {
        return onMsg;
      },
      onclose: null,
      onerror: null,
      send(data: Uint8Array) {
        wsSent.push(new Uint8Array(data));
      },
      close() {
        // no-op
      },
    } as unknown as WebSocket;

    const target = parseDirectVncTarget('ws://127.0.0.1:6080');
    if (!target) throw new Error('expected parsed target');
    const tunnel = new DirectVncTunnel({
      target,
      makeStatus: (code, msg) => new Guacamole.Status(code, msg),
      createWebSocket: () => fakeWs,
    });
    const instrs: Array<[string, string[]]> = [];
    tunnel.oninstruction = (op, args) => instrs.push([op, args]);

    tunnel.connect();
    expect(tunnel.state).toBe(TunnelState.CONNECTING);

    const feed = (b: Uint8Array) => onMsg?.({ data: b.slice().buffer as ArrayBuffer });
    feed(new TextEncoder().encode('RFB 003.008\n'));
    feed(new Uint8Array([1, 1])); // Security: None
    feed(new Uint8Array([0, 0, 0, 0])); // OK
    feed(buildServerInit(800, 600, 'DirectBox'));

    expect(tunnel.state).toBe(TunnelState.OPEN);
    expect(instrs.some(([op, a]) => op === 'size' && a[1] === '800' && a[2] === '600')).toBe(true);
    expect(instrs.some(([op, a]) => op === 'name' && a[0] === 'DirectBox')).toBe(true);

    // Deliver an empty first frame so subsequent `sync` requests incremental updates
    feed(new Uint8Array([0, 0, 0, 0]));

    // Outbound Guacamole `mouse` and `sync` coalesce in one microtask: PointerEvent (5) + FramebufferUpdateRequest (3)
    wsSent.length = 0;
    tunnel.sendMessage('mouse', 50, 60, 1);
    tunnel.sendMessage('sync', 12345);
    await Promise.resolve();
    expect(wsSent).toHaveLength(1);
    expect(wsSent[0]?.[0]).toBe(5); // PointerEvent (6 bytes)
    expect(wsSent[0]?.[6]).toBe(3); // FramebufferUpdateRequest (10 bytes)
    tunnel.disconnect();
    expect(tunnel.state).toBe(TunnelState.CLOSED);
  });

  it('verifies native Swift/Kotlin TCP_NODELAY and CI paths-ignore quota contracts', () => {
    expect(swiftPinnedTlsSrc).toContain('tcpOptions.noDelay = true');
    expect(swiftPinnedTlsSrc).toContain('@objc func openTcp(');
    expect(ktPinnedTlsPluginSrc).toContain('sock.tcpNoDelay = true');
    expect(ktPinnedTlsPluginSrc).toContain('fun openTcp(');
    expect(iosWorkflowSrc).toContain('**.test.ts');
    expect(iosWorkflowSrc).toContain('app/src/bench/**');
    expect(androidWorkflowSrc).toContain('**.test.ts');
  });
});

describe('v2.1 Opt-7 (Worker TileDecodePool) & Opt-8 (Opaque Primary Canvas)', () => {
  it('Opt-7: offloads visible tile decoding to TileDecodePool and closes late cancelled bitmaps', async () => {
    const received: TileWorkerRequest[] = [];
    const mockWorker: TileWorkerLike = {
      onmessage: null,
      onerror: null,
      postMessage(msg) {
        received.push(msg);
      },
      terminate() {
        // no-op
      },
    };
    const pool = new TileDecodePool(mockWorker);
    let layerDraws = 0;
    let closedCount = 0;
    const layer: LayerLike = {
      width: 1280,
      height: 720,
      x: 0,
      y: 0,
      drawImage: () => {
        layerDraws++;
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
      drawImage: () => undefined,
      flush: (cb) => cb?.(),
      cancel: () => undefined,
    };

    const adapter = new SafeDisplayAdapter(display, {
      directLayerFlush: true,
      tileDecodePool: pool,
    });

    const stream: StreamLike = { onblob: null, onend: null };
    display.drawStream(layer, 0, 0, stream, 'image/jpeg');
    stream.onblob?.('QUFB');
    stream.onend?.();
    display.flush(() => undefined, 1000, 1);

    expect(adapter.workerTileDecodes).toBe(1);
    expect(received[0]?.type).toBe('decode');

    // Simulate worker posting back a transferable ImageBitmap
    const decodeReq = received[0];
    if (decodeReq && decodeReq.type === 'decode') {
      mockWorker.onmessage?.({
        data: {
          type: 'ok',
          id: decodeReq.id,
          bitmap: {
            width: 64,
            height: 64,
            close: () => {
              closedCount++;
            },
          } as unknown as ImageBitmap,
        } as TileWorkerResponse,
      });
    }
    await new Promise((r) => setTimeout(r, 0));
    expect(layerDraws).toBe(1);
    expect(closedCount).toBe(1); // bitmap closed in finally after draw!

    // Cancel a second job before worker responds: late bitmap must be closed immediately (0 leaks).
    const job2 = pool.decode('image/jpeg', ['QUFB']);
    job2.cancel();
    await expect(job2.promise).rejects.toThrow();
    const lateReq = received.find((m) => m.type === 'decode' && m.id === 2);
    expect(lateReq).toBeDefined();
    let lateClosed = 0;
    mockWorker.onmessage?.({
      data: {
        type: 'ok',
        id: 2,
        bitmap: {
          width: 32,
          height: 32,
          close: () => {
            lateClosed++;
          },
        } as unknown as ImageBitmap,
      } as TileWorkerResponse,
    });
    expect(lateClosed).toBe(1);
    adapter.dispose();
    pool.dispose();
  });

  it('Opt-8: withOpaquePrimaryCanvas injects alpha:false only on the first 2D context and restores prototype', () => {
    const g = globalThis as unknown as {
      HTMLCanvasElement?: { prototype: { getContext: unknown } };
    };
    const prevCtor = g.HTMLCanvasElement;
    const seenOpts: Array<unknown> = [];
    const origGetContext = function (id: string, opts?: unknown) {
      seenOpts.push({ id, opts });
      return {};
    };
    g.HTMLCanvasElement = { prototype: { getContext: origGetContext } };

    try {
      withOpaquePrimaryCanvas(() => {
        const canvasCtor = g.HTMLCanvasElement;
        if (!canvasCtor) throw new Error('expected HTMLCanvasElement stub');
        const proto = canvasCtor.prototype.getContext as (id: string, opts?: unknown) => unknown;
        proto.call({}, '2d'); // 1st: default_layer -> gets { alpha: false }
        proto.call({}, '2d'); // 2nd: cursor layer -> untouched!
      }, true);

      expect(seenOpts).toEqual([
        { id: '2d', opts: { alpha: false } },
        { id: '2d', opts: undefined },
      ]);
      expect(g.HTMLCanvasElement.prototype.getContext).toBe(origGetContext);
    } finally {
      if (prevCtor === undefined) delete g.HTMLCanvasElement;
      else g.HTMLCanvasElement = prevCtor;
    }
  });
});

describe('v2.1 Daily-Driver UX: Cmd-to-Ctrl Auto & Per-Device Layout Profiles', () => {
  it('resolves commandKey=auto to Ctrl on Apple devices and Super elsewhere', () => {
    expect(resolveCommandKeyMode('auto', true)).toBe('ctrl');
    expect(resolveCommandKeyMode('auto', false)).toBe('super');
    expect(resolveCommandKeyMode('super', true)).toBe('super');
    expect(resolveCommandKeyMode('ctrl', false)).toBe('ctrl');

    const cmdC = [
      { keysym: KEYSYM.Super_L, pressed: true },
      { keysym: 0x63, pressed: true },
      { keysym: 0x63, pressed: false },
      { keysym: KEYSYM.Super_L, pressed: false },
    ];
    expect(mapCommandKey(cmdC, 'auto', true).map((e) => e.keysym)).toEqual([
      KEYSYM.Control_L,
      0x63,
      0x63,
      KEYSYM.Control_L,
    ]);
    expect(mapCommandKey(cmdC, 'auto', false)).toEqual(cmdC);
  });

  it('tailors default settings cleanly for iPhone Duo, iPad tablets, and standard phones', () => {
    expect(classifyDeviceProfile({ width: 466, height: 678 }, 'outer')).toBe('duo');
    expect(classifyDeviceProfile({ width: 1366, height: 1024 }, 'none')).toBe('tablet');
    expect(classifyDeviceProfile({ width: 393, height: 852 }, 'none')).toBe('phone');

    expect(deviceProfileDefaults('duo').pointerMode).toBe('trackpad');
    expect(deviceProfileDefaults('tablet').commandKey).toBe('auto');
    expect(deviceProfileDefaults('tablet').pointerMode).toBe('direct');
    expect(deviceProfileDefaults('phone').quality).toBe('fast');
  });
});
