#include "core/Crypto.h"

#include "core/SecureString.h"
#include "core/Utf8.h"

#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <winreg.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace omg {

namespace {

// Domain-separated 32-byte application entropy for Windows DPAPI.
constexpr std::array<uint8_t, 32> kAppDpapiEntropy = {
    0x4F, 0x4D, 0x47, 0x2D, 0x44, 0x65, 0x73, 0x6B,
    0x74, 0x6F, 0x70, 0x2D, 0x56, 0x61, 0x75, 0x6C,
    0x74, 0x2D, 0x56, 0x31, 0x2D, 0x8A, 0xC3, 0x5E,
    0x19, 0xF4, 0x72, 0xB1, 0x06, 0xD8, 0x49, 0xE7,
};

constexpr char kVaultMagic[4] = {'O', 'M', 'G', 'V'};
constexpr uint8_t kVaultVersion = 1;
constexpr uint8_t kVaultFlagsWinGcm = 0;
constexpr size_t kVaultHeaderBytes = 8;
constexpr size_t kVaultNonceBytes = 12;
constexpr size_t kVaultTagBytes = 16;
constexpr size_t kVaultPrefixBytes = kVaultHeaderBytes + kVaultNonceBytes + kVaultTagBytes;
constexpr size_t kMaxVaultBytes = 16u * 1024u * 1024u;

constexpr wchar_t kVaultRegSubKey[] = L"Software\\OpenMobileGuac";
constexpr wchar_t kVaultRegValueName[] = L"VaultV1";

DATA_BLOB appEntropyBlob() noexcept
{
    DATA_BLOB blob{};
    blob.cbData = static_cast<DWORD>(kAppDpapiEntropy.size());
    blob.pbData = const_cast<BYTE*>(kAppDpapiEntropy.data());
    return blob;
}

std::array<uint8_t, 13> buildVaultAad(const uint8_t header[kVaultHeaderBytes]) noexcept
{
    std::array<uint8_t, 13> aad{};
    aad[0] = 'O';
    aad[1] = 'M';
    aad[2] = 'G';
    aad[3] = 'V';
    aad[4] = '1';
    std::memcpy(aad.data() + 5, header, kVaultHeaderBytes);
    return aad;
}

struct ScopedAesGcm {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    std::vector<uint8_t> keyObj;

    ~ScopedAesGcm()
    {
        if (key) {
            BCryptDestroyKey(key);
            key = nullptr;
        }
        if (!keyObj.empty()) {
            secureWipe(keyObj.data(), keyObj.size());
        }
        if (alg) {
            BCryptCloseAlgorithmProvider(alg, 0);
            alg = nullptr;
        }
    }

    bool init(const uint8_t* rawKey, size_t rawKeyLen)
    {
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) {
            return false;
        }
        if (BCryptSetProperty(
                alg, BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_GCM)), 0) != 0) {
            return false;
        }
        DWORD objLen = 0;
        DWORD got = 0;
        if (BCryptGetProperty(
                alg, BCRYPT_OBJECT_LENGTH,
                reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &got, 0) != 0
            || objLen == 0) {
            return false;
        }
        keyObj.resize(objLen);
        if (BCryptGenerateSymmetricKey(
                alg, &key, keyObj.data(), objLen,
                const_cast<PUCHAR>(rawKey), static_cast<ULONG>(rawKeyLen), 0) != 0) {
            return false;
        }
        return true;
    }
};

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

bool csprngBytes(uint8_t* out, size_t len)
{
    if (len == 0) return true;
    if (!out) return false;
    size_t offset = 0;
    while (offset < len) {
        const ULONG chunk = static_cast<ULONG>(
            std::min<size_t>(len - offset, static_cast<size_t>(0x40000000u)));
        if (BCryptGenRandom(nullptr, out + offset, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            secureWipe(out, offset);
            return false;
        }
        offset += chunk;
    }
    return true;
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
    if (plaintext.empty()) {
        return std::string();
    }
    if (plaintext.size() > kMaxVaultBytes) {
        return std::nullopt;
    }
    DATA_BLOB in{};
    in.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(plaintext.data()));
    in.cbData = static_cast<DWORD>(plaintext.size());
    DATA_BLOB entropy = appEntropyBlob();
    DATA_BLOB out{};
    if (!CryptProtectData(
            &in, L"OMGDesktop", &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::nullopt;
    }
    std::string encoded = base64Encode(out.pbData, out.cbData);
    secureWipe(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return encoded;
}

std::optional<std::string> unprotectSecretFromBase64(std::string_view b64Ciphertext)
{
    if (b64Ciphertext.empty()) {
        return std::string();
    }
    auto bytes = base64Decode(b64Ciphertext);
    if (bytes.empty() || bytes.size() > kMaxVaultBytes) {
        return std::nullopt;
    }
    DATA_BLOB in{};
    in.pbData = bytes.data();
    in.cbData = static_cast<DWORD>(bytes.size());
    DATA_BLOB entropy = appEntropyBlob();
    DATA_BLOB out{};

    // Try app-specific entropy first, then fallback to nullptr entropy for legacy migration.
    BOOL ok = CryptUnprotectData(
        &in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    if (!ok) {
        ok = CryptUnprotectData(
            &in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out);
    }
    if (!ok) {
        return std::nullopt;
    }
    std::string plaintext(reinterpret_cast<const char*>(out.pbData), out.cbData);
    secureWipe(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plaintext;
}

std::optional<std::vector<uint8_t>> sealVaultBlob(std::string_view plaintextJson)
{
    if (plaintextJson.size() > kMaxVaultBytes) {
        return std::nullopt;
    }

    std::array<uint8_t, 32> dek{};
    std::array<uint8_t, kVaultNonceBytes> nonce{};
    std::array<uint8_t, kVaultTagBytes> tag{};

    if (!csprngBytes(dek.data(), dek.size()) || !csprngBytes(nonce.data(), nonce.size())) {
        secureWipe(dek.data(), dek.size());
        return std::nullopt;
    }

    // Wrap DEK with DPAPI + application entropy
    DATA_BLOB dekIn{};
    dekIn.pbData = dek.data();
    dekIn.cbData = static_cast<DWORD>(dek.size());
    DATA_BLOB entropy = appEntropyBlob();
    DATA_BLOB wrappedOut{};
    if (!CryptProtectData(
            &dekIn, L"OMGDesktopVaultDEK", &entropy, nullptr, nullptr,
            CRYPTPROTECT_UI_FORBIDDEN, &wrappedOut)) {
        secureWipe(dek.data(), dek.size());
        return std::nullopt;
    }

    if (wrappedOut.cbData == 0 || wrappedOut.cbData > 65535u) {
        secureWipe(wrappedOut.pbData, wrappedOut.cbData);
        LocalFree(wrappedOut.pbData);
        secureWipe(dek.data(), dek.size());
        return std::nullopt;
    }

    const uint16_t wrappedDekLen = static_cast<uint16_t>(wrappedOut.cbData);
    std::vector<uint8_t> wrappedDek(wrappedOut.pbData, wrappedOut.pbData + wrappedOut.cbData);
    LocalFree(wrappedOut.pbData);

    // Header: [4-byte magic "OMGV"][u8 ver=1][u8 flags=0][u16 wrappedDekLen LE]
    uint8_t header[kVaultHeaderBytes]{};
    std::memcpy(header, kVaultMagic, 4);
    header[4] = kVaultVersion;
    header[5] = kVaultFlagsWinGcm;
    header[6] = static_cast<uint8_t>(wrappedDekLen & 0xFFu);
    header[7] = static_cast<uint8_t>((wrappedDekLen >> 8) & 0xFFu);

    auto aad = buildVaultAad(header);

    ScopedAesGcm gcm;
    if (!gcm.init(dek.data(), dek.size())) {
        secureWipe(dek.data(), dek.size());
        return std::nullopt;
    }

    std::vector<uint8_t> ciphertext(plaintextJson.size());
    uint8_t dummyByte = 0;
    PUCHAR inPtr = plaintextJson.empty()
        ? &dummyByte
        : reinterpret_cast<PUCHAR>(const_cast<char*>(plaintextJson.data()));
    PUCHAR outPtr = ciphertext.empty() ? &dummyByte : ciphertext.data();

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
    BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
    authInfo.pbNonce = nonce.data();
    authInfo.cbNonce = static_cast<ULONG>(nonce.size());
    authInfo.pbAuthData = aad.data();
    authInfo.cbAuthData = static_cast<ULONG>(aad.size());
    authInfo.pbTag = tag.data();
    authInfo.cbTag = static_cast<ULONG>(tag.size());

    ULONG cbResult = 0;
    const NTSTATUS status = BCryptEncrypt(
        gcm.key,
        inPtr, static_cast<ULONG>(plaintextJson.size()),
        &authInfo,
        nullptr, 0,
        outPtr, static_cast<ULONG>(ciphertext.size()),
        &cbResult, 0);

    secureWipe(dek.data(), dek.size());

    if (status != 0 || cbResult != ciphertext.size()) {
        return std::nullopt;
    }

    // Envelope: [header(8)][nonce(12)][tag(16)][wrappedDek][ciphertext]
    std::vector<uint8_t> blob;
    blob.reserve(kVaultPrefixBytes + wrappedDek.size() + ciphertext.size());
    blob.insert(blob.end(), header, header + kVaultHeaderBytes);
    blob.insert(blob.end(), nonce.begin(), nonce.end());
    blob.insert(blob.end(), tag.begin(), tag.end());
    blob.insert(blob.end(), wrappedDek.begin(), wrappedDek.end());
    blob.insert(blob.end(), ciphertext.begin(), ciphertext.end());
    return blob;
}

std::optional<std::string> openVaultBlob(const uint8_t* blob, size_t len)
{
    if (!blob || len < kVaultPrefixBytes || len > kMaxVaultBytes) {
        return std::nullopt;
    }
    if (std::memcmp(blob, kVaultMagic, 4) != 0
        || blob[4] != kVaultVersion
        || blob[5] != kVaultFlagsWinGcm) {
        return std::nullopt;
    }

    const uint16_t wrappedDekLen = static_cast<uint16_t>(
        static_cast<uint16_t>(blob[6]) | (static_cast<uint16_t>(blob[7]) << 8));
    if (wrappedDekLen == 0 || kVaultPrefixBytes + wrappedDekLen > len) {
        return std::nullopt;
    }

    const uint8_t* noncePtr = blob + kVaultHeaderBytes;
    const uint8_t* tagPtr = blob + kVaultHeaderBytes + kVaultNonceBytes;
    const uint8_t* wrappedDekPtr = blob + kVaultPrefixBytes;
    const uint8_t* ctPtr = wrappedDekPtr + wrappedDekLen;
    const size_t ctLen = len - (kVaultPrefixBytes + wrappedDekLen);

    // Unwrap DEK via DPAPI + app entropy
    DATA_BLOB in{};
    in.pbData = const_cast<BYTE*>(wrappedDekPtr);
    in.cbData = static_cast<DWORD>(wrappedDekLen);
    DATA_BLOB entropy = appEntropyBlob();
    DATA_BLOB out{};
    if (!CryptUnprotectData(
            &in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::nullopt;
    }

    if (out.cbData != 32) {
        secureWipe(out.pbData, out.cbData);
        LocalFree(out.pbData);
        return std::nullopt;
    }

    std::array<uint8_t, 32> dek{};
    std::memcpy(dek.data(), out.pbData, dek.size());
    secureWipe(out.pbData, out.cbData);
    LocalFree(out.pbData);

    auto aad = buildVaultAad(blob);

    ScopedAesGcm gcm;
    if (!gcm.init(dek.data(), dek.size())) {
        secureWipe(dek.data(), dek.size());
        return std::nullopt;
    }

    std::string plaintext(ctLen, '\0');
    uint8_t dummyByte = 0;
    PUCHAR inPtr = (ctLen == 0) ? &dummyByte : const_cast<PUCHAR>(ctPtr);
    PUCHAR outPtr = (ctLen == 0)
        ? &dummyByte
        : reinterpret_cast<PUCHAR>(plaintext.data());

    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
    BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
    authInfo.pbNonce = const_cast<PUCHAR>(noncePtr);
    authInfo.cbNonce = static_cast<ULONG>(kVaultNonceBytes);
    authInfo.pbAuthData = aad.data();
    authInfo.cbAuthData = static_cast<ULONG>(aad.size());
    authInfo.pbTag = const_cast<PUCHAR>(tagPtr);
    authInfo.cbTag = static_cast<ULONG>(kVaultTagBytes);

    ULONG cbResult = 0;
    const NTSTATUS status = BCryptDecrypt(
        gcm.key,
        inPtr, static_cast<ULONG>(ctLen),
        &authInfo,
        nullptr, 0,
        outPtr, static_cast<ULONG>(ctLen),
        &cbResult, 0);

    secureWipe(dek.data(), dek.size());

    if (status != 0 || cbResult != ctLen) {
        secureWipeString(plaintext);
        return std::nullopt;
    }

    return plaintext;
}

bool loadOsVaultBlob(std::vector<uint8_t>& outBlob)
{
    outBlob.clear();
    DWORD cbData = 0;
    LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER, kVaultRegSubKey, kVaultRegValueName,
        RRF_RT_REG_BINARY, nullptr, nullptr, &cbData);
    if (st != ERROR_SUCCESS || cbData == 0 || cbData > kMaxVaultBytes) {
        return false;
    }

    outBlob.resize(cbData);
    st = RegGetValueW(
        HKEY_CURRENT_USER, kVaultRegSubKey, kVaultRegValueName,
        RRF_RT_REG_BINARY, nullptr, outBlob.data(), &cbData);
    if (st == ERROR_MORE_DATA && cbData > 0 && cbData <= kMaxVaultBytes) {
        outBlob.resize(cbData);
        st = RegGetValueW(
            HKEY_CURRENT_USER, kVaultRegSubKey, kVaultRegValueName,
            RRF_RT_REG_BINARY, nullptr, outBlob.data(), &cbData);
    }
    if (st != ERROR_SUCCESS) {
        outBlob.clear();
        return false;
    }
    outBlob.resize(cbData);
    return !outBlob.empty();
}

bool saveOsVaultBlob(const uint8_t* blob, size_t len)
{
    if (!blob || len == 0 || len > kMaxVaultBytes) {
        return false;
    }
    HKEY hKey = nullptr;
    LSTATUS st = RegCreateKeyExW(
        HKEY_CURRENT_USER, kVaultRegSubKey, 0, nullptr,
        REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr);
    if (st != ERROR_SUCCESS || !hKey) {
        return false;
    }
    st = RegSetValueExW(
        hKey, kVaultRegValueName, 0, REG_BINARY, blob, static_cast<DWORD>(len));
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS;
}

bool secureDeleteFile(const std::string& utf8Path)
{
    if (utf8Path.empty()) return false;
    const std::wstring wPath = toWide(utf8Path);

    // Clear read-only attribute if set so we can overwrite before deletion.
    const DWORD attrs = GetFileAttributesW(wPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) {
        SetFileAttributesW(wPath.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    }

    HANDLE h = CreateFileW(
        wPath.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
            std::array<uint8_t, 4096> zeros{};
            LONGLONG remaining = sz.QuadPart;
            LARGE_INTEGER zeroPos{};
            SetFilePointerEx(h, zeroPos, nullptr, FILE_BEGIN);
            while (remaining > 0) {
                const DWORD chunk = static_cast<DWORD>(
                    std::min<LONGLONG>(remaining, static_cast<LONGLONG>(zeros.size())));
                DWORD written = 0;
                if (!WriteFile(h, zeros.data(), chunk, &written, nullptr) || written == 0) {
                    break;
                }
                remaining -= written;
            }
            FlushFileBuffers(h);
        }
        CloseHandle(h);
    }
    return DeleteFileW(wPath.c_str()) != 0;
}

} // namespace omg
