#include "core/DiagnosticLog.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>

namespace omg {

namespace {

constexpr size_t kMaxSingleMessageChars = 4096;

bool isAsciiAlpha(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool isAsciiDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

bool isAsciiAlnum(char c) noexcept
{
    return isAsciiAlpha(c) || isAsciiDigit(c);
}

bool isHexChar(char c) noexcept
{
    return isAsciiDigit(c) || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

char toLowerChar(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool startsWithCaseInsensitive(std::string_view s, size_t pos, std::string_view prefix) noexcept
{
    if (pos + prefix.size() > s.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (toLowerChar(s[pos + i]) != toLowerChar(prefix[i])) return false;
    }
    return true;
}

bool isIdentChar(char c) noexcept
{
    return isAsciiAlnum(c) || c == '_' || c == '-';
}

bool isKvValueStop(char c) noexcept
{
    return c == '&' || c == ' ' || c == '\t' || c == '\r' || c == '\n'
        || c == '"' || c == '\'' || c == ',' || c == ';' || c == '}'
        || c == ')' || c == ']' || c == '<' || c == '>';
}

bool isBase64Char(char c) noexcept
{
    return isAsciiAlnum(c) || c == '+' || c == '/' || c == '=' || c == '_' || c == '-';
}

bool isHostStopChar(char c) noexcept
{
    return c == '/' || c == '?' || c == '#' || c == ':' || c == ' ' || c == '\t'
        || c == '\r' || c == '\n' || c == '"' || c == '\'' || c == ')' || c == ']'
        || c == ',' || c == ';' || c == '>' || c == '&';
}

bool isNonHostExtension(std::string_view tldLower) noexcept
{
    static constexpr std::array<std::string_view, 34> kExts = {
        "cpp", "hpp", "cxx", "hxx", "exe", "dll", "json", "png", "jpg", "jpeg",
        "webp", "txt", "log", "tmp", "key", "md", "mm", "rc", "in", "lib",
        "pdb", "ico", "icns", "plist", "ts", "tsx", "js", "css", "html", "xml",
        "yaml", "yml", "toml", "ini",
    };
    for (std::string_view ext : kExts) {
        if (tldLower == ext) return true;
    }
    return false;
}

const char* levelLabel(LogLevel level) noexcept
{
    switch (level) {
        case LogLevel::Info: return "INFO";
        case LogLevel::Warn: return "WARN";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO";
}

std::string formatTimestampUtc(int64_t timestampMs)
{
    const time_t secs = static_cast<time_t>(timestampMs / 1000);
    int ms = static_cast<int>(timestampMs % 1000);
    if (ms < 0) ms += 1000;

    std::tm tmUtc{};
#ifdef _WIN32
    gmtime_s(&tmUtc, &secs);
#else
    gmtime_r(&secs, &tmUtc);
#endif
    char buf[32]{};
    std::snprintf(
        buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
        tmUtc.tm_year + 1900, tmUtc.tm_mon + 1, tmUtc.tm_mday,
        tmUtc.tm_hour, tmUtc.tm_min, tmUtc.tm_sec, ms);
    return std::string(buf);
}

std::string redactPemBlocks(std::string_view input)
{
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (startsWithCaseInsensitive(input, i, "-----BEGIN ")) {
            const size_t endMarker = input.find("-----END ", i + 11);
            if (endMarker != std::string_view::npos) {
                const size_t endDashes = input.find("-----", endMarker + 9);
                out.append("[REDACTED]");
                if (endDashes != std::string_view::npos) {
                    i = endDashes + 5;
                } else {
                    i = input.size();
                }
                continue;
            }
            out.append("[REDACTED]");
            break;
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string redactHeadersAndKv(std::string_view input)
{
    static constexpr std::array<std::string_view, 2> kHeaders = {
        "Guacamole-Token:",
        "Authorization:",
    };
    static constexpr std::array<std::string_view, 12> kSecretKeys = {
        "token", "authtoken", "access_token", "refresh_token",
        "password", "passwd", "passphrase", "secret",
        "private-key", "private_key", "apikey", "api_key",
    };

    std::string out;
    out.reserve(input.size());

    size_t i = 0;
    while (i < input.size()) {
        // 1. Header redaction: Guacamole-Token: / Authorization:
        bool matchedHeader = false;
        if (i == 0 || !isIdentChar(input[i - 1])) {
            for (std::string_view hdr : kHeaders) {
                if (!startsWithCaseInsensitive(input, i, hdr)) continue;
                out.append(input.substr(i, hdr.size()));
                i += hdr.size();
                while (i < input.size() && (input[i] == ' ' || input[i] == '\t')) {
                    out.push_back(input[i]);
                    ++i;
                }
                if (hdr[0] == 'A' || hdr[0] == 'a') {
                    // Authorization: optional scheme (Bearer/Basic/Digest/Token/Negotiate) + credentials
                    static constexpr std::array<std::string_view, 5> kSchemes = {
                        "Bearer ", "Basic ", "Digest ", "Token ", "Negotiate ",
                    };
                    for (std::string_view sch : kSchemes) {
                        if (startsWithCaseInsensitive(input, i, sch)) {
                            i += sch.size();
                            while (i < input.size() && (input[i] == ' ' || input[i] == '\t')) ++i;
                            break;
                        }
                    }
                }
                const size_t valStart = i;
                while (i < input.size()
                       && input[i] != '\r' && input[i] != '\n'
                       && input[i] != ';' && input[i] != ','
                       && input[i] != ' ' && input[i] != '\t'
                       && input[i] != '"' && input[i] != '\'') {
                    ++i;
                }
                if (i > valStart) {
                    out.append("[REDACTED]");
                }
                matchedHeader = true;
                break;
            }
        }
        if (matchedHeader) continue;

        // 2. JSON string pair: "<secretKey>" or "<prefix>-<secretKey>" : "<value>"
        if (input[i] == '"') {
            const size_t closeQuote = input.find('"', i + 1);
            if (closeQuote != std::string_view::npos && closeQuote > i + 1 && closeQuote - i <= 64) {
                const std::string_view quotedKey = input.substr(i + 1, closeQuote - i - 1);
                bool isSecretJsonKey = false;
                for (std::string_view key : kSecretKeys) {
                    if (quotedKey.size() == key.size()
                        && startsWithCaseInsensitive(quotedKey, 0, key)) {
                        isSecretJsonKey = true;
                        break;
                    }
                    if (quotedKey.size() > key.size()
                        && startsWithCaseInsensitive(quotedKey, quotedKey.size() - key.size(), key)) {
                        const char prev = quotedKey[quotedKey.size() - key.size() - 1];
                        if (prev == '_' || prev == '-') {
                            isSecretJsonKey = true;
                            break;
                        }
                    }
                }
                if (isSecretJsonKey) {
                    size_t j = closeQuote + 1;
                    while (j < input.size() && (input[j] == ' ' || input[j] == '\t')) ++j;
                    if (j < input.size() && input[j] == ':') {
                        ++j;
                        while (j < input.size() && (input[j] == ' ' || input[j] == '\t')) ++j;
                        if (j < input.size() && input[j] == '"') {
                            out.append(input.substr(i, j + 1 - i));
                            ++j;
                            const size_t valStart = j;
                            while (j < input.size()) {
                                if (input[j] == '\\' && j + 1 < input.size()) {
                                    j += 2;
                                    continue;
                                }
                                if (input[j] == '"') break;
                                ++j;
                            }
                            if (j > valStart) {
                                out.append("[REDACTED]");
                            }
                            if (j < input.size() && input[j] == '"') {
                                out.push_back('"');
                                ++j;
                            }
                            i = j;
                            continue;
                        }
                    }
                }
            }
        }

        // 3. Key=value pair: token=..., password=..., sftp-passphrase=..., etc.
        if (i == 0 || !isAsciiAlnum(input[i - 1])) {
            bool matchedKv = false;
            for (std::string_view key : kSecretKeys) {
                const size_t eqPos = i + key.size();
                if (eqPos < input.size()
                    && startsWithCaseInsensitive(input, i, key)
                    && input[eqPos] == '=') {
                    out.append(input.substr(i, key.size() + 1));
                    i = eqPos + 1;
                    if (i < input.size() && (input[i] == '"' || input[i] == '\'')) {
                        const char q = input[i];
                        out.push_back(q);
                        ++i;
                        const size_t valStart = i;
                        while (i < input.size() && input[i] != q) {
                            if (input[i] == '\\' && i + 1 < input.size()) {
                                i += 2;
                                continue;
                            }
                            ++i;
                        }
                        if (i > valStart) out.append("[REDACTED]");
                        if (i < input.size() && input[i] == q) {
                            out.push_back(q);
                            ++i;
                        }
                    } else {
                        const size_t valStart = i;
                        while (i < input.size() && !isKvValueStop(input[i])) {
                            ++i;
                        }
                        if (i > valStart) out.append("[REDACTED]");
                    }
                    matchedKv = true;
                    break;
                }
            }
            if (matchedKv) continue;
        }

        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string redactLongPayloads(std::string_view input)
{
    std::string out;
    out.reserve(input.size());

    size_t i = 0;
    while (i < input.size()) {
        // Detect JWT tokens: eyJ<b64>.<b64>.<b64>
        if (i + 24 < input.size()
            && input[i] == 'e' && input[i + 1] == 'y' && input[i + 2] == 'J'
            && (i == 0 || !isAsciiAlnum(input[i - 1]))) {
            size_t j = i;
            int dots = 0;
            while (j < input.size() && (isAsciiAlnum(input[j]) || input[j] == '_' || input[j] == '-' || input[j] == '.')) {
                if (input[j] == '.') ++dots;
                ++j;
            }
            if (dots == 2 && (j - i) >= 32) {
                out.append("[REDACTED]");
                i = j;
                continue;
            }
        }

        if (isBase64Char(input[i])) {
            const size_t start = i;
            size_t end = i;
            while (end < input.size() && isBase64Char(input[end])) {
                ++end;
            }
            const std::string_view run = input.substr(start, end - start);
            bool shouldRedact = false;

            // Avoid matching URL paths starting with '/' or immediately following "://"
            const bool isUrlOrPath = (!run.empty() && run[0] == '/')
                || (start >= 3 && input.substr(start - 3, 3) == "://")
                || (run.find("//") != std::string_view::npos);

            if (!isUrlOrPath && run.size() >= 40) {
                bool hasUpper = false;
                bool hasLower = false;
                bool hasDigit = false;
                bool hasPlus = false;
                bool hasTrailingEq = false;
                bool allHex = true;
                size_t slashCount = 0;
                for (size_t k = 0; k < run.size(); ++k) {
                    const char c = run[k];
                    if (c >= 'A' && c <= 'Z') hasUpper = true;
                    else if (c >= 'a' && c <= 'z') hasLower = true;
                    else if (c >= '0' && c <= '9') hasDigit = true;
                    else if (c == '+') hasPlus = true;
                    else if (c == '/') ++slashCount;
                    if (!isHexChar(c)) allHex = false;
                }
                if (run.back() == '=') hasTrailingEq = true;

                const int classes = (hasUpper ? 1 : 0) + (hasLower ? 1 : 0) + (hasDigit ? 1 : 0);
                const bool lowSlashes = (slashCount * 6 <= run.size());

                if (allHex && run.size() >= 48) {
                    shouldRedact = true;
                } else if (lowSlashes && (hasTrailingEq || classes >= 3 || (hasPlus && hasUpper && hasLower))) {
                    shouldRedact = true;
                }
            }

            if (shouldRedact) {
                out.append("[REDACTED]");
            } else {
                out.append(run);
            }
            i = end;
            continue;
        }

        out.push_back(input[i]);
        ++i;
    }
    return out;
}

bool tryParseIpv4(std::string_view s, size_t start, size_t& endOut) noexcept
{
    if (start > 0 && (isAsciiAlnum(s[start - 1]) || s[start - 1] == '.')) return false;
    size_t p = start;
    for (int octet = 0; octet < 4; ++octet) {
        if (octet > 0) {
            if (p >= s.size() || s[p] != '.') return false;
            ++p;
        }
        if (p >= s.size() || !isAsciiDigit(s[p])) return false;
        int val = 0;
        int digits = 0;
        while (p < s.size() && isAsciiDigit(s[p]) && digits < 4) {
            val = val * 10 + (s[p] - '0');
            ++p;
            ++digits;
        }
        if (digits == 0 || digits > 3 || val > 255) return false;
    }
    if (p < s.size() && (isAsciiAlnum(s[p]) || s[p] == '.')) return false;
    endOut = p;
    return true;
}

bool tryParseDomain(std::string_view s, size_t start, size_t& endOut) noexcept
{
    if (start > 0 && (isAsciiAlnum(s[start - 1]) || s[start - 1] == '.' || s[start - 1] == '/' || s[start - 1] == '-')) {
        return false;
    }
    size_t p = start;
    int labels = 0;
    size_t lastLabelStart = start;
    size_t lastLabelLen = 0;
    bool hasAlphaInAnyLabel = false;

    while (p < s.size()) {
        const size_t labelStart = p;
        if (!isAsciiAlnum(s[p])) break;
        while (p < s.size() && (isAsciiAlnum(s[p]) || s[p] == '-')) {
            if (isAsciiAlpha(s[p])) hasAlphaInAnyLabel = true;
            ++p;
        }
        const size_t labelLen = p - labelStart;
        if (labelLen == 0 || labelLen > 63 || s[p - 1] == '-') return false;
        lastLabelStart = labelStart;
        lastLabelLen = labelLen;
        ++labels;
        if (p < s.size() && s[p] == '.') {
            if (p + 1 < s.size() && isAsciiAlnum(s[p + 1])) {
                ++p;
                continue;
            }
        }
        break;
    }

    if (labels < 2 || !hasAlphaInAnyLabel) return false;
    if (lastLabelLen < 2 || lastLabelLen > 24) return false;
    for (size_t k = 0; k < lastLabelLen; ++k) {
        if (!isAsciiAlpha(s[lastLabelStart + k])) return false;
    }
    if (p < s.size() && (isAsciiAlnum(s[p]) || s[p] == '_' || s[p] == '-')) return false;

    std::string tldLower;
    tldLower.reserve(lastLabelLen);
    for (size_t k = 0; k < lastLabelLen; ++k) {
        tldLower.push_back(toLowerChar(s[lastLabelStart + k]));
    }
    if (isNonHostExtension(tldLower)) return false;

    endOut = p;
    return true;
}

} // namespace

DiagnosticLog& DiagnosticLog::instance()
{
    static DiagnosticLog gInstance;
    return gInstance;
}

void DiagnosticLog::log(LogLevel level, std::string_view category, std::string_view message)
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const int64_t tsMs = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();

    std::string_view clamped = message;
    if (clamped.size() > kMaxSingleMessageChars) {
        clamped = clamped.substr(0, kMaxSingleMessageChars);
    }

    LogEntry entry;
    entry.timestampMs = tsMs;
    entry.level = level;
    entry.category = std::string(category);
    entry.message = redactSecrets(clamped);

    std::lock_guard<std::mutex> lock(mu_);
    if (entries_.size() >= kMaxEntries) {
        entries_.pop_front();
    }
    entries_.push_back(std::move(entry));
}

void DiagnosticLog::info(std::string_view cat, std::string_view msg)
{
    log(LogLevel::Info, cat, msg);
}

void DiagnosticLog::warn(std::string_view cat, std::string_view msg)
{
    log(LogLevel::Warn, cat, msg);
}

void DiagnosticLog::error(std::string_view cat, std::string_view msg)
{
    log(LogLevel::Error, cat, msg);
}

std::vector<LogEntry> DiagnosticLog::entries() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return std::vector<LogEntry>(entries_.begin(), entries_.end());
}

void DiagnosticLog::clear()
{
    std::lock_guard<std::mutex> lock(mu_);
    entries_.clear();
}

std::string DiagnosticLog::formatReport(bool hideHosts) const
{
    const std::vector<LogEntry> snapshot = entries();

    std::string out;
    out.reserve(256 + snapshot.size() * 96);
    out.append("OpenMobileGuac Desktop Diagnostics");
#ifdef OMG_DESKTOP_VERSION
    out.append(" v");
    out.append(OMG_DESKTOP_VERSION);
#endif
#ifdef _WIN32
    out.append(" (Windows)");
#elif defined(__APPLE__)
    out.append(" (macOS)");
#endif
    out.append("\nEntries: ");
    out.append(std::to_string(snapshot.size()));
    out.append(" | Hosts: ");
    out.append(hideHosts ? "redacted" : "visible");
    out.append("\n------------------------------------------------------------\n");

    for (const LogEntry& e : snapshot) {
        out.push_back('[');
        out.append(formatTimestampUtc(e.timestampMs));
        out.append("] [");
        out.append(levelLabel(e.level));
        out.append("] [");
        out.append(e.category);
        out.append("] ");
        out.append(hideHosts ? redactHostnames(e.message) : e.message);
        out.push_back('\n');
    }
    return out;
}

std::string DiagnosticLog::redactSecrets(std::string_view input)
{
    if (input.empty()) return {};
    std::string pass1 = redactPemBlocks(input);
    std::string pass2 = redactHeadersAndKv(pass1);
    return redactLongPayloads(pass2);
}

std::string DiagnosticLog::redactHostnames(std::string_view input)
{
    if (input.empty()) return {};

    static constexpr std::array<std::string_view, 7> kSchemes = {
        "https://", "http://", "wss://", "ws://", "vnc://", "rdp://", "ssh://",
    };

    std::string out;
    out.reserve(input.size() + 32);

    size_t i = 0;
    while (i < input.size()) {
        // Skip already-redacted placeholders
        if (startsWithCaseInsensitive(input, i, "[redacted-host]")) {
            out.append("[redacted-host]");
            i += 15;
            continue;
        }
        if (startsWithCaseInsensitive(input, i, "[REDACTED]")) {
            out.append("[REDACTED]");
            i += 10;
            continue;
        }

        // 1. URL scheme hostnames
        bool matchedScheme = false;
        for (std::string_view sch : kSchemes) {
            if (!startsWithCaseInsensitive(input, i, sch)) continue;
            out.append(input.substr(i, sch.size()));
            i += sch.size();
            // Optional userinfo@ before host
            const size_t afterScheme = i;
            if (i < input.size() && input[i] == '[') {
                // Bracketed IPv6 in URL
                const size_t closeBracket = input.find(']', i + 1);
                if (closeBracket != std::string_view::npos) {
                    out.append("[redacted-host]");
                    i = closeBracket + 1;
                    matchedScheme = true;
                    break;
                }
            }
            while (i < input.size() && !isHostStopChar(input[i])) {
                ++i;
            }
            if (i > afterScheme) {
                out.append("[redacted-host]");
            }
            matchedScheme = true;
            break;
        }
        if (matchedScheme) continue;

        // 2. Bracketed IPv6 address: [2001:db8::1]
        if (input[i] == '[') {
            const size_t closePos = input.find(']', i + 1);
            if (closePos != std::string_view::npos && closePos > i + 2) {
                int colons = 0;
                bool validIpv6 = true;
                for (size_t k = i + 1; k < closePos; ++k) {
                    const char c = input[k];
                    if (c == ':') ++colons;
                    else if (!isHexChar(c) && c != '.') {
                        validIpv6 = false;
                        break;
                    }
                }
                if (validIpv6 && colons >= 2) {
                    out.append("[redacted-host]");
                    i = closePos + 1;
                    continue;
                }
            }
        }

        // 3. Standalone IPv4 address
        if (isAsciiDigit(input[i])) {
            size_t ipv4End = 0;
            if (tryParseIpv4(input, i, ipv4End)) {
                out.append("[redacted-host]");
                i = ipv4End;
                continue;
            }
        }

        // 4. Standalone domain name (e.g. home.example.ts.net, guac.corp.local)
        if (isAsciiAlnum(input[i])) {
            size_t domEnd = 0;
            if (tryParseDomain(input, i, domEnd)) {
                out.append("[redacted-host]");
                i = domEnd;
                continue;
            }
        }

        out.push_back(input[i]);
        ++i;
    }

    return out;
}

} // namespace omg
