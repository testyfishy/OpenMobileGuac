#include "net/GuacApi.h"

#include "core/Json.h"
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
            if (!item.id.empty()) {
                out.push_back(std::move(item));
            }
        }
    }

    if (const JsonValue* groups = node.find("childConnectionGroups"); groups && groups->isArray()) {
        for (const JsonValue& g : groups->asArray()) {
            if (!g.isObject()) continue;
            const std::string gname = g.getString("name");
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
    std::string trimmed = trim(input);
    if (trimmed.empty()) return {};

    const bool hadExplicitScheme = (trimmed.find("://") != std::string::npos);
    const std::string primary = normalizeGuacBaseUrl(trimmed);
    if (primary.empty()) return {};

    auto addVariants = [](std::vector<std::string>& out, const std::string& base) {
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
    };

    std::vector<std::string> out;
    addVariants(out, primary);

    if (!hadExplicitScheme && startsWithIgnoreCase(primary, "https://")) {
        const std::string httpBase = "http://" + primary.substr(8);
        addVariants(out, httpBase);
    }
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
    bool speedMode)
{
    std::string norm = normalizeGuacBaseUrl(baseUrl);
    if (norm.empty()) return {};

    if (startsWithIgnoreCase(norm, "https://")) {
        norm = "wss://" + norm.substr(8);
    } else if (startsWithIgnoreCase(norm, "http://")) {
        norm = "ws://" + norm.substr(7);
    }

    std::string url = norm + "websocket-tunnel?token=" + urlEncode(authToken)
        + "&GUAC_DATA_SOURCE=" + urlEncode(dataSource)
        + "&GUAC_ID=" + urlEncode(connectionId)
        + "&GUAC_TYPE=c"
        + "&GUAC_WIDTH=" + std::to_string(std::max(320, width))
        + "&GUAC_HEIGHT=" + std::to_string(std::max(240, height))
        + "&GUAC_DPI=" + std::to_string(std::clamp(dpi, 96, 384))
        + "&GUAC_IMAGE=image%2Fjpeg&GUAC_IMAGE=image%2Fpng";
    // In Quality mode advertise WebP as well; in Speed mode JPEG+PNG keeps guacd fast with crisp text
    if (!speedMode) {
        url += "&GUAC_IMAGE=image%2Fwebp";
    }
    return url;
}

std::string resolveGuacServerUrl(WinHttpClient& http, std::string_view userInput, std::string& outError)
{
    const auto candidates = guacProbeCandidates(userInput);
    if (candidates.empty()) {
        outError = "Invalid server address";
        return {};
    }

    std::string lastErr = "Could not reach Guacamole server";
    for (const std::string& cand : candidates) {
        const HttpResponse res = http.request("GET", cand + "api/languages", "", "", "", 3500);
        if (res.statusCode == 200) {
            if (auto json = parseJson(res.body); json && json->isObject()) {
                return cand;
            }
        }
        if (res.tlsUntrusted) {
            outError = "TLS certificate rejected for " + res.tlsHostKey;
            return {};
        }
        if (!res.errorMessage.empty()) {
            lastErr = res.errorMessage;
        } else if (res.statusCode > 0) {
            lastErr = "HTTP " + std::to_string(res.statusCode);
        }
    }
    outError = lastErr;
    return {};
}

GuacLoginResult guacLogin(
    WinHttpClient& http,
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
            return out;
        }
        out.errorMessage = "Malformed authentication response";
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
        }
        out.errorMessage = msg.empty() ? ("Authentication failed (" + type + ")") : msg;
        return out;
    }

    out.errorMessage = !res.errorMessage.empty()
        ? res.errorMessage
        : ("Authentication failed (HTTP " + std::to_string(res.statusCode) + ")");
    return out;
}

GuacConnectionsResult guacFetchConnections(WinHttpClient& http, const GuacAuthSession& session)
{
    GuacConnectionsResult out;
    for (const std::string& ds : session.availableDataSources) {
        const std::string url = session.baseUrl + "api/session/data/" + urlEncode(ds)
            + "/connectionGroups/ROOT/tree";
        const HttpResponse res = http.request("GET", url, "", "", session.authToken, 8000);
        if (res.statusCode == 200) {
            if (auto json = parseJson(res.body); json && json->isObject()) {
                collectGroupConnections(*json, ds, "", out.items);
            }
        } else if (res.statusCode == 401 || res.statusCode == 403) {
            out.sessionExpired = true;
            out.errorMessage = "Session expired — please sign in again";
            return out;
        }
    }
    out.ok = true;
    return out;
}

} // namespace omg
