#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace omg {

// SHA-256 hex digest formatted as colon-separated uppercase hex (AA:BB:...:FF) for TLS pins.
std::string sha256ColonHex(const uint8_t* data, size_t len);

// OS-protected secret storage:
// - Windows: DPAPI (CryptProtectData / CryptUnprotectData, Current User scope)
// - macOS: AES-256-CBC with a per-user Keychain-backed master key (or portable fallback key)
std::optional<std::string> protectSecretToBase64(std::string_view plaintext);
std::optional<std::string> unprotectSecretFromBase64(std::string_view b64Ciphertext);

// RFC 6143 §7.2.2 VNC Authentication DES-ECB challenge-response (with bit-reversed key bytes).
std::array<uint8_t, 16> vncDesEncryptChallenge(
    const std::array<uint8_t, 16>& challenge,
    std::string_view password);

} // namespace omg
