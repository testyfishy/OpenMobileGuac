/**
 * OpenMobileGuac v2.3 Wake-on-LAN & LAN VNC Discovery Test Suite:
 * - MAC address parsing (`AA:BB:CC:DD:EE:FF`, `AA-BB-CC-DD-EE-FF`, `AABBCCDDEEFF`, invalid inputs)
 * - Canonical uppercase MAC formatting
 * - 102-byte Wake-on-LAN magic packet layout (`6 × 0xff` + `16 × 6-byte MAC`)
 * - Native Swift & Kotlin plugin contracts (`sendWol`, `discoverVncHosts`, UDP broadcast, mDNS/NSD)
 */

import { describe, expect, it } from 'vitest';
import swiftPinnedTlsSrc from '../../../plugins/omg-pinned-tls/ios/Sources/PinnedTlsPlugin/PinnedTlsPlugin.swift?raw';
import ktPinnedTlsPluginSrc from '../../../plugins/omg-pinned-tls/android/src/main/java/io/github/testyfishy/omg/pinnedtls/PinnedTlsPlugin.kt?raw';
import type { DiscoveredVncHost, PinnedTlsPlugin } from '../tls/plugin.ts';
import { buildWolMagicPacket, formatMacAddress, parseMacAddress } from './wolPacket.ts';

describe('v2.3 Wake-on-LAN MAC Parsing & Magic Packet Builder', () => {
  const expectedBytes = new Uint8Array([0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff]);

  it('parses colon, hyphen, and bare 12-hex MAC formats case-insensitively', () => {
    expect(parseMacAddress('AA:BB:CC:DD:EE:FF')).toEqual(expectedBytes);
    expect(parseMacAddress('aa:bb:cc:dd:ee:ff')).toEqual(expectedBytes);
    expect(parseMacAddress('Aa-bB-Cc-dD-Ee-fF')).toEqual(expectedBytes);
    expect(parseMacAddress('AABBCCDDEEFF')).toEqual(expectedBytes);
    expect(parseMacAddress('  aabbccddeeff  ')).toEqual(expectedBytes);
    expect(parseMacAddress('00:0a:1f:2b:3c:09')).toEqual(
      new Uint8Array([0x00, 0x0a, 0x1f, 0x2b, 0x3c, 0x09]),
    );
  });

  it('rejects invalid MAC lengths, bad hex digits, and mixed or unknown separators', () => {
    const invalidInputs = [
      '',
      'AA:BB:CC:DD:EE',
      'AA:BB:CC:DD:EE:FF:00',
      'AABBCCDDEEF',
      'AABBCCDDEEFF0',
      'GG:BB:CC:DD:EE:FF',
      'AA:BB-CC:DD:EE:FF',
      'AA.BB.CC.DD.EE.FF',
      'AA BB CC DD EE FF',
      'AA:BB:CC:DD:EE:F',
    ];
    for (const input of invalidInputs) {
      expect(parseMacAddress(input), `expected null for "${input}"`).toBeNull();
    }
  });

  it('formats 6-byte MAC addresses into canonical uppercase AA:BB:CC:DD:EE:FF', () => {
    expect(formatMacAddress(expectedBytes)).toBe('AA:BB:CC:DD:EE:FF');
    expect(formatMacAddress(new Uint8Array([0x00, 0x0a, 0x0f, 0x10, 0x99, 0xab]))).toBe(
      '00:0A:0F:10:99:AB',
    );
    expect(() => formatMacAddress(new Uint8Array(5))).toThrow();
    expect(() => formatMacAddress(new Uint8Array(7))).toThrow();
  });

  it('builds exact 102-byte magic packets (6x 0xff prefix + 16x MAC repeats)', () => {
    const macBytes = new Uint8Array([0x00, 0x11, 0x22, 0xaa, 0xbb, 0xcc]);
    const fromString = buildWolMagicPacket('00-11-22-aa-bb-cc');
    const fromBytes = buildWolMagicPacket(macBytes);

    expect(fromString.byteLength).toBe(102);
    expect(fromBytes).toEqual(fromString);

    for (let i = 0; i < 6; i++) {
      expect(fromString[i]).toBe(0xff);
    }
    for (let rep = 0; rep < 16; rep++) {
      const slice = fromString.subarray(6 + rep * 6, 6 + (rep + 1) * 6);
      expect(slice).toEqual(macBytes);
    }
  });

  it('throws cleanly on invalid MAC strings or wrong-length byte arrays', () => {
    expect(() => buildWolMagicPacket('not-a-mac')).toThrow(/Invalid MAC/i);
    expect(() => buildWolMagicPacket('AA:BB:CC:DD:EE')).toThrow(/Invalid MAC/i);
    expect(() => buildWolMagicPacket(new Uint8Array(4))).toThrow(/Invalid MAC/i);
    expect(() => buildWolMagicPacket(new Uint8Array(8))).toThrow(/Invalid MAC/i);
  });
});

describe('v2.3 Native Swift & Kotlin Wake-on-LAN and LAN VNC Discovery Contracts', () => {
  it('exposes DiscoveredVncHost and optional sendWol/discoverVncHosts on PinnedTlsPlugin', () => {
    const sampleHost: DiscoveredVncHost = {
      name: 'Workstation',
      host: 'Workstation.local',
      port: 5900,
    };
    const mockPlugin: Pick<PinnedTlsPlugin, 'sendWol' | 'discoverVncHosts'> = {
      sendWol: async () => undefined,
      discoverVncHosts: async () => ({ hosts: [sampleHost] }),
    };
    expect(mockPlugin.sendWol).toBeTypeOf('function');
    expect(mockPlugin.discoverVncHosts).toBeTypeOf('function');
  });

  it('verifies Swift PinnedTlsPlugin sendWol & discoverVncHosts implementation contracts', () => {
    expect(swiftPinnedTlsSrc).toContain('CAPPluginMethod(name: "sendWol"');
    expect(swiftPinnedTlsSrc).toContain('CAPPluginMethod(name: "discoverVncHosts"');
    expect(swiftPinnedTlsSrc).toContain('@objc func sendWol(');
    expect(swiftPinnedTlsSrc).toContain('SO_BROADCAST');
    expect(swiftPinnedTlsSrc).toContain('Darwin.sendto(');
    expect(swiftPinnedTlsSrc).toContain('@objc func discoverVncHosts(');
    expect(swiftPinnedTlsSrc).toContain('NWBrowser');
    expect(swiftPinnedTlsSrc).toContain('_rfb._tcp');
    expect(swiftPinnedTlsSrc).not.toContain('NetService(');
  });

  it('verifies Kotlin PinnedTlsPlugin sendWol & discoverVncHosts implementation contracts', () => {
    expect(ktPinnedTlsPluginSrc).toContain('fun sendWol(');
    expect(ktPinnedTlsPluginSrc).toContain('DatagramSocket');
    expect(ktPinnedTlsPluginSrc).toContain('broadcast = true');
    expect(ktPinnedTlsPluginSrc).toContain('fun discoverVncHosts(');
    expect(ktPinnedTlsPluginSrc).toContain('NsdManager');
    expect(ktPinnedTlsPluginSrc).toContain('_rfb._tcp.');
    expect(ktPinnedTlsPluginSrc).toContain('stopServiceDiscovery(');
  });
});
