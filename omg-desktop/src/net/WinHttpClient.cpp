#include "net/HttpClient.h"

#include "core/Crypto.h"
#include "core/Utf8.h"

#include <windows.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <cstdio>
#include <mutex>
#include <vector>

namespace omg {

namespace {

constexpr DWORD kIgnoreCertFlags =
    SECURITY_FLAG_IGNORE_UNKNOWN_CA
    | SECURITY_FLAG_IGNORE_CERT_CN_INVALID
    | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID
    | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE;

std::string formatWin32Error(DWORD err)
{
    char buf[128];
    std::snprintf(buf, sizeof(buf), "WinHTTP error %lu", static_cast<unsigned long>(err));
    return buf;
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

class WinHttpWebSocket final : public IWebSocket {
public:
    WinHttpWebSocket(HINTERNET conn, HINTERNET ws) : conn_(conn), ws_(ws) {}
    ~WinHttpWebSocket() override { close(); }

    bool sendText(std::string_view text) override
    {
        HINTERNET handle = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            handle = ws_;
        }
        if (!handle) return false;
        const DWORD err = WinHttpWebSocketSend(
            handle,
            WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
            const_cast<char*>(text.data()),
            static_cast<DWORD>(text.size()));
        return err == ERROR_SUCCESS;
    }

    bool receiveText(std::string& outChunk) override
    {
        HINTERNET handle = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            handle = ws_;
        }
        if (!handle) return false;

        if (rxBuf_.size() < 65536) rxBuf_.resize(65536);
        DWORD read = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
        const DWORD err = WinHttpWebSocketReceive(
            handle, rxBuf_.data(), static_cast<DWORD>(rxBuf_.size()), &read, &type);
        if (err != ERROR_SUCCESS || type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
            return false;
        }
        outChunk.assign(rxBuf_.data(), read);
        return true;
    }

    void close() override
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (ws_) {
            WinHttpWebSocketClose(ws_, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(ws_);
            ws_ = nullptr;
        }
        if (conn_) {
            WinHttpCloseHandle(conn_);
            conn_ = nullptr;
        }
    }

private:
    std::mutex mu_;
    HINTERNET conn_ = nullptr;
    HINTERNET ws_ = nullptr;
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

    Impl()
    {
        const std::wstring ua = toWide(std::string("OpenMobileGuac-Desktop/") + OMG_DESKTOP_VERSION);
        session = WinHttpOpen(
            ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (session) {
            DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
            WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
        }
    }

    ~Impl()
    {
        if (session) {
            WinHttpCloseHandle(session);
            session = nullptr;
        }
    }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;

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
        }
        if (trustPrompt_ && trustPrompt_(pu.hostKey, fp, mismatch)) {
            if (store_) {
                store_->trustTlsPin(pu.hostKey, fp);
                if (!store_->activePath().empty()) store_->save(store_->activePath());
            }
            return true;
        }
        return false;
    };

    auto executeOnce = [&](bool allowPinnedTls, bool probeCertOnly) -> DWORD {
        HINTERNET conn = WinHttpConnect(impl_->session, toWide(pu.host).c_str(), pu.port, 0);
        if (!conn) return GetLastError();

        const DWORD reqFlags = pu.secure ? WINHTTP_FLAG_SECURE : 0;
        const std::wstring wMethod = probeCertOnly ? L"HEAD" : toWide(method);
        HINTERNET req = WinHttpOpenRequest(
            conn, wMethod.c_str(), toWide(pu.pathAndQuery).c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
        if (!req) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(conn);
            return err;
        }

        WinHttpSetTimeouts(req, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
        if (pu.secure && (allowPinnedTls || probeCertOnly)) {
            DWORD flags = kIgnoreCertFlags;
            WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
        }

        std::wstring headers;
        if (!probeCertOnly) {
            if (!contentType.empty()) headers += L"Content-Type: " + toWide(contentType) + L"\r\n";
            if (!guacToken.empty()) headers += L"Guacamole-Token: " + toWide(guacToken) + L"\r\n";
        }

        const LPVOID bodyPtr = (!probeCertOnly && !body.empty()) ? const_cast<char*>(body.data()) : WINHTTP_NO_REQUEST_DATA;
        const DWORD bodyLen = (!probeCertOnly && !body.empty()) ? static_cast<DWORD>(body.size()) : 0;

        BOOL ok = WinHttpSendRequest(
            req,
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            static_cast<DWORD>(headers.size()),
            bodyPtr, bodyLen, bodyLen, 0);
        if (ok) ok = WinHttpReceiveResponse(req, nullptr);
        if (!ok) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return err;
        }

        if (probeCertOnly) {
            bool mismatch = false;
            std::string fp;
            const bool trusted = verifyOrPrompt(req, fp, mismatch);
            res.tlsHostKey = pu.hostKey;
            res.tlsFingerprint = fp;
            res.tlsMismatch = mismatch;
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return trusted ? ERROR_SUCCESS : ERROR_WINHTTP_SECURE_FAILURE;
        }

        if (pu.secure && allowPinnedTls) {
            const std::string fp = queryPeerCertSha256(req);
            if (!store_ || store_->checkTlsPin(pu.hostKey, fp) != ConfigStore::PinStatus::Match) {
                WinHttpCloseHandle(req);
                WinHttpCloseHandle(conn);
                return ERROR_WINHTTP_SECURE_FAILURE;
            }
        }

        DWORD statusCode = 0;
        DWORD statusLen = sizeof(statusCode);
        WinHttpQueryHeaders(
            req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusLen, WINHTTP_NO_HEADER_INDEX);
        res.statusCode = static_cast<int>(statusCode);

        res.body.clear();
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
            const size_t prev = res.body.size();
            if (prev + avail > 16u * 1024u * 1024u) break;
            res.body.resize(prev + avail);
            DWORD read = 0;
            if (!WinHttpReadData(req, res.body.data() + prev, avail, &read)) break;
            res.body.resize(prev + read);
        }

        WinHttpCloseHandle(req);
        WinHttpCloseHandle(conn);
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
            res.errorMessage = "TLS certificate not trusted";
            return res;
        }
    }
    if (err != ERROR_SUCCESS) {
        res.errorMessage = formatWin32Error(err);
    }
    return res;
}

std::unique_ptr<IWebSocket> HttpClient::openWebSocket(
    std::string_view wsUrl,
    std::string_view subprotocol,
    int timeoutMs,
    std::string& outError)
{
    if (!impl_ || !impl_->session) {
        outError = "WinHTTP session unavailable";
        return nullptr;
    }
    const ParsedUrl pu = parseHttpOrWsUrl(wsUrl);
    if (!pu.valid) {
        outError = "Invalid WebSocket URL";
        return nullptr;
    }

    HINTERNET outConn = nullptr;
    HINTERNET outWs = nullptr;

    auto tryUpgrade = [&](bool allowPinnedTls) -> DWORD {
        HINTERNET conn = WinHttpConnect(impl_->session, toWide(pu.host).c_str(), pu.port, 0);
        if (!conn) return GetLastError();

        const DWORD reqFlags = pu.secure ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(
            conn, L"GET", toWide(pu.pathAndQuery).c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
        if (!req) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(conn);
            return err;
        }

        WinHttpSetTimeouts(req, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
        if (pu.secure && allowPinnedTls) {
            DWORD flags = kIgnoreCertFlags;
            WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &flags, sizeof(flags));
        }

        if (!WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0)) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return err;
        }

        std::wstring headers;
        if (!subprotocol.empty()) {
            headers = L"Sec-WebSocket-Protocol: " + toWide(subprotocol) + L"\r\n";
        }

        BOOL ok = WinHttpSendRequest(
            req, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            static_cast<DWORD>(headers.size()), WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
        if (ok) ok = WinHttpReceiveResponse(req, nullptr);
        if (!ok) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return err;
        }

        if (pu.secure && allowPinnedTls) {
            const std::string fp = queryPeerCertSha256(req);
            bool okPin = false;
            bool mismatch = false;
            if (store_) {
                const auto st = store_->checkTlsPin(pu.hostKey, fp);
                okPin = (st == ConfigStore::PinStatus::Match);
                mismatch = (st == ConfigStore::PinStatus::Mismatch);
            }
            if (!okPin && trustPrompt_ && trustPrompt_(pu.hostKey, fp, mismatch)) {
                if (store_) {
                    store_->trustTlsPin(pu.hostKey, fp);
                    if (!store_->activePath().empty()) store_->save(store_->activePath());
                }
                okPin = true;
            }
            if (!okPin) {
                WinHttpCloseHandle(req);
                WinHttpCloseHandle(conn);
                return ERROR_WINHTTP_SECURE_FAILURE;
            }
        }

        DWORD statusCode = 0;
        DWORD statusLen = sizeof(statusCode);
        WinHttpQueryHeaders(
            req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusLen, WINHTTP_NO_HEADER_INDEX);
        if (statusCode != 101) {
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            outError = "WebSocket upgrade rejected (HTTP " + std::to_string(statusCode) + ")";
            return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
        }

        HINTERNET ws = WinHttpWebSocketCompleteUpgrade(req, 0);
        WinHttpCloseHandle(req);
        if (!ws) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(conn);
            return err;
        }

        outConn = conn;
        outWs = ws;
        return ERROR_SUCCESS;
    };

    const bool hasPin = pu.secure && store_ && store_->getTlsPin(pu.hostKey).has_value();
    DWORD err = tryUpgrade(hasPin);
    if (err == ERROR_WINHTTP_SECURE_FAILURE && pu.secure && !hasPin) {
        err = tryUpgrade(true);
    }

    if (err != ERROR_SUCCESS) {
        if (outError.empty()) {
            outError = (err == ERROR_WINHTTP_SECURE_FAILURE)
                ? "TLS certificate not trusted"
                : formatWin32Error(err);
        }
        return nullptr;
    }
    return std::make_unique<WinHttpWebSocket>(outConn, outWs);
}

} // namespace omg
