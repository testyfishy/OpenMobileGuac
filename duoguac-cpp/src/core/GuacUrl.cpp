#include "core/GuacUrl.h"

#include <QRegularExpression>

namespace duoguac {

namespace {

bool isHttpOrHttps(const QString& scheme)
{
    const QString lower = scheme.toLower();
    return lower == QLatin1String("http") || lower == QLatin1String("https");
}

QString bracketBareIpv6IfNeeded(const QString& input)
{
    static const QRegularExpression bareIpv6Re(
        QStringLiteral("^([0-9a-f]*:[0-9a-f:.]*:[0-9a-f.]*)(%[\\w.-]+)?(/.*)?$"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = bareIpv6Re.match(input);
    if (!match.hasMatch()) {
        return input;
    }
    return QStringLiteral("[%1]%2").arg(match.captured(1), match.captured(3));
}

QString normalizeWithExplicitScheme(const QString& rawUrl)
{
    const QUrl url(rawUrl);
    if (!url.isValid() || !isHttpOrHttps(url.scheme())) {
        return {};
    }
    if (url.host().isEmpty() || !url.userName().isEmpty() || !url.password().isEmpty()) {
        return {};
    }

    QUrl clean;
    clean.setScheme(url.scheme().toLower());
    clean.setHost(url.host().toLower());

    const int port = url.port(-1);
    const int defaultPort = (clean.scheme() == QLatin1String("https")) ? 443 : 80;
    if (port > 0 && port != defaultPort) {
        clean.setPort(port);
    }

    QStringList segments = url.path().split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (!segments.isEmpty()) {
        const QString& last = segments.constLast();
        if (last.compare(QLatin1String("index.html"), Qt::CaseInsensitive) == 0
            || last.compare(QLatin1String("index.htm"), Qt::CaseInsensitive) == 0) {
            segments.removeLast();
        }
    }

    QString path = QStringLiteral("/");
    if (!segments.isEmpty()) {
        path += segments.join(QLatin1Char('/')) + QLatin1Char('/');
    }
    clean.setPath(path);
    return clean.toString();
}

void appendUnique(QStringList& target, const QString& candidate)
{
    if (!candidate.isEmpty() && !target.contains(candidate)) {
        target.append(candidate);
    }
}

QStringList candidatesForNormalized(const QString& normalizedBase)
{
    if (normalizedBase.isEmpty()) {
        return {};
    }

    const QUrl url(normalizedBase);
    const QString path = url.path();

    QStringList out;
    if (path == QLatin1String("/") || path.isEmpty()) {
        appendUnique(out, normalizedBase + QStringLiteral("guacamole/"));
        appendUnique(out, normalizedBase);
    } else if (path.endsWith(QLatin1String("/guacamole/"), Qt::CaseInsensitive)) {
        appendUnique(out, normalizedBase);
    } else {
        appendUnique(out, normalizedBase);
        appendUnique(out, normalizedBase + QStringLiteral("guacamole/"));
    }
    return out;
}

} // namespace

QString normalizeBaseUrl(const QString& input)
{
    QString trimmed = input.trimmed();
    if (trimmed.isEmpty()) {
        return {};
    }

    trimmed = bracketBareIpv6IfNeeded(trimmed);

    static const QRegularExpression schemeRe(
        QStringLiteral("^([a-z][a-z0-9+.-]*)://"),
        QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch schemeMatch = schemeRe.match(trimmed);
    if (schemeMatch.hasMatch()) {
        if (!isHttpOrHttps(schemeMatch.captured(1))) {
            return {};
        }
        return normalizeWithExplicitScheme(trimmed);
    }

    const QString hostPart = trimmed.section(QRegularExpression(QStringLiteral("[/?#]")), 0, 0);
    if (!hostPart.contains(QLatin1Char('[')) && hostPart.count(QLatin1Char(':')) >= 2) {
        return {};
    }

    static const QRegularExpression anyColonSchemeRe(
        QStringLiteral("^[a-z][a-z0-9+.-]*:"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression hostPortRe(
        QStringLiteral("^[^/:?#]+:\\d+(?:[/?#]|$)"));
    if (anyColonSchemeRe.match(trimmed).hasMatch() && !hostPortRe.match(trimmed).hasMatch()) {
        return {};
    }

    if (trimmed.startsWith(QLatin1String("//"))) {
        trimmed = trimmed.mid(2);
    }
    return normalizeWithExplicitScheme(QStringLiteral("https://") + trimmed);
}

QStringList probeCandidates(const QString& input, bool includeHttpFallback)
{
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty()) {
        return {};
    }

    const QString primary = normalizeBaseUrl(trimmed);
    if (primary.isEmpty()) {
        return {};
    }

    QStringList out = candidatesForNormalized(primary);

    static const QRegularExpression schemeRe(
        QStringLiteral("^[a-z][a-z0-9+.-]*://"),
        QRegularExpression::CaseInsensitiveOption);
    const bool hadExplicitScheme = schemeRe.match(trimmed).hasMatch();

    if (!hadExplicitScheme && includeHttpFallback && primary.startsWith(QLatin1String("https://"))) {
        const QString httpBase = QStringLiteral("http://") + primary.mid(8);
        for (const QString& candidate : candidatesForNormalized(httpBase)) {
            appendUnique(out, candidate);
        }
    }

    return out;
}

QStringList autoProbeCandidates(const QString& input)
{
    QStringList out = probeCandidates(input, true);
    if (out.isEmpty()) {
        return out;
    }

    const QStringList initial = out;
    for (const QString& candidate : initial) {
        if (candidate.startsWith(QLatin1String("https://"))) {
            appendUnique(out, QStringLiteral("http://") + candidate.mid(8));
        } else if (candidate.startsWith(QLatin1String("http://"))) {
            appendUnique(out, QStringLiteral("https://") + candidate.mid(7));
        }
    }
    return out;
}

QUrl buildRestUrl(const QString& baseUrl, const QString& relativePath)
{
    QString base = baseUrl.trimmed();
    while (base.endsWith(QLatin1Char('/'))) {
        base.chop(1);
    }
    QString rel = relativePath.trimmed();
    while (rel.startsWith(QLatin1Char('/'))) {
        rel.remove(0, 1);
    }
    return QUrl(base + QLatin1Char('/') + rel);
}

QUrl buildWebSocketTunnelUrl(const QString& baseUrl)
{
    QUrl url = buildRestUrl(baseUrl, QStringLiteral("websocket-tunnel"));
    const QString scheme = url.scheme().toLower();
    if (scheme == QLatin1String("https")) {
        url.setScheme(QStringLiteral("wss"));
    } else if (scheme == QLatin1String("http")) {
        url.setScheme(QStringLiteral("ws"));
    } else {
        return {};
    }
    return url;
}

QString buildConnectQuery(const ConnectParams& params)
{
    const auto encode = [](const QString& value) -> QString {
        return QString::fromUtf8(QUrl::toPercentEncoding(value));
    };

    QString out;
    out.reserve(256);
    out += QStringLiteral("token=") + encode(params.authToken);
    out += QStringLiteral("&GUAC_DATA_SOURCE=") + encode(params.dataSource);
    out += QStringLiteral("&GUAC_ID=") + encode(params.identifier);
    out += QStringLiteral("&GUAC_TYPE=") + encode(params.type);
    out += QStringLiteral("&GUAC_WIDTH=") + QString::number(params.width);
    out += QStringLiteral("&GUAC_HEIGHT=") + QString::number(params.height);
    out += QStringLiteral("&GUAC_DPI=") + QString::number(params.dpi);

    if (!params.timezone.isEmpty()) {
        out += QStringLiteral("&GUAC_TIMEZONE=") + encode(params.timezone);
    }
    for (const QString& mime : params.audioMimetypes) {
        out += QStringLiteral("&GUAC_AUDIO=") + encode(mime);
    }
    for (const QString& mime : params.videoMimetypes) {
        out += QStringLiteral("&GUAC_VIDEO=") + encode(mime);
    }
    for (const QString& mime : params.imageMimetypes) {
        out += QStringLiteral("&GUAC_IMAGE=") + encode(mime);
    }
    return out;
}

} // namespace duoguac
