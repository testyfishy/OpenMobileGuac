#pragma once

#include "core/ConfigStore.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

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

using TlsTrustPromptFn = std::function<bool(const std::string& hostKey, const std::string& sha256Hex, bool isMismatch)>;

struct WsCloseInfo {
    bool closedCleanly = false;
    uint16_t closeCode = 0;      // e.g., 1000, 1006, 1008, 1011
    std::string closeReason;     // e.g., "769" (Guacamole numeric status code)
    std::string errorMessage;    // OS / WinHTTP / NSURLSession error
};

class IWebSocket {
public:
    virtual ~IWebSocket() = default;
    virtual bool sendText(std::string_view text) = 0;
    // Blocks until a message/chunk arrives. Returns false on close or error.
    virtual bool receiveText(std::string& outChunk, WsCloseInfo* outClose = nullptr) = 0;
    virtual void close() = 0;
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    void setConfigStore(ConfigStore* store) noexcept { store_ = store; }
    void setTlsTrustPrompt(TlsTrustPromptFn fn) { trustPrompt_ = std::move(fn); }

    HttpResponse request(
        std::string_view method,
        std::string_view url,
        std::string_view body = "",
        std::string_view contentType = "",
        std::string_view guacToken = "",
        int timeoutMs = 8000);

    std::unique_ptr<IWebSocket> openWebSocket(
        std::string_view wsUrl,
        std::string_view subprotocol,
        int timeoutMs,
        std::string& outError,
        std::shared_ptr<std::atomic<bool>> cancelFlag = nullptr);

    void cancelPendingWebSockets();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    ConfigStore* store_ = nullptr;
    TlsTrustPromptFn trustPrompt_;
};

} // namespace omg
