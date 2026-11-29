#pragma once

#include <QString>
#include <QStringList>
#include <QUrl>

namespace duoguac {

struct ConnectParams {
    QString authToken;
    QString dataSource;
    QString identifier;
    QString type = QStringLiteral("c");
    int width = 1280;
    int height = 720;
    int dpi = 96;
    QString timezone;
    QStringList audioMimetypes;
    QStringList videoMimetypes;
    QStringList imageMimetypes = {
        QStringLiteral("image/png"),
        QStringLiteral("image/jpeg"),
        QStringLiteral("image/webp"),
    };
};

/**
 * Normalizes user-entered server URLs:
 * - trims whitespace
 * - defaults missing scheme to https://
 * - strips query, fragment, and trailing index.html
 * - ensures a trailing '/'
 * Returns an empty string for invalid or unsupported-scheme URLs.
 */
[[nodiscard]] QString normalizeBaseUrl(const QString& input);

/**
 * Generates ordered base URL candidates to probe with GET api/languages.
 * When path is '/', returns [<base>guacamole/, <base>].
 * When path ends with '/guacamole/', returns [<base>].
 * Otherwise returns [<base>, <base>guacamole/], deduplicated.
 */
[[nodiscard]] QStringList probeCandidates(const QString& input, bool includeHttpFallback = false);

/**
 * Generates ordered probe candidates covering both HTTPS and HTTP regardless of
 * whether the user entered a bare host:port, http://..., or https://... URL.
 */
[[nodiscard]] QStringList autoProbeCandidates(const QString& input);

/** Joins baseUrl with a relative REST path such as "api/tokens". */
[[nodiscard]] QUrl buildRestUrl(const QString& baseUrl, const QString& relativePath);

/** Builds the absolute ws:// or wss:// URL for "<baseUrl>/websocket-tunnel". */
[[nodiscard]] QUrl buildWebSocketTunnelUrl(const QString& baseUrl);

/**
 * Encodes Guacamole tunnel connect parameters in the exact order expected by
 * Guacamole 1.6.0 (docs/protocol-notes.md §3.2).
 */
[[nodiscard]] QString buildConnectQuery(const ConnectParams& params);

} // namespace duoguac
