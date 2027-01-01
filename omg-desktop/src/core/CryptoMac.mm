#include "core/Crypto.h"

#include "core/Utf8.h"

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <Security/Security.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace omg {

namespace {

constexpr uint8_t kEnvelopeVersion = 0x01;

// Loads or atomically creates a 0600 per-user 256-bit random master key once per process.
// Avoids ad-hoc Keychain prompt spam across updates while never using a predictable static hash.
const std::array<uint8_t, 32>& cachedMasterKey()
{
    static std::array<uint8_t, 32> gKey{};
    static std::once_flag gOnce;
    std::call_once(gOnce, [] {
        const char* home = std::getenv("HOME");
        const std::string base = home ? std::string(home) : "/tmp";
        const std::string appSupport = base + "/Library/Application Support";
        const std::string dir = appSupport + "/OpenMobileGuac";
        mkdir(appSupport.c_str(), 0700);
        mkdir(dir.c_str(), 0700);
        const std::string keyPath = dir + "/.master.key";

        // Try reading existing 0600 master key
        const int rfd = ::open(keyPath.c_str(), O_RDONLY);
        if (rfd >= 0) {
            const ssize_t n = ::read(rfd, gKey.data(), gKey.size());
            ::close(rfd);
            if (n == static_cast<ssize_t>(gKey.size())) {
                return;
            }
        }

        // Generate fresh 256-bit CSPRNG key and persist atomically with 0600 permissions
        if (SecRandomCopyBytes(kSecRandomDefault, gKey.size(), gKey.data()) == errSecSuccess) {
            const int wfd = ::open(keyPath.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (wfd >= 0) {
                (void)::write(wfd, gKey.data(), gKey.size());
                ::fsync(wfd);
                ::close(wfd);
            } else {
                // Another process created it concurrently; re-read
                const int rfd2 = ::open(keyPath.c_str(), O_RDONLY);
                if (rfd2 >= 0) {
                    (void)::read(rfd2, gKey.data(), gKey.size());
                    ::close(rfd2);
                }
            }
        }
    });
    return gKey;
}

bool constantTimeEqual(const uint8_t* a, const uint8_t* b, size_t n) noexcept
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

void secureZero(void* ptr, size_t len) noexcept
{
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) p[i] = 0;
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

std::optional<std::string> protectSecretToBase64(std::string_view plaintext)
{
    if (plaintext.empty()) return std::string();

    const auto& key = cachedMasterKey();
    std::array<uint8_t, kCCBlockSizeAES128> iv{};
    if (SecRandomCopyBytes(kSecRandomDefault, iv.size(), iv.data()) != errSecSuccess) {
        return std::nullopt;
    }

    // Encrypt-then-MAC format: [0x01][16-byte IV][ciphertext][32-byte HMAC-SHA256]
    std::vector<uint8_t> buf(1 + iv.size() + plaintext.size() + kCCBlockSizeAES128 + CC_SHA256_DIGEST_LENGTH);
    buf[0] = kEnvelopeVersion;
    std::memcpy(buf.data() + 1, iv.data(), iv.size());

    size_t ctLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCEncrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        key.data(), key.size(), iv.data(),
        plaintext.data(), plaintext.size(),
        buf.data() + 1 + iv.size(), plaintext.size() + kCCBlockSizeAES128, &ctLen);
    if (st != kCCSuccess) return std::nullopt;

    const size_t macInputLen = 1 + iv.size() + ctLen;
    CCHmac(kCCHmacAlgSHA256, key.data(), key.size(), buf.data(), macInputLen, buf.data() + macInputLen);
    buf.resize(macInputLen + CC_SHA256_DIGEST_LENGTH);
    return base64Encode(buf.data(), buf.size());
}

std::optional<std::string> unprotectSecretFromBase64(std::string_view b64Ciphertext)
{
    if (b64Ciphertext.empty()) return std::string();
    const auto bytes = base64Decode(b64Ciphertext);
    const size_t minLen = 1 + kCCBlockSizeAES128 + kCCBlockSizeAES128 + CC_SHA256_DIGEST_LENGTH;
    if (bytes.size() < minLen || bytes[0] != kEnvelopeVersion) {
        return std::nullopt;
    }

    const auto& key = cachedMasterKey();
    const size_t macOffset = bytes.size() - CC_SHA256_DIGEST_LENGTH;
    std::array<uint8_t, CC_SHA256_DIGEST_LENGTH> expectedMac{};
    CCHmac(kCCHmacAlgSHA256, key.data(), key.size(), bytes.data(), macOffset, expectedMac.data());
    if (!constantTimeEqual(expectedMac.data(), bytes.data() + macOffset, CC_SHA256_DIGEST_LENGTH)) {
        return std::nullopt;
    }

    const uint8_t* iv = bytes.data() + 1;
    const uint8_t* ct = bytes.data() + 1 + kCCBlockSizeAES128;
    const size_t ctLen = macOffset - (1 + kCCBlockSizeAES128);
    std::vector<uint8_t> plain(ctLen + kCCBlockSizeAES128);

    size_t outLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCDecrypt, kCCAlgorithmAES, kCCOptionPKCS7Padding,
        key.data(), key.size(), iv, ct, ctLen,
        plain.data(), plain.size(), &outLen);
    if (st != kCCSuccess) {
        secureZero(plain.data(), plain.size());
        return std::nullopt;
    }

    std::string result(reinterpret_cast<const char*>(plain.data()), outLen);
    secureZero(plain.data(), plain.size());
    return result;
}

} // namespace omg
