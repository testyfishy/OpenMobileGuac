#include "net/WinHttpClient.h"

#include "core/Crypto.h"
#include "core/Utf8.h"

#include <wincrypt.h>

#include <cstdio>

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

    // WinHttpCrackUrl supports http/https; temporarily normalize ws/wss for parsing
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

    out.scheme = wasWss ? "wss" : (wasWs ? "ws" : toLowerAscii(toUtf8(std::wstring_view(uc.lpszScheme, uc.dwSchemeLength))));
    out.secure = (out.scheme == "https" || out.scheme == "wss");
    out.host = toLowerAscii(toUtf8(std::wstring_view(uc.lpszHostName, uc.dwHostNameLength)));
    out.port = uc.nPort ? uc.nPort : (out.secure ? 443 : 80);
    out.pathAndQuery = toUtf8(std::wstring_view(uc.lpszUrlPath, uc.dwUrlPathLength))
        + toUtf8(std::wstring_view(uc.lpszExtraInfo, uc.dwExtraInfoLength));
    if (out.pathAndQuery.empty()) {
        out.pathAndQuery = "/";
    }
    out.hostKey = out.host + ":" + std::to_string(out.port);
    out.valid = !out.host.empty();
    return out;
}

void WinHttpClient::WebSocketHandles::close() noexcept
{
    if (websocket) {
        WinHttpCloseHandle(websocket);
        websocket = nullptr;
    }
    if (connection) {
        WinHttpCloseHandle(connection);
        connection = nullptr;
    }
}

WinHttpClient::WinHttpClient()
{
    const std::wstring ua = toWide(std::string("OpenMobileGuac-Desktop/") + OMG_DESKTOP_VERSION);
    session_ = WinHttpOpen(
        ua.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (session_) {
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
        WinHttpSetOption(session_, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }
}

WinHttpClient::~WinHttpClient()
{
    if (session_) {
        WinHttpCloseHandle(session_);
        session_ = nullptr;
    }
}

bool WinHttpClient::verifyOrPromptPinnedCert(
    HINTERNET reqHandle,
    const std::string& hostKey,
    std::string& outFingerprint,
    bool& outMismatch)
{
    outFingerprint = queryPeerCertSha256(reqHandle);
    if (outFingerprint.empty()) {
        return false;
    }
    if (store_) {
        const auto status = store_->checkTlsPin(hostKey, outFingerprint);
        if (status == ConfigStore::PinStatus::Match) {
            return true;
        }
        outMismatch = (status == ConfigStore::PinStatus::Mismatch);
    }
    if (trustPrompt_ && trustPrompt_(hostKey, outFingerprint, outMismatch)) {
        if (store_) {
            store_->trustTlsPin(hostKey, outFingerprint);
            if (!store_->activePath().empty()) {
                store_->save(store_->activePath());
            }
        }
        return true;
    }
    return false;
}

HttpResponse WinHttpClient::request(
    std::string_view method,
    std::string_view url,
    std::string_view body,
    std::string_view contentType,
    std::string_view guacToken,
    int timeoutMs)
{
    HttpResponse res;
    if (!session_) {
        res.errorMessage = "WinHTTP session unavailable";
        return res;
    }
    const ParsedUrl pu = parseHttpOrWsUrl(url);
    if (!pu.valid) {
        res.errorMessage = "Invalid URL";
        return res;
    }

    auto executeOnce = [&](bool allowPinnedTls, bool probeCertOnly) -> DWORD {
        HINTERNET conn = WinHttpConnect(session_, toWide(pu.host).c_str(), pu.port, 0);
        if (!conn) return GetLastError();

        const DWORD reqFlags = pu.secure ? WINHTTP_FLAG_SECURE : 0;
        const std::wstring wMethod = probeCertOnly ? L"HEAD" : toWide(method);
        HINTERNET req = WinHttpOpenRequest(
            conn,
            wMethod.c_str(),
            toWide(pu.pathAndQuery).c_str(),
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            reqFlags);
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
            if (!contentType.empty()) {
                headers += L"Content-Type: " + toWide(contentType) + L"\r\n";
            }
            if (!guacToken.empty()) {
                headers += L"Guacamole-Token: " + toWide(guacToken) + L"\r\n";
            }
        }

        const LPVOID bodyPtr = (!probeCertOnly && !body.empty()) ? const_cast<char*>(body.data()) : WINHTTP_NO_REQUEST_DATA;
        const DWORD bodyLen = (!probeCertOnly && !body.empty()) ? static_cast<DWORD>(body.size()) : 0;

        BOOL ok = WinHttpSendRequest(
            req,
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            static_cast<DWORD>(headers.size()),
            bodyPtr,
            bodyLen,
            bodyLen,
            0);
        if (ok) {
            ok = WinHttpReceiveResponse(req, nullptr);
        }
        if (!ok) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return err;
        }

        if (probeCertOnly) {
            bool mismatch = false;
            std::string fp;
            const bool trusted = verifyOrPromptPinnedCert(req, pu.hostKey, fp, mismatch);
            res.tlsHostKey = pu.hostKey;
            res.tlsFingerprint = fp;
            res.tlsMismatch = mismatch;
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return trusted ? ERROR_SUCCESS : ERROR_WINHTTP_SECURE_FAILURE;
        }

        // If we connected via pinned cert override, double-check that the leaf cert still matches the pin!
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
            req,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode,
            &statusLen,
            WINHTTP_NO_HEADER_INDEX);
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
        // Safely inspect leaf cert via empty HEAD probe (no credentials sent!) before prompting user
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

WinHttpClient::WebSocketHandles WinHttpClient::openWebSocket(
    std::string_view wsUrl,
    std::string_view subprotocol,
    int timeoutMs)
{
    WebSocketHandles out;
    if (!session_) {
        out.errorMessage = "WinHTTP session unavailable";
        return out;
    }
    const ParsedUrl pu = parseHttpOrWsUrl(wsUrl);
    if (!pu.valid) {
        out.errorMessage = "Invalid WebSocket URL";
        return out;
    }

    auto tryUpgrade = [&](bool allowPinnedTls) -> DWORD {
        HINTERNET conn = WinHttpConnect(session_, toWide(pu.host).c_str(), pu.port, 0);
        if (!conn) return GetLastError();

        const DWORD reqFlags = pu.secure ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET req = WinHttpOpenRequest(
            conn,
            L"GET",
            toWide(pu.pathAndQuery).c_str(),
            nullptr,
            WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES,
            reqFlags);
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
            req,
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            static_cast<DWORD>(headers.size()),
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0);
        if (ok) {
            ok = WinHttpReceiveResponse(req, nullptr);
        }
        if (!ok) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            return err;
        }

        if (pu.secure && allowPinnedTls) {
            std::string fp;
            bool mismatch = false;
            if (!verifyOrPromptPinnedCert(req, pu.hostKey, fp, mismatch)) {
                WinHttpCloseHandle(req);
                WinHttpCloseHandle(conn);
                return ERROR_WINHTTP_SECURE_FAILURE;
            }
        }

        DWORD statusCode = 0;
        DWORD statusLen = sizeof(statusCode);
        WinHttpQueryHeaders(
            req,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode,
            &statusLen,
            WINHTTP_NO_HEADER_INDEX);
        if (statusCode != 101) {
            WinHttpCloseHandle(req);
            WinHttpCloseHandle(conn);
            out.errorMessage = "WebSocket upgrade rejected (HTTP " + std::to_string(statusCode) + ")";
            return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
        }

        HINTERNET ws = WinHttpWebSocketCompleteUpgrade(req, 0);
        WinHttpCloseHandle(req);
        if (!ws) {
            const DWORD err = GetLastError();
            WinHttpCloseHandle(conn);
            return err;
        }

        out.connection = conn;
        out.websocket = ws;
        return ERROR_SUCCESS;
    };

    const bool hasPin = pu.secure && store_ && store_->getTlsPin(pu.hostKey).has_value();
    DWORD err = tryUpgrade(hasPin);
    if (err == ERROR_WINHTTP_SECURE_FAILURE && pu.secure && !hasPin) {
        err = tryUpgrade(true);
    }

    if (err != ERROR_SUCCESS && out.errorMessage.empty()) {
        if (err == ERROR_WINHTTP_SECURE_FAILURE) {
            out.tlsUntrusted = true;
            out.errorMessage = "TLS certificate not trusted";
        } else {
            out.errorMessage = formatWin32Error(err);
        }
    }
    return out;
}

} // namespace omg
