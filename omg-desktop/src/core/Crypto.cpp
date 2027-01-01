#include "core/Crypto.h"

#include "core/Utf8.h"

#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <cstring>

namespace omg {

namespace {

constexpr uint8_t kIp[64] = {
    58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4,
    62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
    57, 49, 41, 33, 25, 17, 9,  1, 59, 51, 43, 35, 27, 19, 11, 3,
    61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7,
};

constexpr uint8_t kFp[64] = {
    40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31,
    38, 6, 46, 14, 54, 22, 62, 30, 37, 5, 45, 13, 53, 21, 61, 29,
    36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27,
    34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9,  49, 17, 57, 25,
};

constexpr uint8_t kE[48] = {
    32, 1,  2,  3,  4,  5,  4,  5,  6,  7,  8,  9,  8,  9,  10, 11,
    12, 13, 12, 13, 14, 15, 16, 17, 16, 17, 18, 19, 20, 21, 20, 21,
    22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1,
};

constexpr uint8_t kP[32] = {
    16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
    2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25,
};

constexpr uint8_t kPc1[56] = {
    57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18,
    10, 2,  59, 51, 43, 35, 27, 19, 11, 3,  60, 52, 44, 36,
    63, 55, 47, 39, 31, 23, 15, 7,  62, 54, 46, 38, 30, 22,
    14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4,
};

constexpr uint8_t kPc2[48] = {
    14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
    26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
    51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32,
};

constexpr uint8_t kShifts[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};

constexpr uint8_t kSbox[8][64] = {
    {14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7,
     0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11, 9, 5, 3, 8,
     4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0,
     15, 12, 8, 2, 4, 9, 1, 7, 5, 11, 3, 14, 10, 0, 6, 13},
    {15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10,
     3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10, 6, 9, 11, 5,
     0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15,
     13, 8, 10, 1, 3, 15, 4, 2, 11, 6, 7, 12, 0, 5, 14, 9},
    {10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8,
     13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12, 11, 15, 1,
     13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7,
     1, 10, 13, 0, 6, 9, 8, 7, 4, 15, 14, 3, 11, 5, 2, 12},
    {7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15,
     13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1, 10, 14, 9,
     10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4,
     3, 15, 0, 6, 10, 1, 13, 8, 9, 4, 5, 11, 12, 7, 2, 14},
    {2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9,
     14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10, 3, 9, 8, 6,
     4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14,
     11, 8, 12, 7, 1, 14, 2, 13, 6, 15, 0, 9, 10, 4, 5, 3},
    {12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11,
     10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14, 0, 11, 3, 8,
     9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6,
     4, 3, 2, 12, 9, 5, 15, 10, 11, 14, 1, 7, 6, 0, 8, 13},
    {4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1,
     13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12, 2, 15, 8, 6,
     1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2,
     6, 11, 13, 8, 1, 4, 10, 7, 9, 5, 0, 15, 14, 2, 3, 12},
    {13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7,
     1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11, 0, 14, 9, 2,
     7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8,
     2, 1, 14, 7, 4, 10, 8, 13, 15, 12, 9, 0, 3, 5, 6, 11},
};

uint8_t reverseByteBits(uint8_t b) noexcept
{
    uint8_t out = 0;
    for (int i = 0; i < 8; ++i) {
        out = static_cast<uint8_t>((out << 1) | ((b >> i) & 1u));
    }
    return out;
}

uint64_t permuteBits(uint64_t in, int inBits, const uint8_t* table, int outBits) noexcept
{
    uint64_t out = 0;
    for (int i = 0; i < outBits; ++i) {
        const int shift = inBits - static_cast<int>(table[i]);
        out = (out << 1) | ((in >> shift) & 1ULL);
    }
    return out;
}

uint32_t leftRotate28(uint32_t v, int s) noexcept
{
    return ((v << s) | (v >> (28 - s))) & 0x0FFFFFFFu;
}

uint64_t desEncryptBlock(uint64_t block, const std::array<uint64_t, 16>& subkeys) noexcept
{
    const uint64_t ip = permuteBits(block, 64, kIp, 64);
    uint32_t left = static_cast<uint32_t>(ip >> 32);
    uint32_t right = static_cast<uint32_t>(ip & 0xFFFFFFFFULL);

    for (int r = 0; r < 16; ++r) {
        const uint64_t expanded = permuteBits(right, 32, kE, 48) ^ subkeys[static_cast<size_t>(r)];
        uint32_t sOut = 0;
        for (int b = 0; b < 8; ++b) {
            const uint8_t chunk = static_cast<uint8_t>((expanded >> (42 - b * 6)) & 0x3Fu);
            const uint8_t row = static_cast<uint8_t>(((chunk & 0x20u) >> 4) | (chunk & 0x01u));
            const uint8_t col = static_cast<uint8_t>((chunk >> 1) & 0x0Fu);
            sOut = (sOut << 4) | kSbox[b][row * 16 + col];
        }
        const uint32_t f = static_cast<uint32_t>(permuteBits(sOut, 32, kP, 32));
        const uint32_t nextRight = left ^ f;
        left = right;
        right = nextRight;
    }

    const uint64_t preOut = (static_cast<uint64_t>(right) << 32) | static_cast<uint64_t>(left);
    return permuteBits(preOut, 64, kFp, 64);
}

uint64_t readBe64(const uint8_t* p) noexcept
{
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | p[i];
    }
    return v;
}

void writeBe64(uint8_t* p, uint64_t v) noexcept
{
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<uint8_t>(v & 0xFFu);
        v >>= 8;
    }
}

} // namespace

std::string sha256ColonHex(const uint8_t* data, size_t len)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::array<uint8_t, 32> digest{};
    bool ok = false;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            if (BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0
                && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0) {
                ok = true;
            }
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }

    if (!ok) {
        return {};
    }

    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(32 * 3 - 1);
    for (size_t i = 0; i < digest.size(); ++i) {
        if (i > 0) out.push_back(':');
        out.push_back(kHex[(digest[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[digest[i] & 0x0Fu]);
    }
    return out;
}

std::optional<std::string> dpapiEncryptToBase64(std::string_view plaintext)
{
    if (plaintext.empty()) {
        return std::string();
    }
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    in.cbData = static_cast<DWORD>(plaintext.size());
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"OMGDesktop", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::nullopt;
    }
    std::string encoded = base64Encode(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return encoded;
}

std::optional<std::string> dpapiDecryptFromBase64(std::string_view b64Ciphertext)
{
    if (b64Ciphertext.empty()) {
        return std::string();
    }
    auto bytes = base64Decode(b64Ciphertext);
    if (bytes.empty()) {
        return std::nullopt;
    }
    DATA_BLOB in{};
    in.pbData = bytes.data();
    in.cbData = static_cast<DWORD>(bytes.size());
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::nullopt;
    }
    std::string plaintext(reinterpret_cast<const char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plaintext;
}

std::array<uint8_t, 16> vncDesEncryptChallenge(
    const std::array<uint8_t, 16>& challenge,
    std::string_view password)
{
    std::array<uint8_t, 8> keyBytes{};
    const size_t n = std::min<size_t>(password.size(), 8);
    for (size_t i = 0; i < n; ++i) {
        keyBytes[i] = reverseByteBits(static_cast<uint8_t>(password[i]));
    }

    const uint64_t key64 = readBe64(keyBytes.data());
    const uint64_t k56 = permuteBits(key64, 64, kPc1, 56);
    uint32_t c = static_cast<uint32_t>((k56 >> 28) & 0x0FFFFFFFu);
    uint32_t d = static_cast<uint32_t>(k56 & 0x0FFFFFFFu);

    std::array<uint64_t, 16> subkeys{};
    for (int r = 0; r < 16; ++r) {
        c = leftRotate28(c, kShifts[r]);
        d = leftRotate28(d, kShifts[r]);
        const uint64_t cd = (static_cast<uint64_t>(c) << 28) | static_cast<uint64_t>(d);
        subkeys[static_cast<size_t>(r)] = permuteBits(cd, 56, kPc2, 48);
    }

    std::array<uint8_t, 16> out{};
    const uint64_t b0 = desEncryptBlock(readBe64(challenge.data()), subkeys);
    const uint64_t b1 = desEncryptBlock(readBe64(challenge.data() + 8), subkeys);
    writeBe64(out.data(), b0);
    writeBe64(out.data() + 8, b1);
    return out;
}

} // namespace omg
