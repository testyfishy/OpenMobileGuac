#pragma once

#include "net/HttpClient.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace omg {

struct GuacAuthSession {
    std::string baseUrl;
    std::string authToken;
    std::string username;
    std::string dataSource;
    std::vector<std::string> availableDataSources;
};

struct GuacConnectionItem {
    std::string id;
    std::string name;
    std::string protocol; // "vnc", "rdp", "ssh", "telnet", "group", etc.
    std::string dataSource;
    std::string groupPath;
    std::string targetType = "c"; // "c" connection, "g" balancing group
};

struct GuacMfaField {
    std::string name;
    std::string type;
};

struct GuacLoginResult {
    bool ok = false;
    bool needsMoreInput = false;
    std::vector<GuacMfaField> expectedFields;
    GuacAuthSession session;
    std::string errorMessage;
};

struct GuacConnectionsResult {
    bool ok = false;
    bool sessionExpired = false;
    std::vector<GuacConnectionItem> items;
    std::string errorMessage;
};

struct GuacResolveResult {
    std::string baseUrl;
    std::string errorMessage;
    bool httpFallbackAvailable = false;
    std::string httpCandidateUrl;
    bool tlsUntrusted = false;
};

// Normalizes user-entered Guacamole server addresses (adds https://, trailing slash, etc.)
std::string normalizeGuacBaseUrl(std::string_view input);

// Returns ordered probe URL candidates (tries /guacamole/ and root; NEVER silently downgrades schemeless hosts to http://).
std::vector<std::string> guacProbeCandidates(std::string_view input);

// Converts an http(s) Guacamole base URL to its ws(s) websocket-tunnel URL with query parameters.
std::string buildGuacWebSocketUrl(
    std::string_view baseUrl,
    std::string_view authToken,
    std::string_view connectionId,
    std::string_view dataSource,
    int width,
    int height,
    int dpi,
    bool speedMode,
    std::string_view targetType = "c",
    bool allowWebp = false);

// Resolves a working Guacamole server base URL by probing /api/languages without silent HTTPS->HTTP downgrade.
GuacResolveResult resolveGuacServerUrlSecure(
    HttpClient& http,
    std::string_view userInput,
    bool allowHttpFallback = false);

// Convenience wrapper calling resolveGuacServerUrlSecure(http, userInput, false).
std::string resolveGuacServerUrl(HttpClient& http, std::string_view userInput, std::string& outError);

// Authenticates against POST /api/tokens (supports username/password and extra MFA/TOTP fields).
GuacLoginResult guacLogin(
    HttpClient& http,
    std::string_view baseUrl,
    const std::vector<std::pair<std::string, std::string>>& formFields);

// Revokes the active Guacamole auth token via DELETE /api/tokens/<token> (best-effort, 1500 ms timeout).
bool guacLogout(HttpClient& http, const GuacAuthSession& session);

// Fetches flattened connections and balancing groups from all available data sources.
GuacConnectionsResult guacFetchConnections(HttpClient& http, const GuacAuthSession& session);

} // namespace omg
