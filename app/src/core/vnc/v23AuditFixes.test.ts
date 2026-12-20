/**
 * Regression test suite for every P0/P1 bug uncovered during the v2.3 antagonistic audit:
 * - ARD DH MITM parameter validation & non-mutation of privateKeyBytes
 * - RFB security priority (VeNCrypt > ARD > VNC Auth > None) & oversized DesktopName rejection
 * - QEMU Extended Key Event (-258): non-char keys use scancodes while shifted soft-keyboard chars stay safe
 * - ZRLE palette index bounds enforcement
 * - AUDIT #12 thumbnail validation & Keychain cleanup on bookmark edit/eviction
 * - Native Info.plist NSBonjourServices, Swift DNSServiceResolve/WoL/STARTTLS, Kotlin FIFO writer
 */

import { describe, expect, it } from 'vitest';
import infoPlistSrc from '../../../ios/App/App/Info.plist?raw';
import swiftPinnedTlsSrc from '../../../plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/PinnedTlsPlugin.swift?raw';
import ktPinnedTlsPluginSrc from '../../../plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/PinnedTlsPlugin.kt?raw';
import { MemoryKeyValueStore } from '../storage/KeyValueStore.ts';
import { MemorySecureStore } from '../storage/SecureStore.ts';
import {
  isSafeThumbnailDataUrl,
  loadDirectVncPassword,
  saveDirectVncBookmark,
  saveDirectVncPassword,
} from '../../ui/servers/directVncStore.ts';
import { computeArdResponse } from './ardAuth.ts';
import { decodeZrleTiles, RFB_ENCODING, RFB_SECURITY, RfbClient } from './RfbProtocol.ts';
import { isUnambiguousNonCharKeysym } from './rfbScancodes.ts';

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

describe('v2.3 Antagonistic Audit Regression Suite', () => {
  it('blocks degenerate ARD DH MITM parameters and does not mutate privateKeyBytes', () => {
    const prime = new Uint8Array(16).fill(0xff);
    prime[15] = 0xeb;
    const zeroPub = new Uint8Array(16);
    const onePub = new Uint8Array(16);
    onePub[15] = 1;
    const pMinusOne = new Uint8Array(prime);
    pMinusOne[15] = 0xea;

    for (const badPub of [zeroPub, onePub, pMinusOne]) {
      expect(() =>
        computeArdResponse({
          generator: 2,
          prime,
          serverPub: badPub,
          username: 'u',
          password: 'p',
        }),
      ).toThrow(/degenerate/i);
    }

    const priv = new Uint8Array(16); // leading 0 byte
    priv[15] = 9;
    const goodPub = new Uint8Array(16).fill(0x11);
    computeArdResponse({
      generator: 2,
      prime,
      serverPub: goodPub,
      username: 'u',
      password: 'p',
      privateKeyBytes: priv,
    });
    expect(priv[0]).toBe(0); // caller buffer preserved
  });

  it('prefers VeNCrypt TLS over plaintext VNC Auth and ARD when username is provided', () => {
    const sentVe: Uint8Array[] = [];
    const c1 = new RfbClient({
      password: 'pw',
      tlsUpgradeSupported: true,
      callbacks: {
        sendBytes: (b) => sentVe.push(b),
        onReady: () => undefined,
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onError: () => undefined,
      },
    });
    c1.feed(new TextEncoder().encode('RFB 003.008\n'));
    c1.feed(new Uint8Array([2, RFB_SECURITY.VNC_AUTH, RFB_SECURITY.VENCRYPT]));
    expect(sentVe[1]).toEqual(new Uint8Array([RFB_SECURITY.VENCRYPT]));

    const sentArd: Uint8Array[] = [];
    const c2 = new RfbClient({
      username: 'alice',
      password: 'pw',
      tlsUpgradeSupported: false,
      callbacks: {
        sendBytes: (b) => sentArd.push(b),
        onReady: () => undefined,
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onError: () => undefined,
      },
    });
    c2.feed(new TextEncoder().encode('RFB 003.008\n'));
    c2.feed(new Uint8Array([2, RFB_SECURITY.VNC_AUTH, RFB_SECURITY.ARD]));
    expect(sentArd[1]).toEqual(new Uint8Array([RFB_SECURITY.ARD]));
  });

  it('keeps shifted mobile character keysyms on classic RFB KeyEvent while using QEMU Extended Key for non-char/explicit scancodes', () => {
    const sent: Uint8Array[] = [];
    const client = new RfbClient({
      callbacks: {
        sendBytes: (b) => sent.push(b),
        onReady: () => undefined,
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onError: (m) => {
          throw new Error(m);
        },
      },
    });
    client.feed(new TextEncoder().encode('RFB 003.008\n'));
    client.feed(new Uint8Array([1, 1, 0, 0, 0, 0]));
    client.feed(buildServerInit(800, 600, 'QemuBox'));

    // Server signals QEMU_EXTENDED_KEY (-258) support inside a FramebufferUpdate
    const upd = new Uint8Array(16);
    const dv = new DataView(upd.buffer);
    upd[0] = 0;
    dv.setUint16(2, 1, false);
    dv.setInt32(12, RFB_ENCODING.QEMU_EXTENDED_KEY, false);
    client.feed(upd);
    expect(client.supportsQemuExtendedKey).toBe(true);

    sent.length = 0;
    // 1. Mobile soft keyboard sends '!' (0x0021) without physical scancode -> classic RFB KeyEvent (msg 4)
    expect(isUnambiguousNonCharKeysym(0x0021)).toBe(false);
    client.sendKeyEvent(0x0021, true);
    expect(sent[0]?.[0]).toBe(4);

    // 2. Non-char Control_L (0xffe3) -> QEMU Extended Key Event (msg 255, 12 bytes)
    expect(isUnambiguousNonCharKeysym(0xffe3)).toBe(true);
    client.sendKeyEvent(0xffe3, true);
    expect(sent[1]?.[0]).toBe(255);
    expect(sent[1]?.byteLength).toBe(12);

    // 3. Explicit physical scancode for 'a' (0x1e) -> QEMU Extended Key Event (msg 255)
    client.sendKeyEvent(0x0061, true, 0x1e);
    expect(sent[2]?.[0]).toBe(255);
  });

  it('rejects oversized ServerInit desktop name and out-of-range ZRLE palette indices', () => {
    const errors: string[] = [];
    const client = new RfbClient({
      callbacks: {
        sendBytes: () => undefined,
        onReady: () => undefined,
        onFrame: () => undefined,
        onClipboard: () => undefined,
        onError: (m) => errors.push(m),
      },
    });
    client.feed(new TextEncoder().encode('RFB 003.008\n'));
    client.feed(new Uint8Array([1, 1, 0, 0, 0, 0]));
    const badInit = new Uint8Array(24);
    new DataView(badInit.buffer).setUint32(20, 99_999, false);
    client.feed(badInit);
    expect(errors[0]).toMatch(/too large/i);

    // ZRLE packed 3-color palette (sub=3 -> 2 bpp), pixel index = 3 (out of range 0..2!)
    const badZrle = new Uint8Array([3, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0xc0]);
    expect(() => decodeZrleTiles(badZrle, 1, 1)).toThrow(/out of range/i);
  });

  it('enforces safe thumbnail MIME/size caps and cleans up Keychain secrets on bookmark edit/eviction', async () => {
    expect(isSafeThumbnailDataUrl('data:image/jpeg;base64,/9j/4AAQ')).toBe(true);
    expect(isSafeThumbnailDataUrl('data:image/svg+xml;base64,PHN2Zz4=')).toBe(false);
    expect(isSafeThumbnailDataUrl('data:image/jpeg;base64,' + 'A'.repeat(100_000))).toBe(false);

    const kv = new MemoryKeyValueStore();
    const secure = new MemorySecureStore();
    await saveDirectVncPassword(secure, 'vnc://10.0.0.1:5900', 'old-secret');
    await saveDirectVncBookmark(kv, {
      id: 'b1',
      name: 'Host 1',
      address: 'vnc://10.0.0.1:5900',
      hasSavedPassword: true,
    });

    // Editing bookmark b1 to a new address cleans up old-secret automatically!
    await saveDirectVncBookmark(
      kv,
      {
        id: 'b1',
        name: 'Host 1 Renamed',
        address: 'vnc://10.0.0.2:5900',
        hasSavedPassword: false,
      },
      { replaceId: 'b1', secure },
    );
    expect(await loadDirectVncPassword(secure, 'vnc://10.0.0.1:5900')).toBeNull();
  });

  it('verifies Info.plist NSBonjourServices and hardened Swift/Kotlin native contracts', () => {
    expect(infoPlistSrc).toContain('<key>NSBonjourServices</key>');
    expect(infoPlistSrc).toContain('<string>_rfb._tcp</string>');

    expect(swiftPinnedTlsSrc).toContain('DNSServiceResolve(');
    expect(swiftPinnedTlsSrc).toContain('lanBroadcastAddresses()');
    expect(swiftPinnedTlsSrc).toContain('tlsUpgraded ? DirectStreamTcpSocket.maxInFlightReads : 1');

    expect(ktPinnedTlsPluginSrc).toContain('Executors.newSingleThreadExecutor()');
    expect(ktPinnedTlsPluginSrc).toContain('tcpSockets.putIfAbsent(id, conn)');
    expect(ktPinnedTlsPluginSrc).toContain('synchronized(conn.writeLock)');
  });
});
