#include "core/Crypto.h"

#include "core/SecureString.h"
#include "core/Utf8.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace omg {

namespace {

constexpr uint8_t kLegacySecretEnvelopeV1 = 0x01;
constexpr uint8_t kSecretEnvelopeV2 = 0x02;

constexpr char kVaultMagic[4] = {'O', 'M', 'G', 'V'};
constexpr uint8_t kVaultVersion = 1;
constexpr uint8_t kVaultFlagsMacEtM = 1;
constexpr size_t kVaultHeaderBytes = 8;
constexpr size_t kVaultSaltBytes = 16;
constexpr size_t kVaultIvBytes = kCCBlockSizeAES128; // 16
constexpr size_t kVaultMacBytes = CC_SHA256_DIGEST_LENGTH; // 32
constexpr size_t kMaxVaultBytes = 16u * 1024u * 1024u;

bool constantTimeEqual(const uint8_t* a, const uint8_t* b, size_t n) noexcept
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

// RFC 5869 HKDF-SHA256 single-block expansion (32 bytes = SHA-256 hash len).
void hkdfSha256Expand32(
    const std::array<uint8_t, 32>& prk,
    std::string_view info,
    std::array<uint8_t, 32>& outKey) noexcept
{
    std::vector<uint8_t> msg(info.size() + 1);
    std::memcpy(msg.data(), info.data(), info.size());
    msg[info.size()] = 0x01;
    CCHmac(kCCHmacAlgSHA256, prk.data(), prk.size(), msg.data(), msg.size(), outKey.data());
    secureWipe(msg.data(), msg.size());
}

void deriveSeparatedKeys(
    const std::array<uint8_t, 32>& masterKek,
    const uint8_t* salt,
    size_t saltLen,
    std::string_view encInfo,
    std::string_view macInfo,
    std::array<uint8_t, 32>& outKEnc,
    std::array<uint8_t, 32>& outKMac) noexcept
{
    std::array<uint8_t, 32> prk{};
    CCHmac(kCCHmacAlgSHA256, salt, saltLen, masterKek.data(), masterKek.size(), prk.data());
    hkdfSha256Expand32(prk, encInfo, outKEnc);
    hkdfSha256Expand32(prk, macInfo, outKMac);
    secureWipe(prk.data(), prk.size());
}

bool loadOrCreateKeychainKek(bool useDataProtection, std::array<uint8_t, 32>& outKek)
{
    if (useDataProtection) {
        if (@available(macOS 10.15, *)) {
            // Supported
        } else {
            return false;
        }
    }

    NSString* const kService = @"com.openmobileguac.desktop.vault";
    NSString* const kAccount = @"master-kek";

    NSMutableDictionary* query = [NSMutableDictionary dictionaryWithDictionary:@{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: kService,
        (__bridge id)kSecAttrAccount: kAccount,
        (__bridge id)kSecReturnData: @YES,
        (__bridge id)kSecMatchLimit: (__bridge id)kSecMatchLimitOne,
    }];
    if (useDataProtection) {
        if (@available(macOS 10.15, *)) {
            query[(__bridge id)kSecUseDataProtectionKeychain] = @YES;
        }
    }

    CFTypeRef item = nullptr;
    OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)query, &item);
    if (st == errSecSuccess && item != nullptr) {
        NSData* data = (__bridge_transfer NSData*)item;
        if (data.length == outKek.size()) {
            std::memcpy(outKek.data(), data.bytes, outKek.size());
            return true;
        }
        return false; // Unexpected size: fail closed.
    }
    if (st != errSecItemNotFound) {
        return false;
    }

    std::array<uint8_t, 32> candidate{};
    if (!csprngBytes(candidate.data(), candidate.size())) {
        secureWipe(candidate.data(), candidate.size());
        return false;
    }

    NSMutableData* keyData = [NSMutableData dataWithBytes:candidate.data() length:candidate.size()];
    NSMutableDictionary* addQuery = [NSMutableDictionary dictionaryWithDictionary:@{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: kService,
        (__bridge id)kSecAttrAccount: kAccount,
        (__bridge id)kSecAttrLabel: @"OpenMobileGuac Desktop Vault",
        (__bridge id)kSecValueData: keyData,
    }];
    if (useDataProtection) {
        if (@available(macOS 10.15, *)) {
            addQuery[(__bridge id)kSecUseDataProtectionKeychain] = @YES;
            addQuery[(__bridge id)kSecAttrAccessible] =
                (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
        }
    }

    st = SecItemAdd((__bridge CFDictionaryRef)addQuery, nullptr);
    secureWipe(keyData.mutableBytes, keyData.length);
    if (st == errSecSuccess) {
        outKek = candidate;
        secureWipe(candidate.data(), candidate.size());
        return true;
    }
    secureWipe(candidate.data(), candidate.size());

    if (st == errSecDuplicateItem) {
        CFTypeRef retryItem = nullptr;
        if (SecItemCopyMatching((__bridge CFDictionaryRef)query, &retryItem) == errSecSuccess
            && retryItem != nullptr) {
            NSData* data = (__bridge_transfer NSData*)retryItem;
            if (data.length == outKek.size()) {
                std::memcpy(outKek.data(), data.bytes, outKek.size());
                return true;
            }
        }
    }
    return false;
}

// Loads or creates ONE 32-byte Master KEK in macOS Keychain, cached once per process.
// Fails CLOSED (std::nullopt) if CSPRNG or Keychain fails; never returns an all-zero key.
const std::optional<std::array<uint8_t, 32>>& cachedMasterKek()
{
    static std::optional<std::array<uint8_t, 32>> gKek;
    static std::once_flag gOnce;
    std::call_once(gOnce, [] {
        @autoreleasepool {
            std::array<uint8_t, 32> kek{};
            if (loadOrCreateKeychainKek(true, kek) || loadOrCreateKeychainKek(false, kek)) {
                gKek = kek;
            }
            secureWipe(kek.data(), kek.size());
        }
    });
    return gKek;
}

// Read-only legacy migration helper for v1 secrets encrypted with old .master.key.
// Never creates any key file and never falls back to /tmp.
std::optional<std::string> unprotectLegacyV1Secret(const std::vector<uint8_t>& bytes)
{
    const char* home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return std::nullopt;
    }
    const std::string keyPath = std::string(home) + "/Library/Application Support/OpenMobileGuac/.master.key";
    const int rfd = ::open(keyPath.c_str(), O_RDONLY | O_NOFOLLOW);
    if (rfd < 0) {
        return std::nullopt;
    }
    std::array<uint8_t, 32> legacyKey{};
    const ssize_t n = ::read(rfd, legacyKey.data(), legacyKey.size());
    ::close(rfd);
    if (n != static_cast<ssize_t>(legacyKey.size())) {
        secureWipe(legacyKey.data(), legacyKey.size());
        return std::nullopt;
    }

    const size_t minLen = 1 + kCCBlockSizeAES128 + kCCBlockSizeAES128 + CC_SHA256_DIGEST_LENGTH;
    if (bytes.size() < minLen) {
        secureWipe(legacyKey.data(), legacyKey.size());
        return std::nullopt;
    }

    const size_t macOffset = bytes.size() - CC_SHA256_DIGEST_LENGTH;
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> expectedMac{};
    CCHmac(kCCHmacAlgSHA256, legacyKey.data(), legacyKey.size(), bytes.data(), macOffset, expectedMac.data());
    if (!constantTimeEqual(expectedMac.data(), bytes.data() + macOffset, CC_SHA256_DIGEST_LENGTH)) {
        secureWipe(legacyKey.data(), legacyKey.size());
        return std::nullopt;
    }

    const uint8_t* iv = bytes.data() + 1;
    const uint8_t* ct = bytes.data() + 1 + kCCBlockSizeAES128;
    const size_t ctLen = macOffset - (1 + kCCBlockSizeAES128);
    std::vector<uint8_t> plain(ctLen + kCCBlockSizeAES128);

    size_t outLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCDecrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        legacyKey.data(), legacyKey.size(), iv, ct, ctLen,
        plain.data(), plain.size(), &outLen);
    secureWipe(legacyKey.data(), legacyKey.size());

    if (st != kCCSuccess) {
        secureWipe(plain.data(), plain.size());
        return std::nullopt;
    }

    std::string result(reinterpret_cast<const char*>(plain.data()), outLen);
    secureWipe(plain.data(), plain.size());
    return result;
}

} // namespace

std::string sha256ColonHex(const uint8_t* data, size_t len)
{
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> digest{};
    CC_SHA256(data, static_cast<CC_LONG>(len), digest.data());

    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(digest.size() * 3 - 1);
    for (size_t i = 0; i < digest.size(); ++i) {
        if (i > 0) out.push_back(':');
        out.push_back(kHex[(digest[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[digest[i] & 0x0Fu]);
    }
    return out;
}

bool csprngBytes(uint8_t* out, size_t len)
{
    if (len == 0) return true;
    if (!out) return false;
    return SecRandomCopyBytes(kSecRandomDefault, len, out) == errSecSuccess;
}

std::string csprngHex(size_t numBytes)
{
    if (numBytes == 0) return {};
    std::vector<uint8_t> buf(numBytes);
    if (!csprngBytes(buf.data(), buf.size())) {
        return {};
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(numBytes * 2);
    for (uint8_t b : buf) {
        out.push_back(kHex[(b >> 4) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    secureWipe(buf.data(), buf.size());
    return out;
}

std::optional<std::string> protectSecretToBase64(std::string_view plaintext)
{
    if (plaintext.empty()) return std::string();

    const auto& kek = cachedMasterKek();
    if (!kek) return std::nullopt;

    std::array<uint8_t, kVaultSaltBytes> salt{};
    std::array<uint8_t, kVaultIvBytes> iv{};
    if (!csprngBytes(salt.data(), salt.size()) || !csprngBytes(iv.data(), iv.size())) {
        return std::nullopt;
    }

    std::array<uint8_t, 32> kEnc{};
    std::array<uint8_t, 32> kMac{};
    deriveSeparatedKeys(*kek, salt.data(), salt.size(), "OMGSEC2-ENC", "OMGSEC2-MAC", kEnc, kMac);

    // Format: [0x02][16-byte salt][16-byte IV][ciphertext][32-byte HMAC-SHA256]
    const size_t prefixLen = 1 + salt.size() + iv.size();
    std::vector<uint8_t> buf(prefixLen + plaintext.size() + kCCBlockSizeAES128 + kVaultMacBytes);
    buf[0] = kSecretEnvelopeV2;
    std::memcpy(buf.data() + 1, salt.data(), salt.size());
    std::memcpy(buf.data() + 1 + salt.size(), iv.data(), iv.size());

    size_t ctLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCEncrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        kEnc.data(), kEnc.size(), iv.data(),
        plaintext.data(), plaintext.size(),
        buf.data() + prefixLen, plaintext.size() + kCCBlockSizeAES128, &ctLen);
    secureWipe(kEnc.data(), kEnc.size());

    if (st != kCCSuccess) {
        secureWipe(kMac.data(), kMac.size());
        return std::nullopt;
    }

    const size_t macOffset = prefixLen + ctLen;
    CCHmac(kCCHmacAlgSHA256, kMac.data(), kMac.size(), buf.data(), macOffset, buf.data() + macOffset);
    secureWipe(kMac.data(), kMac.size());

    buf.resize(macOffset + kVaultMacBytes);
    return base64Encode(buf.data(), buf.size());
}

std::optional<std::string> unprotectSecretFromBase64(std::string_view b64Ciphertext)
{
    if (b64Ciphertext.empty()) return std::string();
    const auto bytes = base64Decode(b64Ciphertext);
    if (bytes.empty()) return std::nullopt;

    if (bytes[0] == kLegacySecretEnvelopeV1) {
        return unprotectLegacyV1Secret(bytes);
    }

    const size_t prefixLen = 1 + kVaultSaltBytes + kVaultIvBytes;
    const size_t minLen = prefixLen + kCCBlockSizeAES128 + kVaultMacBytes;
    if (bytes[0] != kSecretEnvelopeV2 || bytes.size() < minLen) {
        return std::nullopt;
    }

    const auto& kek = cachedMasterKek();
    if (!kek) return std::nullopt;

    const uint8_t* salt = bytes.data() + 1;
    const uint8_t* iv = bytes.data() + 1 + kVaultSaltBytes;
    const size_t macOffset = bytes.size() - kVaultMacBytes;
    const size_t ctLen = macOffset - prefixLen;
    if (ctLen == 0 || (ctLen % kCCBlockSizeAES128) != 0) {
        return std::nullopt;
    }

    std::array<uint8_t, 32> kEnc{};
    std::array<uint8_t, 32> kMac{};
    deriveSeparatedKeys(*kek, salt, kVaultSaltBytes, "OMGSEC2-ENC", "OMGSEC2-MAC", kEnc, kMac);

    std::array<uint8_t, kVaultMacBytes> expectedMac{};
    CCHmac(kCCHmacAlgSHA256, kMac.data(), kMac.size(), bytes.data(), macOffset, expectedMac.data());
    secureWipe(kMac.data(), kMac.size());

    if (!constantTimeEqual(expectedMac.data(), bytes.data() + macOffset, kVaultMacBytes)) {
        secureWipe(kEnc.data(), kEnc.size());
        return std::nullopt;
    }

    std::vector<uint8_t> plain(ctLen + kCCBlockSizeAES128);
    size_t outLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCDecrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        kEnc.data(), kEnc.size(), iv, bytes.data() + prefixLen, ctLen,
        plain.data(), plain.size(), &outLen);
    secureWipe(kEnc.data(), kEnc.size());

    if (st != kCCSuccess) {
        secureWipe(plain.data(), plain.size());
        return std::nullopt;
    }

    std::string result(reinterpret_cast<const char*>(plain.data()), outLen);
    secureWipe(plain.data(), plain.size());
    return result;
}

std::optional<std::vector<uint8_t>> sealVaultBlob(std::string_view plaintextJson)
{
    if (plaintextJson.size() > kMaxVaultBytes) {
        return std::nullopt;
    }

    const auto& kek = cachedMasterKek();
    if (!kek) return std::nullopt;

    std::array<uint8_t, kVaultSaltBytes> salt{};
    std::array<uint8_t, kVaultIvBytes> iv{};
    if (!csprngBytes(salt.data(), salt.size()) || !csprngBytes(iv.data(), iv.size())) {
        return std::nullopt;
    }

    std::array<uint8_t, 32> kEnc{};
    std::array<uint8_t, 32> kMac{};
    deriveSeparatedKeys(*kek, salt.data(), salt.size(), "OMGV1-ENC", "OMGV1-MAC", kEnc, kMac);

    // Format: [4-byte "OMGV"][u8 ver=1][u8 flags=1][u16 reserved=0][16-byte salt][16-byte IV][ciphertext][32-byte HMAC-SHA256]
    const size_t prefixLen = kVaultHeaderBytes + kVaultSaltBytes + kVaultIvBytes;
    std::vector<uint8_t> buf(prefixLen + plaintextJson.size() + kCCBlockSizeAES128 + kVaultMacBytes);
    std::memcpy(buf.data(), kVaultMagic, 4);
    buf[4] = kVaultVersion;
    buf[5] = kVaultFlagsMacEtM;
    buf[6] = 0;
    buf[7] = 0;
    std::memcpy(buf.data() + kVaultHeaderBytes, salt.data(), salt.size());
    std::memcpy(buf.data() + kVaultHeaderBytes + kVaultSaltBytes, iv.data(), iv.size());

    size_t ctLen = 0;
    uint8_t dummyByte = 0;
    const void* inPtr = plaintextJson.empty() ? static_cast<const void*>(&dummyByte) : plaintextJson.data();
    const CCCryptorStatus st = CCCrypt(
        kCCEncrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        kEnc.data(), kEnc.size(), iv.data(),
        inPtr, plaintextJson.size(),
        buf.data() + prefixLen, plaintextJson.size() + kCCBlockSizeAES128, &ctLen);
    secureWipe(kEnc.data(), kEnc.size());

    if (st != kCCSuccess) {
        secureWipe(kMac.data(), kMac.size());
        return std::nullopt;
    }

    const size_t macOffset = prefixLen + ctLen;
    CCHmac(kCCHmacAlgSHA256, kMac.data(), kMac.size(), buf.data(), macOffset, buf.data() + macOffset);
    secureWipe(kMac.data(), kMac.size());

    buf.resize(macOffset + kVaultMacBytes);
    return buf;
}

std::optional<std::string> openVaultBlob(const uint8_t* blob, size_t len)
{
    const size_t prefixLen = kVaultHeaderBytes + kVaultSaltBytes + kVaultIvBytes;
    const size_t minLen = prefixLen + kCCBlockSizeAES128 + kVaultMacBytes;
    if (!blob || len < minLen || len > kMaxVaultBytes) {
        return std::nullopt;
    }
    if (std::memcmp(blob, kVaultMagic, 4) != 0
        || blob[4] != kVaultVersion
        || blob[5] != kVaultFlagsMacEtM
        || blob[6] != 0 || blob[7] != 0) {
        return std::nullopt;
    }

    const auto& kek = cachedMasterKek();
    if (!kek) return std::nullopt;

    const size_t macOffset = len - kVaultMacBytes;
    const size_t ctLen = macOffset - prefixLen;
    if (ctLen == 0 || (ctLen % kCCBlockSizeAES128) != 0) {
        return std::nullopt;
    }

    const uint8_t* salt = blob + kVaultHeaderBytes;
    const uint8_t* iv = salt + kVaultSaltBytes;
    const uint8_t* ct = blob + prefixLen;

    std::array<uint8_t, 32> kEnc{};
    std::array<uint8_t, 32> kMac{};
    deriveSeparatedKeys(*kek, salt, kVaultSaltBytes, "OMGV1-ENC", "OMGV1-MAC", kEnc, kMac);

    std::array<uint8_t, kVaultMacBytes> expectedMac{};
    CCHmac(kCCHmacAlgSHA256, kMac.data(), kMac.size(), blob, macOffset, expectedMac.data());
    secureWipe(kMac.data(), kMac.size());

    if (!constantTimeEqual(expectedMac.data(), blob + macOffset, kVaultMacBytes)) {
        secureWipe(kEnc.data(), kEnc.size());
        return std::nullopt;
    }

    std::vector<uint8_t> plain(ctLen + kCCBlockSizeAES128);
    size_t outLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCDecrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        kEnc.data(), kEnc.size(), iv, ct, ctLen,
        plain.data(), plain.size(), &outLen);
    secureWipe(kEnc.data(), kEnc.size());

    if (st != kCCSuccess) {
        secureWipe(plain.data(), plain.size());
        return std::nullopt;
    }

    std::string result(reinterpret_cast<const char*>(plain.data()), outLen);
    secureWipe(plain.data(), plain.size());
    return result;
}

bool loadOsVaultBlob(std::vector<uint8_t>& outBlob)
{
    outBlob.clear();
    @autoreleasepool {
        NSData* data = [[NSUserDefaults standardUserDefaults] dataForKey:@"OMGVaultV1"];
        if (!data || data.length == 0 || data.length > kMaxVaultBytes) {
            return false;
        }
        outBlob.resize(data.length);
        std::memcpy(outBlob.data(), data.bytes, data.length);
        return true;
    }
}

bool saveOsVaultBlob(const uint8_t* blob, size_t len)
{
    if (!blob || len == 0 || len > kMaxVaultBytes) {
        return false;
    }
    @autoreleasepool {
        NSData* data = [NSData dataWithBytes:blob length:len];
        [[NSUserDefaults standardUserDefaults] setObject:data forKey:@"OMGVaultV1"];
        return true;
    }
}

bool secureDeleteFile(const std::string& utf8Path)
{
    if (utf8Path.empty()) return false;
    const int fd = ::open(utf8Path.c_str(), O_WRONLY | O_NOFOLLOW);
    if (fd >= 0) {
        struct stat st{};
        if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            std::array<uint8_t, 4096> zeros{};
            off_t remaining = st.st_size;
            (void)::lseek(fd, 0, SEEK_SET);
            while (remaining > 0) {
                const size_t chunk = static_cast<size_t>(
                    std::min<off_t>(remaining, static_cast<off_t>(zeros.size())));
                const ssize_t n = ::write(fd, zeros.data(), chunk);
                if (n <= 0) break;
                remaining -= n;
            }
            (void)::fsync(fd);
        }
        ::close(fd);
    }
    return ::unlink(utf8Path.c_str()) == 0;
}

} // namespace omg
