/**
 * Wake-on-LAN (WoL) MAC address parsing, formatting, and AMD magic packet construction (v2.3).
 *
 * A standard Wake-on-LAN magic packet is exactly 102 bytes:
 *   - 6 synchronization bytes of `0xff`
 *   - 16 consecutive repetitions of the target host's 6-byte IEEE 802 MAC address
 */

const MAC_BARE_RE = /^[0-9a-fA-F]{12}$/;
const MAC_COLON_RE = /^(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}$/;
const MAC_HYPHEN_RE = /^(?:[0-9a-fA-F]{2}-){5}[0-9a-fA-F]{2}$/;

/**
 * Parses a MAC address in `AA:BB:CC:DD:EE:FF`, `AA-BB-CC-DD-EE-FF`, or `AABBCCDDEEFF`
 * format (case-insensitive) into 6 raw bytes. Returns `null` for any invalid input.
 */
export function parseMacAddress(input: string): Uint8Array<ArrayBuffer> | null {
  const trimmed = input.trim();
  if (!MAC_BARE_RE.test(trimmed) && !MAC_COLON_RE.test(trimmed) && !MAC_HYPHEN_RE.test(trimmed)) {
    return null;
  }
  const hex = trimmed.length === 12 ? trimmed : trimmed.replace(/[:-]/g, '');
  const bytes = new Uint8Array(6);
  for (let i = 0; i < 6; i++) {
    bytes[i] = Number.parseInt(hex.slice(i * 2, i * 2 + 2), 16);
  }
  return bytes;
}

/**
 * Formats a 6-byte MAC address as canonical uppercase colon-separated hex (`AA:BB:CC:DD:EE:FF`).
 */
export function formatMacAddress(mac: Uint8Array): string {
  if (mac.byteLength !== 6) {
    throw new RangeError(`Expected 6-byte MAC address, got ${mac.byteLength} bytes`);
  }
  return Array.from(mac, (b) => b.toString(16).padStart(2, '0').toUpperCase()).join(':');
}

/**
 * Builds the standard 102-byte Wake-on-LAN magic packet (`6 × 0xff` followed by `16 × MAC`).
 * Throws if `mac` is not a valid MAC string or 6-byte `Uint8Array`.
 */
export function buildWolMagicPacket(mac: string | Uint8Array): Uint8Array<ArrayBuffer> {
  const bytes = typeof mac === 'string' ? parseMacAddress(mac) : mac.byteLength === 6 ? mac : null;
  if (!bytes) {
    throw new Error('Invalid MAC address (expected 6 bytes or AA:BB:CC:DD:EE:FF)');
  }
  const packet = new Uint8Array(102);
  packet.fill(0xff, 0, 6);
  for (let i = 0; i < 16; i++) {
    packet.set(bytes, 6 + i * 6);
  }
  return packet;
}
