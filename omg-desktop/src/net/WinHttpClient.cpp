#include "net/HttpClient.h"

#include "core/Crypto.h"
#include "core/DiagnosticLog.h"
#include "core/Utf8.h"

#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace omg {

namespace {

constexpr DWORD kIgnoreCertFlags =
    SECURITY_FLAG_IGNORE_UNKNOWN_CA
    | SECURITY_FLAG_IGNORE_CERT_CN_INVALID
    | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID
    | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;

constexpr size_t kMaxHttpBodyBytes = 16u * 1024u * 1024u;

std::string sanitizeHeaderValue(std::string_view v)
{
    std::string out;
    out.reserve(v.size());
    for (char c : v) {
        if (c != '\r' && c != '\n' && c != '\0') out.push_back(c);
    }
    return out;
}

std::string stripQueryForLog(std::string_view pathAndQuery)
{
    const size_t q = pathAndQuery.find('?');
    return std::string(q == std::string_view::npos ? pathAndQuery : pathAndQuery.substr(0, q));
}

std::string formatWin32Error(DWORD err)
{
    switch (err) {
    case ERROR_WINHTTP_TIMEOUT:
        return "Connection timed out (WinHTTP 12002)";
    case ERROR_WINHTTP_CANNOT_CONNECT:
        return "Cannot connect to server (WinHTTP 12029)";
    case ERROR_WINHTTP_CONNECTION_ERROR:
        return "Connection aborted or reset by peer (WinHTTP 12030)";
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        return "Server hostname could not be resolved (WinHTTP 12007)";
    case ERROR_WINHTTP_OPERATION_CANCELLED:
        return "Operation cancelled (WinHTTP 12017)";
    case ERROR_WINHTTP_SECURE_FAILURE:
        return "TLS handshake failed (WinHTTP 12175)";
    case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:
        return "Invalid server response (WinHTTP 12152)";
    default: {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "WinHTTP error %lu", static_cast<unsigned long>(err));
        return buf;
    }
    }
}

std::string queryPeerCertSha256(HINTERNET reqHandle)
{
    PCCERT_CONTEXT cert = nullptr;
    DWORD sz = sizeof(cert);
    if (!WinHttpQueryOption(reqHandle, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &cert, &sz) || !cert) {
        return {};
    }
    std::string fp = sha256ColonHex(cert->pbCertEncoded, cert->cbCertEncoded);
    CertFreeCertificateContext(cert);
    return fp;
}

// Atomic handle ownership wrapper so WinHttpCloseHandle is NEVER called twice
// across preSendStatusCallback, cancellation, and normal teardown.
struct AtomicHandle {
    std::atomic<HINTERNET> h{nullptr};

    explicit AtomicHandle(HINTERNET init = nullptr) noexcept : h(init) {}
    ~AtomicHandle() { close(); }

    AtomicHandle(const AtomicHandle&) = delete;
    AtomicHandle& operator=(const AtomicHandle&) = delete;

    HINTERNET get() const noexcept { return h.load(std::memory_order_acquire); }

    HINTERNET take() noexcept { return h.exchange(nullptr, std::memory_order_acq_rel); }

    void reset(HINTERNET next) noexcept
    {
        HINTERNET prev = h.exchange(next, std::memory_order_acq_rel);
        if (prev) WinHttpCloseHandle(prev);
    }

    bool close(bool clearCallback = false) noexcept
    {
        HINTERNET prev = h.exchange(nullptr, std::memory_order_acq_rel);
        if (!prev) return false;
        if (clearCallback) {
            WinHttpSetStatusCallback(prev, nullptr, 0, 0);
        }
        WinHttpCloseHandle(prev);
        return true;
    }
};

// Pre-transmission TLS pin verification context (fires BEFORE WinHTTP writes HTTP headers/body).
struct PreSendPinContext {
    ConfigStore* store = nullptr;
    std::string hostKey;
    AtomicHandle* reqHandle = nullptr;
    std::atomic<bool> pinFailed{false};
};

void CALLBACK preSendStatusCallback(
    HINTERNET hInternet,
    DWORD_PTR dwContext,
    DWORD dwInternetStatus,
    LPVOID,
    DWORD)
{
    if (dwInternetStatus != WINHTTP_CALLBACK_STATUS_SENDING_REQUEST || dwContext == 0) {
        return;
    }
    auto* ctx = reinterpret_cast<PreSendPinContext*>(dwContext);
    if (!ctx->store || !ctx->reqHandle) return;
    const std::string fp = queryPeerCertSha256(hInternet);
    if (fp.empty() || ctx->store->checkTlsPin(ctx->hostKey, fp) != ConfigStore::PinStatus::Match) {
        ctx->pinFailed.store(true, std::memory_order_release);
        // Atomically claim handle ownership before closing so the outer thread NEVER double-closes it.
        HINTERNET toClose = ctx->reqHandle->take();
        if (toClose) {
            WinHttpCloseHandle(toClose);
        }
    }
}

// Tracks an active synchronous WinHTTP WebSocket handshake so cancelPendingWebSockets()
// or cancelFlag can close the handle immediately and unblock WinHttpSendRequest/ReceiveResponse.
struct PendingWsHandshake {
    std::mutex mu;
    AtomicHandle conn;
    AtomicHandle req;
    std::atomic<bool> cancelled{false};
    bool upgraded = false;

    void cancel() noexcept
    {
        cancelled.store(true, std::memory_order_release);
        HINTERNET r = nullptr;
        HINTERNET c = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            r = req.take();
            if (!upgraded) {
                c = conn.take();
            }
        }
        if (r) WinHttpCloseHandle(r);
        if (c) WinHttpCloseHandle(c);
    }

    void closeRemaining(bool clearReqCallback = false) noexcept
    {
        HINTERNET r = nullptr;
        HINTERNET c = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu);
            r = req.take();
            c = conn.take();
        }
        if (r) {
            if (clearReqCallback) WinHttpSetStatusCallback(r, nullptr, 0, 0);
            WinHttpCloseHandle(r);
        }
        if (c) WinHttpCloseHandle(c);
    }
};

// Lightweight scoped watcher that monitors a caller's cancelFlag during blocking WinHTTP connect calls.
class CancelFlagWatcher {
public:
    CancelFlagWatcher(
        std::shared_ptr<std::atomic<bool>> flag,
        std::function<void()> onCancel)
        : flag_(std::move(flag))
        , onCancel_(std::move(onCancel))
    {
        if (flag_) {
            thread_ = std::thread([this] { run(); });
        }
    }

    ~CancelFlagWatcher()
    {
        stop();
    }

    CancelFlagWatcher(const CancelFlagWatcher&) = delete;
    CancelFlagWatcher& operator=(const CancelFlagWatcher&) = delete;

    void stop()
    {
        if (!thread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopped_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }

private:
    void run()
    {
        std::unique_lock<std::mutex> lock(mu_);
        while (!stopped_) {
            if (flag_->load(std::memory_order_acquire)) {
                lock.unlock();
                if (onCancel_) onCancel_();
                return;
            }
            cv_.wait_for(lock, std::chrono::milliseconds(25), [&] { return stopped_; });
        }
    }

    std::shared_ptr<std::atomic<bool>> flag_;
    std::function<void()> onCancel_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stopped_ = false;
    std::thread thread_;
};

class WinHttpWebSocket final : public IWebSocket {
public:
    WinHttpWebSocket(HINTERNET conn, HINTERNET ws, std::string hostKey)
        : conn_(conn)
        , ws_(ws)
        , hostKey_(std::move(hostKey))
    {}

    ~WinHttpWebSocket() override
    {
        close();
        // Wait for any in-flight send/receive calls to exit before freeing member buffers/mutexes
        std::unique_lock<std::mutex> lock(handleMu_);
        opsCv_.wait(lock, [&] { return activeOps_ == 0; });
    }

    bool sendText(std::string_view text) override
    {
        // WinHTTP strictly forbids concurrent WinHttpWebSocketSend calls on a single handle.
        std::lock_guard<std::mutex> sendLock(sendMu_);

        HINTERNET handle = acquireHandle();
        if (!handle) return false;

        struct OpGuard {
            WinHttpWebSocket* self;
            ~OpGuard() { self->releaseOp(); }
        } guard{this};

        if (closed_.load(std::memory_order_acquire)) return false;

        const DWORD err = WinHttpWebSocketSend(
            handle,
            WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            const_cast<char*>(text.data()),
            static_cast<DWORD>(text.size()));
        if (err != ERROR_SUCCESS) {
            if (!closed_.load(std::memory_order_acquire)) {
                diagLog().warn("ws", "WinHttpWebSocketSend failed (" + hostKey_ + "): " + formatWin32Error(err));
            }
            return false;
        }
        return true;
    }

    bool receiveText(std::string& outChunk, WsCloseInfo* outClose = nullptr) override
    {
        std::lock_guard<std::mutex> recvLock(recvMu_);
        outChunk.clear();
        if (outClose) *outClose = WsCloseInfo{};

        HINTERNET handle = acquireHandle();
        if (!handle) {
            if (outClose) {
                outClose->closedCleanly = closed_.load(std::memory_order_acquire);
                outClose->errorMessage = "WebSocket is closed";
            }
            return false;
        }

        struct OpGuard {
            WinHttpWebSocket* self;
            ~OpGuard() { self->releaseOp(); }
        } guard{this};

        if (rxBuf_.size() < 65536) rxBuf_.resize(65536);

        while (!closed_.load(std::memory_order_acquire)) {
            DWORD read = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
            const DWORD err = WinHttpWebSocketReceive(
                handle, rxBuf_.data(), static_cast<DWORD>(rxBuf_.size()), &read, &type);

            if (err != ERROR_SUCCESS) {
                const bool locallyClosed = closed_.load(std::memory_order_acquire);
                const std::string errMsg = formatWin32Error(err);
                if (outClose) {
                    outClose->closedCleanly = locallyClosed;
                    outClose->closeCode = 0;
                    outClose->errorMessage = locallyClosed ? "Closed locally" : errMsg;
                }
                if (!locallyClosed) {
                    diagLog().warn("ws", "WinHttpWebSocketReceive failed (" + hostKey_ + "): " + errMsg);
                }
                return false;
            }

            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                USHORT status = 0;
                char reasonBuf[128]{};
                DWORD consumed = 0;
                const DWORD qErr = WinHttpWebSocketQueryCloseStatus(
                    handle, &status, reasonBuf, static_cast<DWORD>(sizeof(reasonBuf)), &consumed);

                WsCloseInfo info;
                if (qErr == ERROR_SUCCESS) {
                    info.closeCode = static_cast<uint16_t>(status);
                    info.closedCleanly = (status == WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS);
                    if (consumed > 0) {
                        const DWORD safeLen = std::min<DWORD>(consumed, static_cast<DWORD>(sizeof(reasonBuf)));
                        info.closeReason.assign(reasonBuf, safeLen);
                    }
                } else {
                    info.closedCleanly = false;
                    info.closeCode = 1006;
                    info.errorMessage = formatWin32Error(qErr);
                }

                const std::string logMsg = "WebSocket closed by peer (" + hostKey_ + "): code="
                    + std::to_string(info.closeCode)
                    + (info.closeReason.empty() ? "" : (" reason=" + info.closeReason));
                if (info.closedCleanly) {
                    diagLog().info("ws", logMsg);
                } else {
                    diagLog().warn("ws", logMsg);
                }

                if (outClose) *outClose = std::move(info);
                return false;
            }

            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE
                || type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) {
                if (read == 0) {
                    // Empty UTF-8 fragment/frame; continue waiting for real payload
                    continue;
                }
                outChunk.assign(rxBuf_.data(), read);
                return true;
            }

            // Binary messages/fragments are ignored cleanly for Guacamole text streams.
        }

        if (outClose) {
            outClose->closedCleanly = true;
            outClose->errorMessage = "Closed locally";
        }
        return false;
    }

    void close() override
    {
        // Close handles non-blockingly so UI disconnect never freezes on half-open sockets.
        // Atomic handle stealing under handleMu_ guarantees each handle is closed at most once.
        HINTERNET wsToClose = nullptr;
        HINTERNET connToClose = nullptr;
        {
            std::lock_guard<std::mutex> lock(handleMu_);
            if (closed_.exchange(true, std::memory_order_acq_rel) && !ws_ && !conn_) {
                return;
            }
            wsToClose = ws_;
            connToClose = conn_;
            ws_ = nullptr;
            conn_ = nullptr;
        }
        if (wsToClose) WinHttpCloseHandle(wsToClose);
        if (connToClose) WinHttpCloseHandle(connToClose);
    }

private:
    HINTERNET acquireHandle() noexcept
    {
        std::lock_guard<std::mutex> lock(handleMu_);
        if (closed_.load(std::memory_order_acquire) || !ws_) {
            return nullptr;
        }
        ++activeOps_;
        return ws_;
    }

    void releaseOp() noexcept
    {
        std::lock_guard<std::mutex> lock(handleMu_);
        if (activeOps_ > 0) --activeOps_;
        if (activeOps_ == 0) {
            opsCv_.notify_all();
        }
    }

    std::mutex handleMu_;
    std::condition_variable opsCv_;
    std::mutex sendMu_;
    std::mutex recvMu_;
    std::atomic<bool> closed_{false};
    int activeOps_ = 0;
    HINTERNET conn_ = nullptr;
    HINTERNET ws_ = nullptr;
    std::string hostKey_;
    std::vector<char> rxBuf_;
};

} // namespace

ParsedUrl parseHttpOrWsUrl(std::string_view url)
{
    ParsedUrl out;
    const std::wstring wide = toWide(url);
    if (wide.empty()) return out;

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t schemeBuf[16]{};
    wchar_t hostBuf[512]{};
    wchar_t pathBuf[2048]{};
    wchar_t extraBuf[4096]{};

    uc.lpszScheme = schemeBuf;
    uc.dwSchemeLength = static_cast<DWORD>(std::size(schemeBuf));
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostBuf));
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(pathBuf));
    uc.lpszExtraInfo = extraBuf;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extraBuf));

    std::wstring parseTarget = wide;
    bool wasWs = false;
    bool wasWss = false;
    if (parseTarget.rfind(L"wss://", 0) == 0) {
        wasWss = true;
        parseTarget = L"https://" + parseTarget.substr(6);
    } else if (parseTarget.rfind(L"ws://", 0) == 0) {
        wasWs = true;
        parseTarget = L"http://" + parseTarget.substr(5);
    }

    if (!WinHttpCrackUrl(parseTarget.c_str(), static_cast<DWORD>(parseTarget.size()), 0, &uc)) {
        return out;
    }

    out.scheme = wasWss ? "wss"
        : (wasWs ? "ws" : toLowerAscii(toUtf8(std::wstring_view(uc.lpszScheme, uc.dwSchemeLength))));
    out.secure = (out.scheme == "https" || out.scheme == "wss");
    out.host = toLowerAscii(toUtf8(std::wstring_view(uc.lpszHostName, uc.dwHostNameLength)));
    out.port = uc.nPort ? uc.nPort : (out.secure ? 443 : 80);
    out.pathAndQuery = toUtf8(std::wstring_view(uc.lpszUrlPath, uc.dwUrlPathLength))
        + toUtf8(std::wstring_view(uc.lpszExtraInfo, uc.dwExtraInfoLength));
    if (out.pathAndQuery.empty()) out.pathAndQuery = "/";
    out.hostKey = out.host + ":" + std::to_string(out.port);
    out.valid = !out.host.empty();
    return out;
}

struct HttpClient::Impl {
    HINTERNET session = nullptr;
    std::mutex pendingMu;
    std::vector<std::shared_ptr<PendingWsHandshake>> pendingHandshakes;

    Impl()
    {
        const std::wstring ua = toWide(std::string("OpenMobileGuac-Desktop/") + OMG_DESKTOP_VERSION);
        session = WinHttpOpen(
            ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (session) {
            DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
            WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
        } else {
            diagLog().error("http", "WinHttpOpen failed: " + formatWin32Error(GetLastError()));
        }
    }

    ~Impl()
    {
        cancelAllPending();
        if (session) {
            WinHttpCloseHandle(session);
            session = nullptr;
        }
    }

    void registerPending(const std::shared_ptr<PendingWsHandshake>& h)
    {
        std::lock_guard<std::mutex> lock(pendingMu);
        pendingHandshakes.push_back(h);
    }

    void unregisterPending(const std::shared_ptr<PendingWsHandshake>& h)
    {
        std::lock_guard<std::mutex> lock(pendingMu);
        pendingHandshakes.erase(
            std::remove(pendingHandshakes.begin(), pendingHandshakes.end(), h),
            pendingHandshakes.end());
    }

    void cancelAllPending()
    {
        std::vector<std::shared_ptr<PendingWsHandshake>> snapshot;
        {
            std::lock_guard<std::mutex> lock(pendingMu);
            snapshot = pendingHandshakes;
        }
        for (const auto& h : snapshot) {
            if (h) h->cancel();
        }
    }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;

void HttpClient::cancelPendingWebSockets()
{
    if (!impl_) return;
    diagLog().info("ws", "Cancelling pending WinHTTP WebSocket handshakes");
    impl_->cancelAllPending();
}

HttpResponse HttpClient::request(
    std::string_view method,
    std::string_view url,
    std::string_view body,
    std::string_view contentType,
    std::string_view guacToken,
    int timeoutMs)
{
    HttpResponse res;
    if (!impl_ || !impl_->session) {
        res.errorMessage = "WinHTTP session unavailable";
        return res;
    }
    const ParsedUrl pu = parseHttpOrWsUrl(url);
    if (!pu.valid) {
        res.errorMessage = "Invalid URL";
        return res;
    }

    auto verifyOrPrompt = [&](HINTERNET reqHandle, std::string& fp, bool& mismatch) -> bool {
        fp = queryPeerCertSha256(reqHandle);
        if (fp.empty()) return false;
        if (store_) {
            const auto st = store_->checkTlsPin(pu.hostKey, fp);
            if (st == ConfigStore::PinStatus::Match) return true;
            mismatch = (st == ConfigStore::PinStatus::Mismatch);
            if (mismatch) {
                diagLog().warn("tls", "Certificate fingerprint mismatch for " + pu.hostKey);
            }
        }
        if (trustPrompt_ && trustPrompt_(pu.hostKey, fp, mismatch)) {
            if (store_) {
                store_->trustTlsPin(pu.hostKey, fp);
                store_->saveActive();
            }
            diagLog().info("tls", "Trusted TLS certificate pin for " + pu.hostKey);
            return true;
        }
        diagLog().warn("tls", "Rejected untrusted TLS certificate for " + pu.hostKey);
        return false;
    };

    auto executeOnce = [&](bool allowPinnedTls, bool probeCertOnly) -> DWORD {
        AtomicHandle conn(WinHttpConnect(impl_->session, toWide(pu.host).c_str(), pu.port, 0));
        if (!conn.get()) return GetLastError();

        const DWORD reqFlags = pu.secure ? WINHTTP_FLAG_SECURE : 0;
        const std::wstring wMethod = probeCertOnly ? L"HEAD" : toWide(method);
        AtomicHandle req(WinHttpOpenRequest(
            conn.get(), wMethod.c_str(), toWide(pu.pathAndQuery).c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags));
        if (!req.get()) {
            return GetLastError();
        }

        WinHttpSetTimeouts(req.get(), timeoutMs, timeoutMs, timeoutMs, timeoutMs);

        // Disable automatic redirects so credentials/tokens are never forwarded to another host
        DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(req.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));

        PreSendPinContext pinCtx;
        pinCtx.store = store_;
        pinCtx.hostKey = pu.hostKey;
        pinCtx.reqHandle = &req;
        const bool usePinCallback = pu.secure && allowPinnedTls && !probeCertOnly;
        if (pu.secure && (allowPinnedTls || probeCertOnly)) {
            DWORD flags = kIgnoreCertFlags;
            WinHttpSetOption(req.get(), WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
            if (usePinCallback) {
                WinHttpSetStatusCallback(req.get(), &preSendStatusCallback, WINHTTP_CALLBACK_FLAG_SEND_REQUEST, 0);
            }
        }

        std::wstring headers;
        if (!probeCertOnly) {
            const std::string cleanCt = sanitizeHeaderValue(contentType);
            const std::string cleanTok = sanitizeHeaderValue(guacToken);
            if (!cleanCt.empty()) headers += L"Content-Type: " + toWide(cleanCt) + L"\r\n";
            if (!cleanTok.empty()) headers += L"Guacamole-Token: " + toWide(cleanTok) + L"\r\n";
        }

        const LPVOID bodyPtr = (!probeCertOnly && !body.empty()) ? const_cast<char*>(body.data()) : WINHTTP_NO_REQUEST_DATA;
        const DWORD bodyLen = (!probeCertOnly && !body.empty()) ? static_cast<DWORD>(body.size()) : 0;
        const DWORD_PTR ctxArg = usePinCallback ? reinterpret_cast<DWORD_PTR>(&pinCtx) : 0;

        HINTERNET activeReq = req.get();
        BOOL ok = WinHttpSendRequest(
            activeReq,
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            static_cast<DWORD>(headers.size()),
            bodyPtr, bodyLen, bodyLen, ctxArg);

        if (pinCtx.pinFailed.load(std::memory_order_acquire)) {
            // Handle was already closed atomically by preSendStatusCallback before transmitting credentials;
            // never touch `req` again.
            diagLog().warn("tls", "Aborted pinned HTTP request before send due to cert mismatch (" + pu.hostKey + ")");
            return ERROR_WINHTTP_SECURE_FAILURE;
        }

        if (ok) {
            activeReq = req.get();
            ok = activeReq ? WinHttpReceiveResponse(activeReq, nullptr) : FALSE;
        }

        if (!ok) {
            const DWORD err = GetLastError();
            req.close(usePinCallback);
            return err;
        }

        if (probeCertOnly) {
            bool mismatch = false;
            std::string fp;
            const bool trusted = verifyOrPrompt(activeReq, fp, mismatch);
            res.tlsHostKey = pu.hostKey;
            res.tlsFingerprint = fp;
            res.tlsMismatch = mismatch;
            req.close(false);
            return trusted ? ERROR_SUCCESS : ERROR_WINHTTP_SECURE_FAILURE;
        }

        DWORD statusCode = 0;
        DWORD statusLen = sizeof(statusCode);
        WinHttpQueryHeaders(
            activeReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusLen, WINHTTP_NO_HEADER_INDEX);
        res.statusCode = static_cast<int>(statusCode);

        res.body.clear();
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(activeReq, &avail) && avail > 0) {
            const size_t prev = res.body.size();
            if (avail > kMaxHttpBodyBytes || prev > kMaxHttpBodyBytes - avail) {
                diagLog().warn("http", "HTTP response body exceeded 16 MiB cap (" + pu.hostKey + ")");
                res.body.clear();
                req.close(usePinCallback);
                res.errorMessage = "HTTP response exceeded 16 MiB limit";
                return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
            }
            res.body.resize(prev + avail);
            DWORD read = 0;
            if (!WinHttpReadData(activeReq, res.body.data() + prev, avail, &read)) break;
            res.body.resize(prev + read);
        }

        req.close(usePinCallback);
        return ERROR_SUCCESS;
    };

    const bool hasPin = pu.secure && store_ && store_->getTlsPin(pu.hostKey).has_value();
    DWORD err = executeOnce(hasPin, false);
    if (err == ERROR_WINHTTP_SECURE_FAILURE && pu.secure) {
        const DWORD probeErr = executeOnce(false, true);
        if (probeErr == ERROR_SUCCESS) {
            err = executeOnce(true, false);
        } else {
            res.tlsUntrusted = true;
            if (res.tlsHostKey.empty()) res.tlsHostKey = pu.hostKey;
            res.errorMessage = "TLS certificate not trusted";
            return res;
        }
    }
    if (err != ERROR_SUCCESS) {
        if (res.errorMessage.empty()) {
            res.errorMessage = formatWin32Error(err);
        }
        diagLog().warn(
            "http",
            std::string(method) + " " + pu.hostKey + stripQueryForLog(pu.pathAndQuery)
                + " failed: " + res.errorMessage);
    }
    return res;
}

std::unique_ptr<IWebSocket> HttpClient::openWebSocket(
    std::string_view wsUrl,
    std::string_view subprotocol,
    int timeoutMs,
    std::string& outError,
    std::shared_ptr<std::atomic<bool>> cancelFlag)
{
    outError.clear();
    if (!impl_ || !impl_->session) {
        outError = "WinHTTP session unavailable";
        return nullptr;
    }
    const ParsedUrl pu = parseHttpOrWsUrl(wsUrl);
    if (!pu.valid) {
        outError = "Invalid WebSocket URL";
        return nullptr;
    }

    auto isCancelled = [&]() -> bool {
        return cancelFlag && cancelFlag->load(std::memory_order_acquire);
    };

    if (isCancelled()) {
        outError = "Connection cancelled";
        return nullptr;
    }

    diagLog().info("ws", "Opening WinHTTP WebSocket to " + pu.hostKey + stripQueryForLog(pu.pathAndQuery));

    HINTERNET outConn = nullptr;
    HINTERNET outWs = nullptr;

    auto tryUpgrade = [&](bool allowPinnedTls) -> DWORD {
        if (isCancelled()) return ERROR_WINHTTP_OPERATION_CANCELLED;

        auto handshake = std::make_shared<PendingWsHandshake>();
        impl_->registerPending(handshake);
        struct RegGuard {
            HttpClient::Impl* impl;
            std::shared_ptr<PendingWsHandshake> hs;
            ~RegGuard() { impl->unregisterPending(hs); }
        } regGuard{impl_.get(), handshake};

        CancelFlagWatcher cancelWatcher(cancelFlag, [handshake]() {
            handshake->cancel();
        });

        // WinHttpConnect / WinHttpOpenRequest / SetOption do no blocking network I/O;
        // configure handles completely before publishing them to `handshake` so cancel()
        // can never race with setup calls.
        HINTERNET rawConn = WinHttpConnect(impl_->session, toWide(pu.host).c_str(), pu.port, 0);
        if (!rawConn) {
            return (isCancelled() || handshake->cancelled.load(std::memory_order_acquire))
                ? ERROR_WINHTTP_OPERATION_CANCELLED
                : GetLastError();
        }

        const DWORD reqFlags = pu.secure ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET rawReq = WinHttpOpenRequest(
            rawConn, L"GET", toWide(pu.pathAndQuery).c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
        if (!rawReq) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(rawConn);
            return (isCancelled() || handshake->cancelled.load(std::memory_order_acquire))
                ? ERROR_WINHTTP_OPERATION_CANCELLED
                : err;
        }

        WinHttpSetTimeouts(rawReq, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
        DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(rawReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));

        PreSendPinContext pinCtx;
        pinCtx.store = store_;
        pinCtx.hostKey = pu.hostKey;
        pinCtx.reqHandle = &handshake->req;
        const bool usePinCallback = pu.secure && allowPinnedTls;
        if (usePinCallback) {
            DWORD flags = kIgnoreCertFlags;
            WinHttpSetOption(rawReq, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
            WinHttpSetStatusCallback(rawReq, &preSendStatusCallback, WINHTTP_CALLBACK_FLAG_SEND_REQUEST, 0);
        }

        if (!WinHttpSetOption(rawReq, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
            const DWORD err = GetLastError();
            if (usePinCallback) WinHttpSetStatusCallback(rawReq, nullptr, 0, 0);
            WinHttpCloseHandle(rawReq);
            WinHttpCloseHandle(rawConn);
            return err;
        }

        std::wstring headers;
        const std::string cleanSub = sanitizeHeaderValue(subprotocol);
        if (!cleanSub.empty()) {
            headers = L"Sec-WebSocket-Protocol: " + toWide(cleanSub) + L"\r\n";
        }

        {
            std::lock_guard<std::mutex> lock(handshake->mu);
            if (handshake->cancelled.load(std::memory_order_acquire) || isCancelled()) {
                if (usePinCallback) WinHttpSetStatusCallback(rawReq, nullptr, 0, 0);
                WinHttpCloseHandle(rawReq);
                WinHttpCloseHandle(rawConn);
                return ERROR_WINHTTP_OPERATION_CANCELLED;
            }
            handshake->conn.reset(rawConn);
            handshake->req.reset(rawReq);
        }

        const DWORD_PTR ctxArg = usePinCallback ? reinterpret_cast<DWORD_PTR>(&pinCtx) : 0;
        HINTERNET sendReq = handshake->req.get();
        if (handshake->cancelled.load(std::memory_order_acquire) || isCancelled() || !sendReq) {
            handshake->closeRemaining(usePinCallback);
            return ERROR_WINHTTP_OPERATION_CANCELLED;
        }
        BOOL ok = WinHttpSendRequest(
            sendReq, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            static_cast<DWORD>(headers.size()), WINHTTP_NO_REQUEST_DATA, 0, 0, ctxArg);

        if (pinCtx.pinFailed.load(std::memory_order_acquire)) {
            // `req` was already closed atomically inside preSendStatusCallback; only close `conn`.
            handshake->closeRemaining(false);
            diagLog().warn("tls", "Aborted pinned WebSocket handshake before send (" + pu.hostKey + ")");
            return ERROR_WINHTTP_SECURE_FAILURE;
        }

        if (ok && !handshake->cancelled.load(std::memory_order_acquire) && !isCancelled()) {
            HINTERNET activeReq = handshake->req.get();
            ok = activeReq ? WinHttpReceiveResponse(activeReq, nullptr) : FALSE;
        } else if (ok) {
            ok = FALSE;
        }

        if (handshake->cancelled.load(std::memory_order_acquire) || isCancelled()) {
            handshake->closeRemaining(usePinCallback);
            return ERROR_WINHTTP_OPERATION_CANCELLED;
        }

        if (!ok) {
            const DWORD err = GetLastError();
            handshake->closeRemaining(usePinCallback);
            return err;
        }

        // Safely read response status, clear callback, and claim ownership of req + conn under lock
        DWORD statusCode = 0;
        HINTERNET localReq = nullptr;
        HINTERNET localConn = nullptr;
        {
            std::lock_guard<std::mutex> lock(handshake->mu);
            if (handshake->cancelled.load(std::memory_order_acquire) || isCancelled()
                || !handshake->req.get() || !handshake->conn.get()) {
                localReq = handshake->req.take();
                localConn = handshake->conn.take();
                if (localReq) {
                    if (usePinCallback) WinHttpSetStatusCallback(localReq, nullptr, 0, 0);
                    WinHttpCloseHandle(localReq);
                }
                if (localConn) WinHttpCloseHandle(localConn);
                return ERROR_WINHTTP_OPERATION_CANCELLED;
            }

            DWORD statusLen = sizeof(statusCode);
            WinHttpQueryHeaders(
                handshake->req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusLen, WINHTTP_NO_HEADER_INDEX);

            if (usePinCallback) {
                WinHttpSetStatusCallback(handshake->req.get(), nullptr, 0, 0);
            }

            localReq = handshake->req.take();
            localConn = handshake->conn.take();
            handshake->upgraded = true;
        }

        cancelWatcher.stop();

        if (statusCode != 101) {
            WinHttpCloseHandle(localReq);
            WinHttpCloseHandle(localConn);
            outError = "WebSocket upgrade rejected (HTTP " + std::to_string(statusCode) + ")";
            diagLog().warn("ws", outError + " (" + pu.hostKey + ")");
            return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
        }

        HINTERNET ws = WinHttpWebSocketCompleteUpgrade(localReq, 0);
        WinHttpCloseHandle(localReq);
        if (!ws) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(localConn);
            return err;
        }

        if (handshake->cancelled.load(std::memory_order_acquire) || isCancelled()) {
            WinHttpCloseHandle(ws);
            WinHttpCloseHandle(localConn);
            return ERROR_WINHTTP_OPERATION_CANCELLED;
        }

        // P0 FIX #1: Clear the inherited handshake receive timeout (10 s) so idle/credential-wait
        // sessions do NOT silently die with ERROR_WINHTTP_TIMEOUT (12002), and enable WS keepalive.
        DWORD infinite = 0;
        WinHttpSetOption(ws, WINHTTP_OPTION_RECEIVE_TIMEOUT, &infinite, sizeof(infinite));
        WinHttpSetTimeouts(ws, 0, 0, 30000, 0);
#ifdef WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL
        DWORD keepAliveMs = 25000;
        WinHttpSetOption(ws, WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL, &keepAliveMs, sizeof(keepAliveMs));
#endif

        outConn = localConn;
        outWs = ws;
        return ERROR_SUCCESS;
    };

    const bool hasPin = pu.secure && store_ && store_->getTlsPin(pu.hostKey).has_value();
    DWORD err = tryUpgrade(hasPin);
    if (err == ERROR_WINHTTP_SECURE_FAILURE && pu.secure && !isCancelled()) {
        // Probe leaf cert cleanly via empty HEAD before prompting user, then retry upgrade pinned
        const std::string probeUrl = "https://" + pu.hostKey + "/";
        const HttpResponse probe = request("HEAD", probeUrl, "", "", "", 5000);
        if (!isCancelled() && !probe.tlsUntrusted && store_ && store_->getTlsPin(pu.hostKey).has_value()) {
            err = tryUpgrade(true);
        }
    }

    if (err != ERROR_SUCCESS) {
        if (outError.empty()) {
            if (err == ERROR_WINHTTP_OPERATION_CANCELLED || isCancelled()) {
                outError = "Connection cancelled";
            } else if (err == ERROR_WINHTTP_SECURE_FAILURE) {
                outError = "TLS certificate not trusted";
            } else {
                outError = formatWin32Error(err);
            }
        }
        if (err == ERROR_WINHTTP_OPERATION_CANCELLED || isCancelled()) {
            diagLog().info("ws", "WebSocket handshake cancelled (" + pu.hostKey + ")");
        } else {
            diagLog().error("ws", "WebSocket open failed (" + pu.hostKey + "): " + outError);
        }
        return nullptr;
    }

    diagLog().info("ws", "WinHTTP WebSocket connected to " + pu.hostKey);
    return std::make_unique<WinHttpWebSocket>(outConn, outWs, pu.hostKey);
}

} // namespace omg
