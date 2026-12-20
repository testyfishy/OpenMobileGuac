/**
 * Apple Remote Desktop (ARD / macOS Screen Sharing, RFB Security Type 30) authentication.
 *
 * Implements the complete RFC-style ARD handshake in pure TypeScript with zero dependencies:
 * 1. Diffie-Hellman key exchange (`clientPub = g^priv mod p`, `shared = serverPub^priv mod p`)
 *    via native `BigInt` modular exponentiation.
 * 2. RFC 1321 MD5 digest of the zero-padded `shared` secret -> 16-byte AES-128 key.
 * 3. FIPS 197 AES-128-ECB encryption of the 128-byte `[64-byte username | 64-byte password]`
 *    credential block (NUL-terminated and random-padded).
 */

function bytesToBigInt(bytes: Uint8Array): bigint {
  let n = 0n;
  for (let i = 0; i < bytes.byteLength; i++) {
    n = (n << 8n) | BigInt(bytes[i] ?? 0);
  }
  return n;
}

function bigIntToBytes(value: bigint, length: number): Uint8Array<ArrayBuffer> {
  const out = new Uint8Array(length);
  let v = value;
  for (let i = length - 1; i >= 0; i--) {
    out[i] = Number(v & 0xffn);
    v >>= 8n;
  }
  return out;
}

export function modPow(base: bigint, exp: bigint, mod: bigint): bigint {
  if (mod <= 1n) return 0n;
  let result = 1n;
  let b = ((base % mod) + mod) % mod;
  let e = exp;
  while (e > 0n) {
    if ((e & 1n) === 1n) result = (result * b) % mod;
    e >>= 1n;
    b = (b * b) % mod;
  }
  return result;
}

// ---- RFC 1321 MD5 (used solely for ARD shared-secret -> AES-128 key derivation) --------

const MD5_SHIFT = new Uint8Array([
  7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14,
  20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6,
  10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
]);

const MD5_K = new Uint32Array(64);
for (let i = 0; i < 64; i++) {
  MD5_K[i] = Math.floor(Math.abs(Math.sin(i + 1)) * 0x100000000) >>> 0;
}

export function md5(input: Uint8Array): Uint8Array<ArrayBuffer> {
  const bitLen = input.byteLength * 8;
  const padLen = (56 - ((input.byteLength + 1) % 64) + 64) % 64;
  const msg = new Uint8Array(input.byteLength + 1 + padLen + 8);
  msg.set(input, 0);
  msg[input.byteLength] = 0x80;
  const dv = new DataView(msg.buffer);
  dv.setUint32(msg.byteLength - 8, bitLen >>> 0, true);
  dv.setUint32(msg.byteLength - 4, Math.floor(bitLen / 0x100000000) >>> 0, true);

  let a0 = 0x67452301;
  let b0 = 0xefcdab89;
  let c0 = 0x98badcfe;
  let d0 = 0x10325476;
  const m = new Uint32Array(16);

  for (let off = 0; off < msg.byteLength; off += 64) {
    for (let i = 0; i < 16; i++) m[i] = dv.getUint32(off + i * 4, true);
    let a = a0;
    let b = b0;
    let c = c0;
    let d = d0;
    for (let i = 0; i < 64; i++) {
      let f: number;
      let g: number;
      if (i < 16) {
        f = (b & c) | (~b & d);
        g = i;
      } else if (i < 32) {
        f = (d & b) | (~d & c);
        g = (5 * i + 1) & 15;
      } else if (i < 48) {
        f = b ^ c ^ d;
        g = (3 * i + 5) & 15;
      } else {
        f = c ^ (b | ~d);
        g = (7 * i) & 15;
      }
      const s = MD5_SHIFT[i] ?? 0;
      const sum = (a + f + (MD5_K[i] ?? 0) + (m[g] ?? 0)) >>> 0;
      const rot = ((sum << s) | (sum >>> (32 - s))) >>> 0;
      a = d;
      d = c;
      c = b;
      b = (b + rot) >>> 0;
    }
    a0 = (a0 + a) >>> 0;
    b0 = (b0 + b) >>> 0;
    c0 = (c0 + c) >>> 0;
    d0 = (d0 + d) >>> 0;
  }

  const out = new Uint8Array(16);
  const odv = new DataView(out.buffer);
  odv.setUint32(0, a0, true);
  odv.setUint32(4, b0, true);
  odv.setUint32(8, c0, true);
  odv.setUint32(12, d0, true);
  return out;
}

// ---- FIPS 197 AES-128-ECB (encrypt-only, for ARD 128-byte credential payload) ----------

const AES_SBOX = new Uint8Array([
  0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
  0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
  0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
  0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
  0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
  0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
  0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
  0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
  0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
  0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
  0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
  0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
  0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
  0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
  0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
  0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
]);

const AES_RCON = new Uint8Array([0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36]);

function xtime(b: number): number {
  return ((b << 1) ^ (b & 0x80 ? 0x1b : 0)) & 0xff;
}

function expandAes128Key(key: Uint8Array): Uint8Array {
  const rk = new Uint8Array(176);
  rk.set(key.subarray(0, 16), 0);
  for (let i = 16, rconIdx = 0; i < 176; i += 4) {
    let t0 = rk[i - 4] ?? 0;
    let t1 = rk[i - 3] ?? 0;
    let t2 = rk[i - 2] ?? 0;
    let t3 = rk[i - 1] ?? 0;
    if ((i & 15) === 0) {
      const tmp = t0;
      t0 = (AES_SBOX[t1] ?? 0) ^ (AES_RCON[rconIdx++] ?? 0);
      t1 = AES_SBOX[t2] ?? 0;
      t2 = AES_SBOX[t3] ?? 0;
      t3 = AES_SBOX[tmp] ?? 0;
    }
    rk[i] = (rk[i - 16] ?? 0) ^ t0;
    rk[i + 1] = (rk[i - 15] ?? 0) ^ t1;
    rk[i + 2] = (rk[i - 14] ?? 0) ^ t2;
    rk[i + 3] = (rk[i - 13] ?? 0) ^ t3;
  }
  return rk;
}

function encryptAes128Block(
  rk: Uint8Array,
  src: Uint8Array,
  srcOff: number,
  dst: Uint8Array,
  dstOff: number,
): void {
  const s = new Uint8Array(16);
  for (let i = 0; i < 16; i++) s[i] = (src[srcOff + i] ?? 0) ^ (rk[i] ?? 0);

  for (let round = 1; round <= 10; round++) {
    // SubBytes
    for (let i = 0; i < 16; i++) s[i] = AES_SBOX[s[i] ?? 0] ?? 0;
    // ShiftRows
    let t = s[1] ?? 0;
    s[1] = s[5] ?? 0;
    s[5] = s[9] ?? 0;
    s[9] = s[13] ?? 0;
    s[13] = t;
    t = s[2] ?? 0;
    s[2] = s[10] ?? 0;
    s[10] = t;
    t = s[6] ?? 0;
    s[6] = s[14] ?? 0;
    s[14] = t;
    t = s[15] ?? 0;
    s[15] = s[11] ?? 0;
    s[11] = s[7] ?? 0;
    s[7] = s[3] ?? 0;
    s[3] = t;
    // MixColumns (rounds 1..9)
    if (round < 10) {
      for (let c = 0; c < 16; c += 4) {
        const a0 = s[c] ?? 0;
        const a1 = s[c + 1] ?? 0;
        const a2 = s[c + 2] ?? 0;
        const a3 = s[c + 3] ?? 0;
        const u = a0 ^ a1 ^ a2 ^ a3;
        s[c] = a0 ^ u ^ xtime(a0 ^ a1);
        s[c + 1] = a1 ^ u ^ xtime(a1 ^ a2);
        s[c + 2] = a2 ^ u ^ xtime(a2 ^ a3);
        s[c + 3] = a3 ^ u ^ xtime(a3 ^ a0);
      }
    }
    // AddRoundKey
    const ro = round * 16;
    for (let i = 0; i < 16; i++) s[i] = (s[i] ?? 0) ^ (rk[ro + i] ?? 0);
  }
  dst.set(s, dstOff);
}

export function aes128EcbEncrypt(key: Uint8Array, plaintext: Uint8Array): Uint8Array<ArrayBuffer> {
  if (key.byteLength !== 16 || plaintext.byteLength % 16 !== 0) {
    throw new Error('AES-128-ECB requires 16-byte key and 16-byte aligned plaintext');
  }
  const rk = expandAes128Key(key);
  const out = new Uint8Array(plaintext.byteLength);
  for (let off = 0; off < plaintext.byteLength; off += 16) {
    encryptAes128Block(rk, plaintext, off, out, off);
  }
  return out;
}

function randomBytes(length: number): Uint8Array<ArrayBuffer> {
  if (typeof crypto === 'undefined' || typeof crypto.getRandomValues !== 'function') {
    throw new Error('Cryptographically secure random generator is unavailable');
  }
  const out = new Uint8Array(length);
  crypto.getRandomValues(out);
  return out;
}

/**
 * Computes the complete ARD (RFB Security Type 30) client reply `[encryptedCreds(128) | clientPub(keyLen)]`.
 */
export function computeArdResponse(params: {
  readonly generator: number;
  readonly prime: Uint8Array;
  readonly serverPub: Uint8Array;
  readonly username: string;
  readonly password: string;
  /** Optional deterministic private key bytes for unit tests. */
  readonly privateKeyBytes?: Uint8Array;
}): Uint8Array<ArrayBuffer> {
  const keyLen = params.prime.byteLength;
  if (keyLen < 16 || keyLen > 512 || params.serverPub.byteLength !== keyLen) {
    throw new Error(`Invalid ARD Diffie-Hellman key length ${keyLen}`);
  }
  const g = BigInt(params.generator);
  const p = bytesToBigInt(params.prime);
  const pubServer = bytesToBigInt(params.serverPub);
  if (p <= 2n) {
    throw new Error('Invalid ARD Diffie-Hellman prime modulus');
  }
  if (g < 2n || g >= p) {
    throw new Error('Invalid ARD Diffie-Hellman generator');
  }
  if (pubServer <= 1n || pubServer >= p - 1n) {
    throw new Error('Rejected degenerate ARD server public key');
  }

  const privBytes = params.privateKeyBytes
    ? new Uint8Array(params.privateKeyBytes)
    : randomBytes(keyLen);
  if (privBytes[0] === 0) privBytes[0] = 1; // ensure non-zero private exponent
  const priv = bytesToBigInt(privBytes);

  const clientPub = bigIntToBytes(modPow(g, priv, p), keyLen);
  const sharedInt = modPow(pubServer, priv, p);
  if (sharedInt <= 1n) {
    throw new Error('Rejected degenerate ARD shared secret');
  }
  const shared = bigIntToBytes(sharedInt, keyLen);
  const aesKey = md5(shared);

  // Build 128-byte credential payload: [64-byte username (NUL + random pad) | 64-byte password]
  const plain = randomBytes(128);
  const enc = new TextEncoder();
  const uBytes = enc.encode(params.username).subarray(0, 63);
  const pBytes = enc.encode(params.password).subarray(0, 63);
  plain.set(uBytes, 0);
  plain[uBytes.byteLength] = 0;
  plain.set(pBytes, 64);
  plain[64 + pBytes.byteLength] = 0;

  const ciphertext = aes128EcbEncrypt(aesKey, plain);
  const out = new Uint8Array(128 + keyLen);
  out.set(ciphertext, 0);
  out.set(clientPub, 128);
  return out;
}
