#pragma once

#include "core/ConfigStore.h"

#include <windows.h>
#include <winhttp.h>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace omg {

struct ParsedUrl {
    bool valid = false;
    bool secure = false;
    std::string scheme;
    std::string host;
    uint16_t port = 0;
    std::string pathAndQuery;
    std::string hostKey; // "host:port"
};

ParsedUrl parseHttpOrWsUrl(std::string_view url);

struct HttpResponse {
    int statusCode = 0;
    std::string body;
    std::string errorMessage;
    bool tlsUntrusted = false;
    std::string tlsHostKey;
    std::string tlsFingerprint;
    bool tlsMismatch = false;
};

// Callback invoked on untrusted/self-signed TLS certificates.
// Returns true to trust & pin this SHA-256 fingerprint, false to reject.
using TlsTrustPromptFn = std::function<bool(const std::string& hostKey, const std::string& sha256Hex, bool isMismatch)>;

class WinHttpClient {
public:
    WinHttpClient();
    ~WinHttpClient();

    WinHttpClient(const WinHttpClient&) = delete;
    WinHttpClient& operator=(const WinHttpClient&) = delete;

    void setConfigStore(ConfigStore* store) noexcept { store_ = store; }
    void setTlsTrustPrompt(TlsTrustPromptFn fn) { trustPrompt_ = std::move(fn); }

    HttpResponse request(
        std::string_view method,
        std::string_view url,
        std::string_view body = "",
        std::string_view contentType = "",
        std::string_view guacToken = "",
        int timeoutMs = 8000);

    // Opens a WinHTTP WebSocket upgraded with Sec-WebSocket-Protocol: guacamole.
    // Returns valid HINTERNET handles on success (caller owns wsHandle, connHandle via struct).
    struct WebSocketHandles {
        HINTERNET connection = nullptr;
        HINTERNET websocket = nullptr;
        std::string errorMessage;
        bool tlsUntrusted = false;

        bool valid() const noexcept { return websocket != nullptr; }
        void close() noexcept;
    };

    WebSocketHandles openWebSocket(
        std::string_view wsUrl,
        std::string_view subprotocol = "guacamole",
        int timeoutMs = 10000);

private:
    bool verifyOrPromptPinnedCert(
        HINTERNET reqHandle,
        const std::string& hostKey,
        std::string& outFingerprint,
        bool& outMismatch);

    HINTERNET session_ = nullptr;
    ConfigStore* store_ = nullptr;
    TlsTrustPromptFn trustPrompt_;
};

} // namespace omg
