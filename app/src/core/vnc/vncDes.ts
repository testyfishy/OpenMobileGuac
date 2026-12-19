/**
 * RFC 6143 §7.2.2 VNC Authentication DES cipher (pure TypeScript, zero dependencies).
 *
 * VNC Authentication takes an 8-byte ASCII password (zero-padded or truncated to 8 bytes),
 * **reverses the bit order within each byte** (historic RFB quirk), and encrypts the
 * 16-byte server challenge as two independent 8-byte DES-ECB blocks.
 */

const IP = [
  58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4, 62, 54, 46, 38, 30, 22, 14, 6, 64,
  56, 48, 40, 32, 24, 16, 8, 57, 49, 41, 33, 25, 17, 9, 1, 59, 51, 43, 35, 27, 19, 11, 3, 61, 53,
  45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7,
];

const FP = [
  40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31, 38, 6, 46, 14, 54, 22, 62, 30, 37,
  5, 45, 13, 53, 21, 61, 29, 36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27, 34, 2,
  42, 10, 50, 18, 58, 26, 33, 1, 41, 9, 49, 17, 57, 25,
];

const E = [
  32, 1, 2, 3, 4, 5, 4, 5, 6, 7, 8, 9, 8, 9, 10, 11, 12, 13, 12, 13, 14, 15, 16, 17, 16, 17, 18, 19,
  20, 21, 20, 21, 22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1,
];

const P = [
  16, 7, 20, 21, 29, 12, 28, 17, 1, 15, 23, 26, 5, 18, 31, 10, 2, 8, 24, 14, 32, 27, 3, 9, 19, 13,
  30, 6, 22, 11, 4, 25,
];

const PC1 = [
  57, 49, 41, 33, 25, 17, 9, 1, 58, 50, 42, 34, 26, 18, 10, 2, 59, 51, 43, 35, 27, 19, 11, 3, 60,
  52, 44, 36, 63, 55, 47, 39, 31, 23, 15, 7, 62, 54, 46, 38, 30, 22, 14, 6, 61, 53, 45, 37, 29, 21,
  13, 5, 28, 20, 12, 4,
];

const PC2 = [
  14, 17, 11, 24, 1, 5, 3, 28, 15, 6, 21, 10, 23, 19, 12, 4, 26, 8, 16, 7, 27, 20, 13, 2, 41, 52,
  31, 37, 47, 55, 30, 40, 51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32,
];

const SHIFTS = [1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1];

const SBOX = [
  [
    14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7, 0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11,
    9, 5, 3, 8, 4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0, 15, 12, 8, 2, 4, 9, 1, 7, 5,
    11, 3, 14, 10, 0, 6, 13,
  ],
  [
    15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10, 3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10,
    6, 9, 11, 5, 0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15, 13, 8, 10, 1, 3, 15, 4, 2,
    11, 6, 7, 12, 0, 5, 14, 9,
  ],
  [
    10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8, 13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12,
    11, 15, 1, 13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7, 1, 10, 13, 0, 6, 9, 8, 7, 4,
    15, 14, 3, 11, 5, 2, 12,
  ],
  [
    7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15, 13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1,
    10, 14, 9, 10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4, 3, 15, 0, 6, 10, 1, 13, 8, 9,
    4, 5, 11, 12, 7, 2, 14,
  ],
  [
    2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9, 14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10,
    3, 9, 8, 6, 4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14, 11, 8, 12, 7, 1, 14, 2, 13, 6,
    15, 0, 9, 10, 4, 5, 3,
  ],
  [
    12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11, 10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14,
    0, 11, 3, 8, 9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6, 4, 3, 2, 12, 9, 5, 15, 10,
    11, 14, 1, 7, 6, 0, 8, 13,
  ],
  [
    4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1, 13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12,
    2, 15, 8, 6, 1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2, 6, 11, 13, 8, 1, 4, 10, 7, 9,
    5, 0, 15, 14, 2, 3, 12,
  ],
  [
    13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7, 1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11,
    0, 14, 9, 2, 7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8, 2, 1, 14, 7, 4, 10, 8, 13,
    15, 12, 9, 0, 3, 5, 6, 11,
  ],
];

function reverseByteBits(b: number): number {
  let out = 0;
  for (let i = 0; i < 8; i++) {
    out = (out << 1) | ((b >>> i) & 1);
  }
  return out;
}

function getBit(bytes: Uint8Array, pos1Based: number): number {
  const idx = pos1Based - 1;
  return ((bytes[idx >>> 3] ?? 0) >>> (7 - (idx & 7))) & 1;
}

function permute(src: Uint8Array, table: readonly number[]): Uint8Array {
  const out = new Uint8Array(table.length >>> 3);
  for (let i = 0; i < table.length; i++) {
    if (getBit(src, table[i] ?? 1)) {
      const byteIdx = i >>> 3;
      out[byteIdx] = (out[byteIdx] ?? 0) | (1 << (7 - (i & 7)));
    }
  }
  return out;
}

function leftShift28(val: number, shift: number): number {
  return ((val << shift) | (val >>> (28 - shift))) & 0x0fffffff;
}

function generateSubkeys(key8: Uint8Array): Uint8Array[] {
  const k56 = permute(key8, PC1);
  let c =
    (((k56[0] ?? 0) << 20) |
      ((k56[1] ?? 0) << 12) |
      ((k56[2] ?? 0) << 4) |
      ((k56[3] ?? 0) >>> 4)) >>>
    0;
  let d =
    ((((k56[3] ?? 0) & 0x0f) << 24) |
      ((k56[4] ?? 0) << 16) |
      ((k56[5] ?? 0) << 8) |
      (k56[6] ?? 0)) >>>
    0;

  const subkeys: Uint8Array[] = [];
  const cd = new Uint8Array(7);
  for (let r = 0; r < 16; r++) {
    const s = SHIFTS[r] ?? 1;
    c = leftShift28(c, s);
    d = leftShift28(d, s);
    cd[0] = (c >>> 20) & 0xff;
    cd[1] = (c >>> 12) & 0xff;
    cd[2] = (c >>> 4) & 0xff;
    cd[3] = ((c & 0x0f) << 4) | ((d >>> 24) & 0x0f);
    cd[4] = (d >>> 16) & 0xff;
    cd[5] = (d >>> 8) & 0xff;
    cd[6] = d & 0xff;
    subkeys.push(permute(cd, PC2));
  }
  return subkeys;
}

function encryptBlock(block8: Uint8Array, subkeys: readonly Uint8Array[]): Uint8Array {
  const ip = permute(block8, IP);
  const left = ip.subarray(0, 4);
  const right = ip.subarray(4, 8);
  let L =
    (((left[0] ?? 0) << 24) | ((left[1] ?? 0) << 16) | ((left[2] ?? 0) << 8) | (left[3] ?? 0)) >>>
    0;
  let R =
    (((right[0] ?? 0) << 24) |
      ((right[1] ?? 0) << 16) |
      ((right[2] ?? 0) << 8) |
      (right[3] ?? 0)) >>>
    0;

  const rBytes = new Uint8Array(4);
  const sOutBytes = new Uint8Array(4);

  for (let round = 0; round < 16; round++) {
    rBytes[0] = (R >>> 24) & 0xff;
    rBytes[1] = (R >>> 16) & 0xff;
    rBytes[2] = (R >>> 8) & 0xff;
    rBytes[3] = R & 0xff;

    const expanded = permute(rBytes, E);
    const sk = subkeys[round] ?? new Uint8Array(6);
    for (let i = 0; i < 6; i++) expanded[i] = (expanded[i] ?? 0) ^ (sk[i] ?? 0);

    // 48 bits -> 8 x 6-bit S-box lookups -> 32 bits.
    let sBits = 0;
    for (let box = 0; box < 8; box++) {
      let six = 0;
      const base = box * 6 + 1;
      for (let b = 0; b < 6; b++) six = (six << 1) | getBit(expanded, base + b);
      const row = ((six & 0x20) >>> 4) | (six & 0x01);
      const col = (six >>> 1) & 0x0f;
      const val = SBOX[box]?.[row * 16 + col] ?? 0;
      sBits = ((sBits << 4) | val) >>> 0;
    }

    sOutBytes[0] = (sBits >>> 24) & 0xff;
    sOutBytes[1] = (sBits >>> 16) & 0xff;
    sOutBytes[2] = (sBits >>> 8) & 0xff;
    sOutBytes[3] = sBits & 0xff;

    const pOut = permute(sOutBytes, P);
    const fVal =
      (((pOut[0] ?? 0) << 24) | ((pOut[1] ?? 0) << 16) | ((pOut[2] ?? 0) << 8) | (pOut[3] ?? 0)) >>>
      0;

    const nextL = R;
    const nextR = (L ^ fVal) >>> 0;
    L = nextL;
    R = nextR;
  }

  // Final swap (R16 || L16) before FP.
  const preFp = new Uint8Array(8);
  preFp[0] = (R >>> 24) & 0xff;
  preFp[1] = (R >>> 16) & 0xff;
  preFp[2] = (R >>> 8) & 0xff;
  preFp[3] = R & 0xff;
  preFp[4] = (L >>> 24) & 0xff;
  preFp[5] = (L >>> 16) & 0xff;
  preFp[6] = (L >>> 8) & 0xff;
  preFp[7] = L & 0xff;
  return permute(preFp, FP);
}

/**
 * Encrypts a 16-byte RFB VNC Authentication challenge using `password` per RFC 6143 §7.2.2.
 */
export function vncDesEncryptChallenge(
  challenge16: Uint8Array,
  password: string,
): Uint8Array<ArrayBuffer> {
  if (challenge16.byteLength !== 16) {
    throw new Error(`VNC auth challenge must be 16 bytes (got ${challenge16.byteLength})`);
  }
  const key = new Uint8Array(8);
  const rawPw = new TextEncoder().encode(password);
  for (let i = 0; i < 8; i++) {
    key[i] = reverseByteBits(i < rawPw.length ? (rawPw[i] ?? 0) : 0);
  }
  const subkeys = generateSubkeys(key);
  const b0 = encryptBlock(challenge16.subarray(0, 8), subkeys);
  const b1 = encryptBlock(challenge16.subarray(8, 16), subkeys);
  const out = new Uint8Array(16);
  out.set(b0, 0);
  out.set(b1, 8);
  return out;
}
