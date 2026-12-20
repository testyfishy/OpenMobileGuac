/**
 * OpenMobileGuac v2.2.1 Hardening & Compatibility Test Suite:
 * - RFC 1321 MD5 & NIST FIPS 197 AES-128-ECB vectors + macOS Screen Sharing ARD (30) handshake
 * - VeNCrypt (19) TLS upgrade handshake + transparent iOS `RECONNECT_TLS_CAPABLE` fallback
 * - TigerVNC Fence (-312 / msg 248) echo & client RTT probe + DesktopName (-307)
 * - ExtendedClipboard (-320) UTF-8 (emoji & CJK) inbound & outbound zlib round-trip
 * - Microtask outbound coalescing (10 rapid events -> 1 wire write)
 * - Native Swift/Kotlin connect timeout, 4-chunk pipelining, and TLS upgrade contracts
 */

import { describe, expect, it } from 'vitest';
import swiftPinnedTlsSrc from '../../../plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/PinnedTlsPlugin.swift?raw';
import ktPinnedTlsPluginSrc from '../../../plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/PinnedTlsPlugin.kt?raw';
import Guacamole from '../../vendor/guacamole-common-js/index.js';
import type { NativeTcpEvent, PinnedTlsPlugin } from '../tls/plugin.ts';
import { TunnelState } from '../transport/TunnelLike.ts';
import { aes128EcbEncrypt, computeArdResponse, md5, modPow } from './ardAuth.ts';
import { parseDirectVncTarget } from './directVncUrl.ts';
import { DirectVncTunnel } from './DirectVncTunnel.ts';
import { RFB_ENCODING, RFB_SECURITY, RfbClient, VENCRYPT_SUBTYPE } from './RfbProtocol.ts';
import { vncDesEncryptChallenge } from './vncDes.ts';
import { deflateStoredZlib, ZlibInflater } from './zlibInflate.ts';
import { bytesToBase64 } from '../../session/transfer/savedFiles.ts';

function toHex(b: Uint8Array): string {
  return [...b].map((x) => x.toString(16).padStart(2, '0')).join('');
}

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

describe('v2.2.1 ARD (macOS Screen Sharing, Security Type 30) Crypto & Handshake', () => {
  it('matches official RFC 1321 MD5 and NIST FIPS 197 AES-128-ECB test vectors', () => {
    expect(toHex(md5(new Uint8Array(0)))).toBe('d41d8cd98f00b204e9800998ecf8427e');
    expect(toHex(md5(new TextEncoder().encode('abc')))).toBe('900150983cd24fb0d6963f7d28e17f72');
    expect(toHex(md5(new TextEncoder().encode('message digest')))).toBe(
      'f96b697d7cb7938d525a2f31aaf161d0',
    );

    // NIST FIPS 197 Appendix B test vector
    const key = new Uint8Array([
      0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f,
      0x3c,
    ]);
    const pt = new Uint8Array([
      0x32, 0x43, 0xf6, 0xa8, 0x88, 0x5a, 0x30, 0x8d, 0x31, 0x31, 0x98, 0xa2, 0xe0, 0x37, 0x07,
      0x34,
    ]);
    expect(toHex(aes128EcbEncrypt(key, pt))).toBe('3925841d02dc09fbdc118597196a0b32');
    expect(modPow(3n, 200n, 50n)).toBe(1n);
  });

  it('completes RFB 3.8 ARD (30) Diffie-Hellman authentication handshake cleanly', () => {
    const sent: Uint8Array[] = [];
    let readyName = '';
    const errors: string[] = [];
    const client = new RfbClient({
      username: 'alice',
      password: 'mac-password',
      callbacks: {
        sendBytes: (b) => sent.push(b),
        onReady: (info) => {
          readyName = info.name;
        },
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onError: (m) => errors.push(m),
      },
    });

    client.feed(new TextEncoder().encode('RFB 003.008\n'));
    client.feed(new Uint8Array([1, RFB_SECURITY.ARD]));
    expect(sent[1]).toEqual(new Uint8Array([RFB_SECURITY.ARD]));

    // Server sends generator=2, keyLen=16, prime(16), serverPub(16)
    const prime = new Uint8Array(16).fill(0xff);
    prime[15] = 0xeb;
    const serverPub = new Uint8Array(16).fill(0x11);
    const ardMsg = new Uint8Array(4 + 32);
    const dv = new DataView(ardMsg.buffer);
    dv.setUint16(0, 2, false);
    dv.setUint16(2, 16, false);
    ardMsg.set(prime, 4);
    ardMsg.set(serverPub, 20);
    client.feed(ardMsg);

    // Client sends 128-byte AES ciphertext + 16-byte clientPub = 144 bytes
    expect(sent[2]?.byteLength).toBe(144);
    const direct = computeArdResponse({
      generator: 2,
      prime,
      serverPub,
      username: 'alice',
      password: 'mac-password',
      privateKeyBytes: new Uint8Array(16).fill(7),
    });
    expect(direct.byteLength).toBe(144);

    // Server approves SecurityResult OK + ServerInit
    client.feed(new Uint8Array([0, 0, 0, 0]));
    client.feed(buildServerInit(1440, 900, 'MacBookPro'));
    expect(errors).toEqual([]);
    expect(readyName).toBe('MacBookPro');
  });
});

describe('v2.2.1 VeNCrypt (19) TLS Upgrade, Fence, DesktopName & UTF-8 ExtendedClipboard', () => {
  it('negotiates VeNCrypt 0.2 -> X509Vnc (261) -> STARTTLS -> VNC DES challenge cleanly', () => {
    const sent: Uint8Array[] = [];
    let tlsRequested = false;
    let ready = false;
    const client = new RfbClient({
      password: 'secret',
      tlsUpgradeSupported: true,
      callbacks: {
        sendBytes: (b) => sent.push(b),
        onReady: () => {
          ready = true;
        },
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onTlsUpgrade: () => {
          tlsRequested = true;
        },
        onError: (m) => {
          throw new Error(m);
        },
      },
    });

    client.feed(new TextEncoder().encode('RFB 003.008\n'));
    client.feed(new Uint8Array([1, RFB_SECURITY.VENCRYPT]));
    client.feed(new Uint8Array([0, 2])); // VeNCrypt 0.2
    client.feed(new Uint8Array([0])); // version accepted
    const subs = new Uint8Array(1 + 4);
    subs[0] = 1;
    new DataView(subs.buffer).setUint32(1, VENCRYPT_SUBTYPE.X509_VNC, false);
    client.feed(subs);
    client.feed(new Uint8Array([1])); // subtype accepted -> trigger STARTTLS

    expect(tlsRequested).toBe(true);
    client.resumeAfterTlsUpgrade();

    const challenge = new Uint8Array(16).fill(0x33);
    client.feed(challenge);
    expect(sent[sent.length - 1]).toEqual(vncDesEncryptChallenge(challenge, 'secret'));

    client.feed(new Uint8Array([0, 0, 0, 0]));
    client.feed(buildServerInit(1280, 720, 'SecureTigerVNC'));
    expect(ready).toBe(true);
  });

  it('transparently retries with tlsUpgradeCapable on iOS RECONNECT_TLS_CAPABLE', async () => {
    let tcpListener: ((ev: NativeTcpEvent) => void) | null = null;
    const openCalls: Array<{ tlsUpgradeCapable?: boolean }> = [];
    let activeId = '';

    const fakePlugin: PinnedTlsPlugin = {
      inspect: async () => ({ der: '' }),
      request: async () => ({ status: 200, headers: {}, data: '' }),
      systemRequest: async () => ({ status: 200, headers: {}, data: '' }),
      openSocket: async () => undefined,
      send: async () => undefined,
      ack: async () => undefined,
      closeSocket: async () => undefined,
      addListener: (async (_name: string, fn: (ev: NativeTcpEvent) => void) => {
        tcpListener = fn;
        return { remove: async () => undefined };
      }) as unknown as PinnedTlsPlugin['addListener'],
      openTcp: async (opts) => {
        activeId = opts.id;
        openCalls.push({ tlsUpgradeCapable: opts.tlsUpgradeCapable });
        return undefined;
      },
      sendTcp: async () => undefined,
      ackTcp: async () => undefined,
      upgradeTcpTls: async () => {
        if (!openCalls[openCalls.length - 1]?.tlsUpgradeCapable) {
          throw Object.assign(new Error('Needs stream task'), { code: 'RECONNECT_TLS_CAPABLE' });
        }
      },
      closeTcp: async () => undefined,
    };

    const target = parseDirectVncTarget('192.168.1.20:5900');
    if (!target) throw new Error('expected target');
    const tunnel = new DirectVncTunnel({
      target,
      nativePlugin: fakePlugin,
      makeStatus: (code, msg) => new Guacamole.Status(code, msg),
    });
    tunnel.connect();
    await new Promise((r) => setTimeout(r, 10));

    const emitData = (bytes: Uint8Array) =>
      tcpListener?.({ id: activeId, type: 'data', data: bytesToBase64(bytes) });

    // Drive first attempt to VeNCrypt STARTTLS -> triggers RECONNECT_TLS_CAPABLE -> automatic retry!
    const subs = new Uint8Array(5);
    subs[0] = 1;
    new DataView(subs.buffer).setUint32(1, VENCRYPT_SUBTYPE.TLS_NONE, false);
    emitData(new TextEncoder().encode('RFB 003.008\n'));
    emitData(new Uint8Array([1, RFB_SECURITY.VENCRYPT, 0, 2, 0]));
    emitData(subs);
    emitData(new Uint8Array([1]));

    await new Promise((r) => setTimeout(r, 20));
    expect(openCalls).toHaveLength(2);
    expect(openCalls[0]?.tlsUpgradeCapable).toBeUndefined();
    expect(openCalls[1]?.tlsUpgradeCapable).toBe(true);

    // Drive second attempt (tlsUpgradeCapable=true) to completion!
    emitData(new TextEncoder().encode('RFB 003.008\n'));
    emitData(new Uint8Array([1, RFB_SECURITY.VENCRYPT, 0, 2, 0]));
    emitData(subs);
    emitData(new Uint8Array([1]));
    await new Promise((r) => setTimeout(r, 10));
    emitData(new Uint8Array([0, 0, 0, 0]));
    emitData(buildServerInit(1024, 768, 'VeNCryptHost'));

    expect(tunnel.state).toBe(TunnelState.OPEN);
    tunnel.disconnect();
  });

  it('handles Fence (248) echo + live RTT measurement, DesktopName (-307), UTF-8 ExtendedClipboard (-320), and outbound coalescing', async () => {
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

    const rttSamples: number[] = [];
    const target = parseDirectVncTarget('ws://127.0.0.1:6080');
    if (!target) throw new Error('expected target');
    const tunnel = new DirectVncTunnel({
      target,
      makeStatus: (code, msg) => new Guacamole.Status(code, msg),
      createWebSocket: () => fakeWs,
    });
    tunnel.attachDisplaySink({
      blitRgba: () => undefined,
      fillRect: () => undefined,
      copyRect: () => undefined,
      drawJpeg: () => undefined,
      setCursor: () => undefined,
      onRttSample: (ms) => rttSamples.push(ms),
    });

    const names: string[] = [];
    const clipBlobs: string[] = [];
    tunnel.oninstruction = (op, args) => {
      if (op === 'name' && args[0]) names.push(args[0]);
      if (op === 'blob' && args[1]) clipBlobs.push(args[1]);
    };

    tunnel.connect();
    const feed = (b: Uint8Array) => onMsg?.({ data: b.slice().buffer as ArrayBuffer });
    feed(new TextEncoder().encode('RFB 003.008\n'));
    feed(new Uint8Array([1, 1, 0, 0, 0, 0]));
    feed(buildServerInit(800, 600, 'Initial'));

    // 1. Server Fence Request (flags = 0x80000001, payload "ping") -> client echoes without request bit!
    wsSent.length = 0;
    const srvFence = new Uint8Array(13);
    srvFence[0] = 248;
    new DataView(srvFence.buffer).setUint32(4, 0x80000001, false);
    srvFence[8] = 4;
    srvFence.set([112, 105, 110, 103], 9);
    feed(srvFence);
    await Promise.resolve();
    const fenceEcho = wsSent[0];
    if (!fenceEcho) throw new Error('expected fence echo');
    expect(fenceEcho[0]).toBe(248);
    expect(new DataView(fenceEcho.buffer).getUint32(4, false)).toBe(1);

    // 2. Server Fence Reply (response to our timestamped ping) -> updates live HUD RTT!
    const pingReply = new Uint8Array(17);
    pingReply[0] = 248;
    new DataView(pingReply.buffer).setUint32(4, 0, false);
    pingReply[8] = 8;
    new DataView(pingReply.buffer).setFloat64(9, performance.now() - 18, false);
    feed(pingReply);
    expect(rttSamples.length).toBe(1);
    expect(rttSamples[0]).toBeGreaterThanOrEqual(10);
    expect(rttSamples[0]).toBeLessThan(500);

    // 3. Dynamic DesktopName (-307) pseudo-rect inside FramebufferUpdate
    const newName = new TextEncoder().encode('Renamed Desktop 🚀');
    const nameUpdate = new Uint8Array(4 + 12 + 4 + newName.byteLength);
    const ndv = new DataView(nameUpdate.buffer);
    nameUpdate[0] = 0;
    ndv.setUint16(2, 1, false);
    ndv.setInt32(12, RFB_ENCODING.DESKTOP_NAME, false);
    ndv.setUint32(16, newName.byteLength, false);
    nameUpdate.set(newName, 20);
    feed(nameUpdate);
    expect(names).toContain('Renamed Desktop 🚀');

    // 4. ExtendedClipboard (-320) CAPS + UTF-8 PROVIDE ("Hello 🚀 日本語")
    const caps = new Uint8Array(16);
    caps[0] = 3;
    new DataView(caps.buffer).setInt32(4, -8, false);
    new DataView(caps.buffer).setUint32(8, ((1 << 24) | 1) >>> 0, false);
    feed(caps);
    await Promise.resolve();
    expect(tunnel.getRfbStats().extendedClipboard).toBe(true);

    const utf8Text = new TextEncoder().encode('Hello 🚀 日本語');
    const inner = new Uint8Array(4 + utf8Text.byteLength + 1);
    new DataView(inner.buffer).setUint32(0, utf8Text.byteLength + 1, false);
    inner.set(utf8Text, 4);
    const zipped = deflateStoredZlib(inner);
    const provide = new Uint8Array(8 + 4 + zipped.byteLength);
    provide[0] = 3;
    new DataView(provide.buffer).setInt32(4, -(4 + zipped.byteLength), false);
    new DataView(provide.buffer).setUint32(8, ((1 << 28) | 1) >>> 0, false);
    provide.set(zipped, 12);
    feed(provide);
    expect(clipBlobs.length).toBeGreaterThan(0);

    // Outbound UTF-8 clipboard -> verify valid zlib payload round-trips cleanly!
    wsSent.length = 0;
    const outB64 = bytesToBase64(new TextEncoder().encode('Paste 🎯 测试'));
    tunnel.sendMessage('clipboard', '99', 'text/plain');
    tunnel.sendMessage('blob', '99', outB64);
    tunnel.sendMessage('end', '99');
    await Promise.resolve();
    const outCut = wsSent[0];
    if (!outCut) throw new Error('expected outbound clipboard');
    expect(outCut[0]).toBe(6);
    const outSignedLen = new DataView(outCut.buffer).getInt32(4, false);
    expect(outSignedLen).toBeLessThan(0);
    const outInflated = new ZlibInflater().inflate(outCut.subarray(12));
    const outStrLen = new DataView(outInflated.buffer).getUint32(0, false);
    expect(new TextDecoder('utf-8').decode(outInflated.subarray(4, 4 + outStrLen - 1))).toBe(
      'Paste 🎯 测试',
    );

    // 5. Microtask outbound coalescing: 10 rapid pointer moves collapse into 1 wire write!
    wsSent.length = 0;
    for (let i = 0; i < 10; i++) tunnel.sendMessage('mouse', i * 10, i * 5, 0);
    await Promise.resolve();
    expect(wsSent).toHaveLength(1);
    expect(wsSent[0]?.byteLength).toBe(60); // 10 * 6-byte PointerEvent

    tunnel.disconnect();
  });

  it('verifies native Swift & Kotlin connect timeout, 4-chunk pipelining, and TLS upgrade contracts', () => {
    expect(swiftPinnedTlsSrc).toContain('TCP connect timed out');
    expect(swiftPinnedTlsSrc).toContain('maxInFlightReads = 4');
    expect(swiftPinnedTlsSrc).toContain('@objc func upgradeTcpTls(');
    expect(swiftPinnedTlsSrc).toContain('startSecureConnection()');

    expect(ktPinnedTlsPluginSrc).toContain('Semaphore(4)');
    expect(ktPinnedTlsPluginSrc).toContain('fun upgradeTcpTls(');
    expect(ktPinnedTlsPluginSrc).toContain('.startHandshake()');
  });
});
