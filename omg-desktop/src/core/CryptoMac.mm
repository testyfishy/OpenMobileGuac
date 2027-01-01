#include "core/Crypto.h"

#include "core/Utf8.h"

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <Security/Security.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <vector>

namespace omg {

namespace {

// Derives a machine/user-scoped 32-byte AES key (stored in macOS Keychain when available,
// with a deterministic per-user fallback for headless CI / sandboxed portable runs).
std::array<uint8_t, 32> deriveLocalMasterKey()
{
    std::array<uint8_t, 32> key{};

    CFStringRef service = CFSTR("com.openmobileguac.desktop.masterkey");
    CFStringRef account = CFSTR("default");

    const void* queryKeys[] = {kSecClass, kSecAttrService, kSecAttrAccount, kSecReturnData, kSecMatchLimit};
    const void* queryVals[] = {kSecClassGenericPassword, service, account, kCFBooleanTrue, kSecMatchLimitOne};
    CFDictionaryRef query = CFDictionaryCreate(
        kCFAllocatorDefault, queryKeys, queryVals, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CFTypeRef result = nullptr;
    if (query && SecItemCopyMatching(query, &result) == errSecSuccess && result) {
        if (CFGetTypeID(result) == CFDataGetTypeID()) {
            CFDataRef data = static_cast<CFDataRef>(result);
            if (CFDataGetLength(data) == 32) {
                std::memcpy(key.data(), CFDataGetBytePtr(data), 32);
                CFRelease(result);
                CFRelease(query);
                return key;
            }
        }
        CFRelease(result);
    }
    if (query) CFRelease(query);

    // Generate a fresh random 32-byte key and attempt to persist it in Keychain
    if (SecRandomCopyBytes(kSecRandomDefault, key.size(), key.data()) == errSecSuccess) {
        CFDataRef keyData = CFDataCreate(kCFAllocatorDefault, key.data(), static_cast<CFIndex>(key.size()));
        if (keyData) {
            const void* addKeys[] = {kSecClass, kSecAttrService, kSecAttrAccount, kSecValueData};
            const void* addVals[] = {kSecClassGenericPassword, service, account, keyData};
            CFDictionaryRef addDict = CFDictionaryCreate(
                kCFAllocatorDefault, addKeys, addVals, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (addDict) {
                OSStatus st = SecItemAdd(addDict, nullptr);
                CFRelease(addDict);
                CFRelease(keyData);
                if (st == errSecSuccess) {
                    return key;
                }
            } else {
                CFRelease(keyData);
            }
        }
    }

    // Deterministic per-user fallback when Keychain is unavailable (e.g. headless CI runner)
    const std::string seed = std::string("omg-desktop-mac-uid-") + std::to_string(getuid());
    CC_SHA256(seed.data(), static_cast<CC_LONG>(seed.size()), key.data());
    return key;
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
    if (plaintext.empty()) {
        return std::string();
    }
    const auto key = deriveLocalMasterKey();
    std::array<uint8_t, kCCBlockSizeAES128> iv{};
    if (SecRandomCopyBytes(kSecRandomDefault, iv.size(), iv.data()) != errSecSuccess) {
        return std::nullopt;
    }

    std::vector<uint8_t> buf(iv.size() + plaintext.size() + kCCBlockSizeAES128);
    std::memcpy(buf.data(), iv.data(), iv.size());

    size_t outLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCEncrypt,
        kCCAlgorithmAES,
        kCCOptionPKCS7Padding,
        key.data(),
        key.size(),
        iv.data(),
        plaintext.data(),
        plaintext.size(),
        buf.data() + iv.size(),
        buf.size() - iv.size(),
        &outLen);
    if (st != kCCSuccess) {
        return std::nullopt;
    }
    buf.resize(iv.size() + outLen);
    return base64Encode(buf.data(), buf.size());
}

std::optional<std::string> unprotectSecretFromBase64(std::string_view b64Ciphertext)
{
    if (b64Ciphertext.empty()) {
        return std::string();
    }
    const auto bytes = base64Decode(b64Ciphertext);
    if (bytes.size() <= kCCBlockSizeAES128) {
        return std::nullopt;
    }
    const auto key = deriveLocalMasterKey();
    const size_t cipherLen = bytes.size() - kCCBlockSizeAES128;
    std::vector<uint8_t> plain(cipherLen + kCCBlockSizeAES128);

    size_t outLen = 0;
    const CCCryptorStatus st = CCCrypt(
        kCCDecrypt,
        kCCAlgorithmAES,
        kCCOptionPKCS7Padding,
        key.data(),
        key.size(),
        bytes.data(),
        bytes.data() + kCCBlockSizeAES128,
        cipherLen,
        plain.data(),
        plain.size(),
        &outLen);
    if (st != kCCSuccess) {
        return std::nullopt;
    }
    return std::string(reinterpret_cast<const char*>(plain.data()), outLen);
}

} // namespace omg
