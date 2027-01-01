#pragma once

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

namespace omg {

enum class GuacErrorSource {
    Client,
    Tunnel,
    Transport,
};

struct GuacStatusInfo {
    int code = 0;
    std::string heading;
    std::string detail;
    bool isAuthError = false;
    bool isTokenExpired = false;
    bool isRetryable = false;
};

namespace guac_status {
inline constexpr int kSuccess = 0x0000;
inline constexpr int kUnsupported = 0x0100;
inline constexpr int kServerError = 0x0200;
inline constexpr int kServerBusy = 0x0201;
inline constexpr int kUpstreamTimeout = 0x0202;
inline constexpr int kUpstreamError = 0x0203;
inline constexpr int kResourceNotFound = 0x0204;
inline constexpr int kResourceConflict = 0x0205;
inline constexpr int kResourceClosed = 0x0206;
inline constexpr int kUpstreamNotFound = 0x0207;
inline constexpr int kUpstreamUnavailable = 0x0208;
inline constexpr int kSessionConflict = 0x0209;
inline constexpr int kSessionTimeout = 0x020A;
inline constexpr int kSessionClosed = 0x020B;
inline constexpr int kClientBadRequest = 0x0300;
inline constexpr int kClientUnauthorized = 0x0301;
inline constexpr int kClientForbidden = 0x0303;
inline constexpr int kClientTimeout = 0x0308;
inline constexpr int kClientOverrun = 0x030D;
inline constexpr int kClientBadType = 0x030F;
inline constexpr int kClientTooMany = 0x031D;
} // namespace guac_status

namespace detail {

inline std::string trimStatusView(std::string_view sv)
{
    size_t start = 0;
    while (start < sv.size()
           && (sv[start] == ' ' || sv[start] == '\t' || sv[start] == '\r' || sv[start] == '\n')) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start
           && (sv[end - 1] == ' ' || sv[end - 1] == '\t' || sv[end - 1] == '\r' || sv[end - 1] == '\n')) {
        --end;
    }
    return std::string(sv.substr(start, end - start));
}

inline bool containsLogOffIgnoreCase(std::string_view sv)
{
    std::string lower;
    lower.reserve(sv.size());
    for (char c : sv) {
        if (c >= 'A' && c <= 'Z') {
            lower.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            lower.push_back(c);
        }
    }
    return lower.find("logged off") != std::string::npos
        || lower.find("logged-off") != std::string::npos
        || lower.find("log off") != std::string::npos
        || lower.find("log-off") != std::string::npos
        || lower.find("logoff") != std::string::npos;
}

inline std::string formatGuacHexCode(int code)
{
    const unsigned int clamped = (code < 0) ? 0u : static_cast<unsigned int>(code);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "0x%04X", clamped);
    return std::string(buf);
}

} // namespace detail

inline std::optional<int> parseGuacCloseReasonCode(std::string_view closeReason)
{
    const std::string trimmed = detail::trimStatusView(closeReason);
    if (trimmed.empty() || trimmed.size() > 6) {
        return std::nullopt;
    }
    int value = 0;
    for (char c : trimmed) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + (c - '0');
        if (value > 65535) {
            return std::nullopt;
        }
    }
    return value;
}

inline GuacStatusInfo describeGuacStatus(
    int code,
    GuacErrorSource source,
    std::string_view serverMessage = "")
{
    GuacStatusInfo info;
    info.code = code;
    const std::string trimmedMsg = detail::trimStatusView(serverMessage);

    switch (code) {
    case guac_status::kSuccess:
        info.heading = "Disconnected";
        info.detail = "The remote session ended cleanly.";
        info.isRetryable = false;
        return info;

    case guac_status::kUnsupported:
        info.heading = "Unsupported operation";
        info.detail = "The server does not support this operation.";
        info.isRetryable = false;
        return info;

    case guac_status::kServerError:
        info.heading = "Server error";
        info.detail = trimmedMsg.empty()
            ? "The Guacamole server hit an internal error."
            : ("The Guacamole server hit an internal error (" + trimmedMsg + ").");
        info.isRetryable = true;
        return info;

    case guac_status::kServerBusy:
        info.heading = "Server busy";
        info.detail = "The server is busy. Try again in a moment.";
        info.isRetryable = true;
        return info;

    case guac_status::kUpstreamTimeout:
        info.heading = "Connection timed out";
        info.detail = "The remote computer is not responding.";
        info.isRetryable = true;
        return info;

    case guac_status::kUpstreamError:
        info.heading = "Remote host error";
        info.detail = trimmedMsg.empty()
            ? "The remote computer reported an error."
            : ("The remote computer reported an error (" + trimmedMsg + ").");
        info.isRetryable = true;
        return info;

    case guac_status::kResourceNotFound:
        info.heading = "Connection not found";
        info.detail = "This connection no longer exists or is unavailable.";
        info.isRetryable = false;
        return info;

    case guac_status::kResourceConflict:
        info.heading = "Connection busy";
        info.detail = "This connection is already in use and does not allow sharing.";
        info.isRetryable = false;
        return info;

    case guac_status::kResourceClosed:
        info.heading = "Connection closed";
        info.detail = "The connection was closed.";
        info.isRetryable = true;
        return info;

    case guac_status::kUpstreamNotFound:
        info.heading = "Remote host unreachable";
        info.detail = (source == GuacErrorSource::Tunnel)
            ? "Could not reach the server or WebSocket tunnel."
            : "The remote computer could not be found or is unreachable.";
        info.isRetryable = true;
        return info;

    case guac_status::kUpstreamUnavailable:
        info.heading = (source == GuacErrorSource::Tunnel)
            ? "Connection closed"
            : "Remote host unavailable";
        info.detail = (source == GuacErrorSource::Tunnel)
            ? "The server closed the connection."
            : "The remote computer is unavailable (it may be off or refusing connections).";
        info.isRetryable = true;
        return info;

    case guac_status::kSessionConflict:
        info.heading = "Session in use / conflict";
        info.detail = "Another session took over this connection.";
        info.isRetryable = false;
        return info;

    case guac_status::kSessionTimeout:
        info.heading = "Session timed out";
        info.detail = "The session timed out due to inactivity.";
        info.isRetryable = false;
        return info;

    case guac_status::kSessionClosed:
        info.heading = detail::containsLogOffIgnoreCase(trimmedMsg)
            ? "Signed out"
            : "Disconnected by the server";
        info.detail = trimmedMsg.empty()
            ? "The session was closed by the remote computer or an administrator."
            : trimmedMsg;
        info.isRetryable = false;
        return info;

    case guac_status::kClientBadRequest:
        info.heading = "Invalid connection request";
        info.detail = trimmedMsg.empty()
            ? "The server rejected the connection parameters."
            : trimmedMsg;
        info.isRetryable = false;
        return info;

    case guac_status::kClientUnauthorized:
        if (source == GuacErrorSource::Tunnel) {
            info.heading = "Sign-in expired";
            info.detail = "Your Guacamole session token expired. Sign in again to continue.";
            info.isTokenExpired = true;
            info.isAuthError = false;
        } else {
            info.heading = "Authentication failed";
            info.detail = "The remote host rejected the username or password.";
            info.isAuthError = true;
            info.isTokenExpired = false;
        }
        info.isRetryable = false;
        return info;

    case guac_status::kClientForbidden:
        if (source == GuacErrorSource::Tunnel) {
            info.heading = "Sign-in expired";
            info.detail = "Your Guacamole session does not have permission for this connection. Sign in again to continue.";
            info.isTokenExpired = true;
            info.isAuthError = false;
        } else {
            info.heading = "Authentication failed";
            info.detail = "The remote host rejected the username or password.";
            info.isAuthError = true;
            info.isTokenExpired = false;
        }
        info.isRetryable = false;
        return info;

    case guac_status::kClientTimeout:
        info.heading = "Connection timed out";
        info.detail = "The connection to the server timed out.";
        info.isRetryable = true;
        return info;

    case guac_status::kClientOverrun:
        info.heading = "Data limit exceeded";
        info.detail = "Too much data was sent to the server.";
        info.isRetryable = false;
        return info;

    case guac_status::kClientBadType:
        info.heading = "Unsupported data type";
        info.detail = "The server refused data of an unsupported type.";
        info.isRetryable = false;
        return info;

    case guac_status::kClientTooMany:
        info.heading = "Too many connections";
        info.detail = "Too many sessions are open for this account or connection.";
        info.isRetryable = false;
        return info;

    default:
        break;
    }

    if (code >= 0x0300 && code <= 0x03FF) {
        info.heading = "Request refused";
        info.detail = trimmedMsg.empty()
            ? ("The request was refused (code " + detail::formatGuacHexCode(code) + ").")
            : trimmedMsg;
        info.isRetryable = false;
    } else {
        info.heading = "Connection error";
        info.detail = trimmedMsg.empty()
            ? ("The connection failed (code " + detail::formatGuacHexCode(code) + ").")
            : trimmedMsg;
        info.isRetryable = (source == GuacErrorSource::Transport);
    }
    return info;
}

} // namespace omg
