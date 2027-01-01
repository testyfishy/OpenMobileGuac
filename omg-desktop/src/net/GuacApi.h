#pragma once

#include "net/WinHttpClient.h"

#include <string>
#include <string_view>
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
    std::string protocol; // "vnc", "rdp", "ssh", "telnet", etc.
    std::string dataSource;
    std::string groupPath;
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

// Normalizes user-entered Guacamole server addresses (adds https://, trailing slash, etc.)
std::string normalizeGuacBaseUrl(std::string_view input);

// Returns ordered probe URL candidates (tries /guacamole/ and root, plus http fallback if no scheme was given).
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
    bool speedMode);

// Resolves a working Guacamole server base URL by probing /api/languages.
std::string resolveGuacServerUrl(WinHttpClient& http, std::string_view userInput, std::string& outError);

// Authenticates against POST /api/tokens (supports username/password and extra MFA/TOTP fields).
GuacLoginResult guacLogin(
    WinHttpClient& http,
    std::string_view baseUrl,
    const std::vector<std::pair<std::string, std::string>>& formFields);

// Fetches flattened connections from all available data sources.
GuacConnectionsResult guacFetchConnections(WinHttpClient& http, const GuacAuthSession& session);

} // namespace omg
