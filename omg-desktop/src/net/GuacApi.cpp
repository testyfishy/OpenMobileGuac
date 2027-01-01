#include "net/GuacApi.h"

#include "core/DiagnosticLog.h"
#include "core/Json.h"
#include "core/SecureString.h"
#include "core/Utf8.h"

#include <algorithm>

namespace omg {

namespace {

bool startsWithIgnoreCase(std::string_view s, std::string_view prefix)
{
    if (s.size() < prefix.size()) return false;
    return toLowerAscii(s.substr(0, prefix.size())) == toLowerAscii(prefix);
}

bool endsWithIgnoreCase(std::string_view s, std::string_view suffix)
{
    if (s.size() < suffix.size()) return false;
    return toLowerAscii(s.substr(s.size() - suffix.size())) == toLowerAscii(suffix);
}

void pushUnique(std::vector<std::string>& list, std::string item)
{
    if (item.empty()) return;
    if (std::find(list.begin(), list.end(), item) == list.end()) {
        list.push_back(std::move(item));
    }
}

void addPathVariants(std::vector<std::string>& out, const std::string& base)
{
    const ParsedUrl pu = parseHttpOrWsUrl(base);
    if (pu.pathAndQuery == "/") {
        pushUnique(out, base + "guacamole/");
        pushUnique(out, base);
    } else if (endsWithIgnoreCase(base, "/guacamole/")) {
        pushUnique(out, base);
    } else {
        pushUnique(out, base);
        pushUnique(out, base + "guacamole/");
    }
}

void collectGroupConnections(
    const JsonValue& node,
    const std::string& dataSource,
    const std::string& prefix,
    std::vector<GuacConnectionItem>& out)
{
    if (!node.isObject()) return;

    if (const JsonValue* conns = node.find("childConnections"); conns && conns->isArray()) {
        for (const JsonValue& c : conns->asArray()) {
            if (!c.isObject()) continue;
            GuacConnectionItem item;
            item.id = c.getString("identifier");
            item.name = c.getString("name");
            item.protocol = toLowerAscii(c.getString("protocol", "vnc"));
            item.dataSource = dataSource;
            item.groupPath = prefix;
            item.targetType = "c";
            if (!item.id.empty()) {
                out.push_back(std::move(item));
            }
        }
    }

    if (const JsonValue* groups = node.find("childConnectionGroups"); groups && groups->isArray()) {
        for (const JsonValue& g : groups->asArray()) {
            if (!g.isObject()) continue;
            const std::string gname = g.getString("name");
            const std::string gtype = toLowerAscii(g.getString("type"));
            const std::string gid = g.getString("identifier");
            if (gtype == "balancing" && !gid.empty()) {
                GuacConnectionItem item;
                item.id = gid;
                item.name = gname.empty() ? ("Group " + gid) : gname;
                item.protocol = "group";
                item.dataSource = dataSource;
                item.groupPath = prefix;
                item.targetType = "g";
                out.push_back(std::move(item));
            }
            const std::string nextPrefix = prefix.empty() ? gname : (prefix + " / " + gname);
            collectGroupConnections(g, dataSource, nextPrefix, out);
        }
    }
}

} // namespace

std::string normalizeGuacBaseUrl(std::string_view input)
{
    std::string s = trim(input);
    if (s.empty()) return {};

    const bool hasScheme = (s.find("://") != std::string::npos);
    if (!hasScheme) {
        if (s.rfind("//", 0) == 0) {
            s = s.substr(2);
        }
        s = "https://" + s;
    }

    ParsedUrl pu = parseHttpOrWsUrl(s);
    if (!pu.valid || (pu.scheme != "http" && pu.scheme != "https")) {
        return {};
    }

    // Strip query/fragment and index.html
    std::string path = pu.pathAndQuery;
    const size_t q = path.find_first_of("?#");
    if (q != std::string::npos) {
        path = path.substr(0, q);
    }
    if (endsWithIgnoreCase(path, "/index.html")) {
        path = path.substr(0, path.size() - 10);
    } else if (endsWithIgnoreCase(path, "/index.htm")) {
        path = path.substr(0, path.size() - 9);
    }
    if (path.empty() || path.back() != '/') {
        path.push_back('/');
    }

    const uint16_t defaultPort = pu.secure ? 443 : 80;
    std::string result = pu.scheme + "://" + pu.host;
    if (pu.port != defaultPort) {
        result += ":" + std::to_string(pu.port);
    }
    result += path;
    return result;
}

std::vector<std::string> guacProbeCandidates(std::string_view input)
{
    const std::string trimmed = trim(input);
    if (trimmed.empty()) return {};

    const std::string primary = normalizeGuacBaseUrl(trimmed);
    if (primary.empty()) return {};

    std::vector<std::string> out;
    addPathVariants(out, primary);
    return out;
}

std::string buildGuacWebSocketUrl(
    std::string_view baseUrl,
    std::string_view authToken,
    std::string_view connectionId,
    std::string_view dataSource,
    int width,
    int height,
    int dpi,
    bool speedMode,
    std::string_view targetType,
    bool allowWebp)
{
    std::string norm = normalizeGuacBaseUrl(baseUrl);
    if (norm.empty()) return {};

    if (startsWithIgnoreCase(norm, "https://")) {
        norm = "wss://" + norm.substr(8);
    } else if (startsWithIgnoreCase(norm, "http://")) {
        norm = "ws://" + norm.substr(7);
    }

    const std::string_view cleanType = targetType.empty() ? std::string_view("c") : targetType;
    std::string url = norm + "websocket-tunnel?token=" + urlEncode(authToken)
        + "&GUAC_DATA_SOURCE=" + urlEncode(dataSource)
        + "&GUAC_ID=" + urlEncode(connectionId)
        + "&GUAC_TYPE=" + urlEncode(cleanType)
        + "&GUAC_WIDTH=" + std::to_string(std::max(320, width))
        + "&GUAC_HEIGHT=" + std::to_string(std::max(240, height))
        + "&GUAC_DPI=" + std::to_string(std::clamp(dpi, 96, 384))
        + "&GUAC_IMAGE=image%2Fjpeg&GUAC_IMAGE=image%2Fpng";
    // Only advertise WebP in Quality mode when the local OS image decoder supports WebP.
    if (!speedMode && allowWebp) {
        url += "&GUAC_IMAGE=image%2Fwebp";
    }
    return url;
}

GuacResolveResult resolveGuacServerUrlSecure(
    HttpClient& http,
    std::string_view userInput,
    bool allowHttpFallback)
{
    GuacResolveResult out;
    const std::string trimmed = trim(userInput);
    const bool hadExplicitScheme = (trimmed.find("://") != std::string::npos);
    const std::string primary = normalizeGuacBaseUrl(trimmed);
    const auto candidates = guacProbeCandidates(trimmed);
    if (primary.empty() || candidates.empty()) {
        out.errorMessage = "Invalid server address";
        return out;
    }

    std::string lastErr = "Could not reach Guacamole server";
    for (const std::string& cand : candidates) {
        const HttpResponse res = http.request("GET", cand + "api/languages", "", "", "", 3500);
        if (res.statusCode == 200) {
            if (auto json = parseJson(res.body); json && json->isObject()) {
                diagLog().info("guac-api", "Resolved Guacamole server at " + cand);
                out.baseUrl = cand;
                return out;
            }
        }
        if (res.tlsUntrusted) {
            out.tlsUntrusted = true;
            out.errorMessage = "TLS certificate rejected for " + res.tlsHostKey;
            diagLog().warn("guac-api", out.errorMessage);
            return out;
        }
        if (!res.errorMessage.empty()) {
            lastErr = res.errorMessage;
        } else if (res.statusCode > 0) {
            lastErr = "HTTP " + std::to_string(res.statusCode);
        }
    }

    // Never silently downgrade bare hostnames from https:// to http://.
    if (!hadExplicitScheme && startsWithIgnoreCase(primary, "https://")) {
        const std::string httpBase = "http://" + primary.substr(8);
        if (!allowHttpFallback) {
            out.httpFallbackAvailable = true;
            out.httpCandidateUrl = httpBase;
            out.errorMessage = lastErr;
            diagLog().warn("guac-api", "HTTPS probe failed (" + lastErr + "); explicit HTTP confirmation required");
            return out;
        }

        std::vector<std::string> httpCandidates;
        addPathVariants(httpCandidates, httpBase);
        for (const std::string& cand : httpCandidates) {
            const HttpResponse res = http.request("GET", cand + "api/languages", "", "", "", 3500);
            if (res.statusCode == 200) {
                if (auto json = parseJson(res.body); json && json->isObject()) {
                    diagLog().warn("guac-api", "Resolved Guacamole server over unencrypted HTTP at " + cand);
                    out.baseUrl = cand;
                    return out;
                }
            }
            if (!res.errorMessage.empty()) {
                lastErr = res.errorMessage;
            } else if (res.statusCode > 0) {
                lastErr = "HTTP " + std::to_string(res.statusCode);
            }
        }
    }

    out.errorMessage = lastErr;
    diagLog().error("guac-api", "Server resolution failed: " + lastErr);
    return out;
}

std::string resolveGuacServerUrl(HttpClient& http, std::string_view userInput, std::string& outError)
{
    const GuacResolveResult res = resolveGuacServerUrlSecure(http, userInput, false);
    if (res.baseUrl.empty()) {
        outError = res.errorMessage;
    }
    return res.baseUrl;
}

GuacLoginResult guacLogin(
    HttpClient& http,
    std::string_view baseUrl,
    const std::vector<std::pair<std::string, std::string>>& formFields)
{
    GuacLoginResult out;
    std::string body;
    for (size_t i = 0; i < formFields.size(); ++i) {
        if (i > 0) body.push_back('&');
        body += urlEncode(formFields[i].first);
        body.push_back('=');
        body += urlEncode(formFields[i].second);
    }

    const HttpResponse res = http.request(
        "POST",
        std::string(baseUrl) + "api/tokens",
        body,
        "application/x-www-form-urlencoded; charset=utf-8",
        "",
        8000);
    secureWipeString(body);

    if (res.statusCode == 200) {
        const auto json = parseJson(res.body);
        if (json && json->isObject() && !json->getString("authToken").empty()) {
            out.ok = true;
            out.session.baseUrl = std::string(baseUrl);
            out.session.authToken = json->getString("authToken");
            out.session.username = json->getString("username");
            out.session.dataSource = json->getString("dataSource");
            if (const JsonValue* ds = json->find("availableDataSources"); ds && ds->isArray()) {
                for (const JsonValue& d : ds->asArray()) {
                    if (d.isString() && !d.asString().empty()) {
                        out.session.availableDataSources.push_back(d.asString());
                    }
                }
            }
            if (out.session.availableDataSources.empty() && !out.session.dataSource.empty()) {
                out.session.availableDataSources.push_back(out.session.dataSource);
            }
            diagLog().info("guac-api", "Authenticated to Guacamole (" + std::to_string(out.session.availableDataSources.size()) + " data source(s))");
            return out;
        }
        out.errorMessage = "Malformed authentication response";
        diagLog().error("guac-api", out.errorMessage);
        return out;
    }

    if (auto errJson = parseJson(res.body); errJson && errJson->isObject()) {
        const std::string type = errJson->getString("type");
        const std::string msg = errJson->getString("message");
        if (type == "INSUFFICIENT_CREDENTIALS") {
            out.needsMoreInput = true;
            if (const JsonValue* exp = errJson->find("expected"); exp && exp->isArray()) {
                for (const JsonValue& f : exp->asArray()) {
                    if (f.isObject()) {
                        out.expectedFields.push_back({f.getString("name"), f.getString("type", "TEXT")});
                    }
                }
            }
            diagLog().info("guac-api", "Guacamole requested additional authentication fields (" + std::to_string(out.expectedFields.size()) + ")");
        } else {
            diagLog().warn("guac-api", "Guacamole login failed (" + type + ")");
        }
        out.errorMessage = msg.empty() ? ("Authentication failed (" + type + ")") : msg;
        return out;
    }

    out.errorMessage = !res.errorMessage.empty()
        ? res.errorMessage
        : ("Authentication failed (HTTP " + std::to_string(res.statusCode) + ")");
    diagLog().error("guac-api", out.errorMessage);
    return out;
}

bool guacLogout(HttpClient& http, const GuacAuthSession& session)
{
    if (session.baseUrl.empty() || session.authToken.empty()) {
        return false;
    }
    const std::string norm = normalizeGuacBaseUrl(session.baseUrl);
    if (norm.empty()) {
        return false;
    }
    std::string url = norm + "api/tokens/" + urlEncode(session.authToken);
    const HttpResponse res = http.request("DELETE", url, "", "", "", 1500);
    secureWipeString(url);

    const bool ok = (res.statusCode == 204 || res.statusCode == 200);
    if (ok) {
        diagLog().info("guac-api", "Revoked Guacamole session token at " + norm);
    } else {
        diagLog().warn("guac-api", "Guacamole logout returned HTTP " + std::to_string(res.statusCode));
    }
    return ok;
}

GuacConnectionsResult guacFetchConnections(HttpClient& http, const GuacAuthSession& session)
{
    GuacConnectionsResult out;
    if (session.availableDataSources.empty()) {
        out.ok = false;
        out.errorMessage = "No Guacamole data sources available";
        return out;
    }

    bool anySucceeded = false;
    std::string lastError;
    for (const std::string& ds : session.availableDataSources) {
        const std::string url = session.baseUrl + "api/session/data/" + urlEncode(ds)
            + "/connectionGroups/ROOT/tree";
        const HttpResponse res = http.request("GET", url, "", "", session.authToken, 8000);
        if (res.statusCode == 200) {
            if (auto json = parseJson(res.body); json && json->isObject()) {
                collectGroupConnections(*json, ds, "", out.items);
                anySucceeded = true;
            } else {
                lastError = "Malformed connection list response from data source " + ds;
            }
        } else if (res.statusCode == 401 || res.statusCode == 403) {
            out.sessionExpired = true;
            out.errorMessage = "Session expired — please sign in again";
            diagLog().warn("guac-api", "Connection tree fetch returned HTTP " + std::to_string(res.statusCode));
            return out;
        } else {
            lastError = !res.errorMessage.empty()
                ? res.errorMessage
                : ("HTTP " + std::to_string(res.statusCode) + " from data source " + ds);
            diagLog().warn("guac-api", "Failed to load data source '" + ds + "': " + lastError);
        }
    }

    if (!anySucceeded) {
        out.ok = false;
        out.errorMessage = lastError.empty()
            ? "Could not load connections from Guacamole server"
            : lastError;
        diagLog().error("guac-api", "All Guacamole data sources failed: " + out.errorMessage);
        return out;
    }

    out.ok = true;
    return out;
}

} // namespace omg
