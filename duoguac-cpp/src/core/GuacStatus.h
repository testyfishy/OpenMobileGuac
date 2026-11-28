#pragma once

#include <QString>

namespace duoguac {

/** Guacamole 1.6.0 protocol status codes (from Guacamole.Status.Code). */
enum class GuacStatusCode : int {
    Success = 0x0000,
    Unsupported = 0x0100,

    ServerError = 0x0200,
    ServerBusy = 0x0201,
    UpstreamTimeout = 0x0202,
    UpstreamError = 0x0203,
    ResourceNotFound = 0x0204,
    ResourceConflict = 0x0205,
    ResourceClosed = 0x0206,
    UpstreamNotFound = 0x0207,
    UpstreamUnavailable = 0x0208,
    SessionConflict = 0x0209,
    SessionTimeout = 0x020A,
    SessionClosed = 0x020B,

    ClientBadRequest = 0x0300,
    ClientUnauthorized = 0x0301,
    ClientForbidden = 0x0303,
    ClientTimeout = 0x0308,
    ClientOverrun = 0x030D,
    ClientBadType = 0x030F,
    ClientTooMany = 0x031D,
};

[[nodiscard]] inline bool isGuacError(GuacStatusCode code) noexcept
{
    const int value = static_cast<int>(code);
    return value < 0 || value > 0x00FF;
}

/**
 * Status codes that indicate a transient network or upstream issue eligible for
 * automatic reconnect (matching docs/protocol-notes.md §3.6 & §6.5).
 * Note: ClientUnauthorized (0x0301) is intentionally excluded so bad credentials
 * are not retried in a loop.
 */
[[nodiscard]] inline bool isAutoReconnectable(GuacStatusCode code) noexcept
{
    switch (code) {
    case GuacStatusCode::ServerError:
    case GuacStatusCode::UpstreamTimeout:
    case GuacStatusCode::UpstreamError:
    case GuacStatusCode::UpstreamNotFound:
    case GuacStatusCode::UpstreamUnavailable:
    case GuacStatusCode::ClientTimeout:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] inline QString guacStatusMessage(GuacStatusCode code)
{
    switch (code) {
    case GuacStatusCode::Success:
        return QStringLiteral("Success");
    case GuacStatusCode::Unsupported:
        return QStringLiteral("Unsupported operation");
    case GuacStatusCode::ServerError:
        return QStringLiteral("Internal server error");
    case GuacStatusCode::ServerBusy:
        return QStringLiteral("Server is busy");
    case GuacStatusCode::UpstreamTimeout:
        return QStringLiteral("Upstream server timed out");
    case GuacStatusCode::UpstreamError:
        return QStringLiteral("Upstream server error");
    case GuacStatusCode::ResourceNotFound:
        return QStringLiteral("Requested resource not found");
    case GuacStatusCode::ResourceConflict:
        return QStringLiteral("Requested resource is in use");
    case GuacStatusCode::ResourceClosed:
        return QStringLiteral("Requested resource is closed");
    case GuacStatusCode::UpstreamNotFound:
        return QStringLiteral("Upstream server not found or unreachable");
    case GuacStatusCode::UpstreamUnavailable:
        return QStringLiteral("Upstream server is unavailable");
    case GuacStatusCode::SessionConflict:
        return QStringLiteral("Session ended due to another connection");
    case GuacStatusCode::SessionTimeout:
        return QStringLiteral("Session ended due to inactivity");
    case GuacStatusCode::SessionClosed:
        return QStringLiteral("Session forcibly closed by server");
    case GuacStatusCode::ClientBadRequest:
        return QStringLiteral("Bad client request");
    case GuacStatusCode::ClientUnauthorized:
        return QStringLiteral("Unauthorized (sign-in expired or rejected)");
    case GuacStatusCode::ClientForbidden:
        return QStringLiteral("Permission denied");
    case GuacStatusCode::ClientTimeout:
        return QStringLiteral("Client response timed out");
    case GuacStatusCode::ClientOverrun:
        return QStringLiteral("Client sent too much data");
    case GuacStatusCode::ClientBadType:
        return QStringLiteral("Unsupported data type");
    case GuacStatusCode::ClientTooMany:
        return QStringLiteral("Too many active client connections");
    }
    return QStringLiteral("Guacamole status 0x%1")
        .arg(static_cast<int>(code), 4, 16, QLatin1Char('0'));
}

[[nodiscard]] inline GuacStatusCode guacStatusFromWebSocketCode(int closeCode) noexcept
{
    switch (closeCode) {
    case 1000:
        return GuacStatusCode::Success;
    case 1006:
    case 1015:
        return GuacStatusCode::UpstreamNotFound;
    case 1001:
    case 1012:
    case 1013:
    case 1014:
        return GuacStatusCode::UpstreamUnavailable;
    default:
        return GuacStatusCode::ServerError;
    }
}

} // namespace duoguac
