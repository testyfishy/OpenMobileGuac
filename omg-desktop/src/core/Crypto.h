#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace omg {

// SHA-256 hex digest formatted as colon-separated uppercase hex (AA:BB:...:FF) for TLS pins.
std::string sha256ColonHex(const uint8_t* data, size_t len);

// Cryptographically secure random bytes and lowercase hex encoding.
bool csprngBytes(uint8_t* out, size_t len);
std::string csprngHex(size_t numBytes);

// OS-protected secret storage:
// - Windows: DPAPI (CryptProtectData / CryptUnprotectData, Current User scope + app entropy)
// - macOS: Keychain-backed Master KEK + HKDF-SHA256 separated AES-256-CBC + HMAC-SHA256
std::optional<std::string> protectSecretToBase64(std::string_view plaintext);
std::optional<std::string> unprotectSecretFromBase64(std::string_view b64Ciphertext);

// Authenticated encrypted vault blob (entire ConfigStore JSON including credentials & TLS pins):
// - Windows: AES-256-GCM (CNG) with CSPRNG DEK wrapped by DPAPI + app entropy
// - macOS: HKDF-SHA256 separated AES-256-CBC + HMAC-SHA256 backed by Keychain Master KEK
std::optional<std::vector<uint8_t>> sealVaultBlob(std::string_view plaintextJson);
std::optional<std::string> openVaultBlob(const uint8_t* blob, size_t len);

// Zero-sidecar OS vault persistence:
// - Windows: HKCU\Software\OpenMobileGuac REG_BINARY VaultV1
// - macOS: NSUserDefaults standardUserDefaults key "OMGVaultV1"
bool loadOsVaultBlob(std::vector<uint8_t>& outBlob);
bool saveOsVaultBlob(const uint8_t* blob, size_t len);

// Best-effort zero-overwrite, flush/fsync, and delete for legacy sidecar cleanup.
bool secureDeleteFile(const std::string& utf8Path);

// RFC 6143 §7.2.2 VNC Authentication DES-ECB challenge-response (with bit-reversed key bytes).
std::array<uint8_t, 16> vncDesEncryptChallenge(
    const std::array<uint8_t, 16>& challenge,
    std::string_view password);

} // namespace omg
