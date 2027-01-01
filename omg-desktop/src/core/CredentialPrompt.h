#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace omg {

struct CredentialFieldSpec {
    std::string name;
    std::string label;
    std::string hint;
    bool secret = false;
    bool multiline = false;
};

namespace detail {

inline std::string toLowerAsciiParam(std::string_view sv)
{
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(c);
        }
    }
    return out;
}

inline bool isAsciiWordChar(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

} // namespace detail

inline bool isSecretParamName(std::string_view name)
{
    const std::string lower = detail::toLowerAsciiParam(name);
    if (lower == "username" || lower == "domain" || lower == "sftp-username"
        || lower == "gateway-username" || lower == "gateway-domain") {
        return false;
    }
    if (lower == "password" || lower == "passphrase" || lower == "private-key"
        || lower == "sftp-password" || lower == "sftp-passphrase"
        || lower == "gateway-password") {
        return true;
    }
    if (lower.find("pass") != std::string::npos
        || lower.find("secret") != std::string::npos
        || lower.find("key") != std::string::npos
        || lower.find("token") != std::string::npos) {
        return true;
    }
    // Match `pin\b` case-insensitively (e.g. "pin", "user-pin", "pin-code", not "mapping")
    size_t pos = 0;
    while ((pos = lower.find("pin", pos)) != std::string::npos) {
        const size_t after = pos + 3;
        if (after == lower.size() || !detail::isAsciiWordChar(lower[after])) {
            return true;
        }
        pos += 3;
    }
    return false;
}

inline std::string humanizeParamName(std::string_view name)
{
    std::string spaced;
    spaced.reserve(name.size() + 4);
    bool prevSpace = true;
    char prevChar = '\0';
    for (char c : name) {
        if (c == '-' || c == '_' || c == ' ' || c == '\t') {
            if (!prevSpace) {
                spaced.push_back(' ');
                prevSpace = true;
            }
            prevChar = c;
            continue;
        }
        if (!prevSpace && prevChar >= 'a' && prevChar <= 'z' && c >= 'A' && c <= 'Z') {
            spaced.push_back(' ');
        }
        if (c >= 'A' && c <= 'Z') {
            spaced.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            spaced.push_back(c);
        }
        prevSpace = false;
        prevChar = c;
    }
    while (!spaced.empty() && spaced.back() == ' ') {
        spaced.pop_back();
    }
    if (spaced.empty()) {
        return "Value";
    }
    if (spaced[0] >= 'a' && spaced[0] <= 'z') {
        spaced[0] = static_cast<char>(spaced[0] - 'a' + 'A');
    }
    return spaced;
}

inline std::vector<CredentialFieldSpec> describeRequiredParams(const std::vector<std::string>& paramNames)
{
    struct RankedName {
        std::string name;
        int rank = 5;
        size_t originalIndex = 0;
    };

    auto paramRank = [](const std::string& lower) -> int {
        if (lower == "username") return 0;
        if (lower == "domain") return 1;
        if (lower == "password") return 2;
        if (lower == "passphrase") return 3;
        if (lower == "private-key") return 4;
        return 5;
    };

    std::vector<RankedName> unique;
    std::unordered_set<std::string> seen;
    unique.reserve(paramNames.size());
    for (size_t i = 0; i < paramNames.size(); ++i) {
        const std::string& n = paramNames[i];
        if (n.empty() || !seen.insert(n).second) {
            continue;
        }
        const std::string lower = detail::toLowerAsciiParam(n);
        unique.push_back(RankedName{n, paramRank(lower), i});
    }

    std::sort(unique.begin(), unique.end(), [](const RankedName& a, const RankedName& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        return a.originalIndex < b.originalIndex;
    });

    std::vector<CredentialFieldSpec> specs;
    specs.reserve(unique.size());
    for (const RankedName& item : unique) {
        const std::string lower = detail::toLowerAsciiParam(item.name);
        CredentialFieldSpec spec;
        spec.name = item.name;
        if (lower == "username") {
            spec.label = "Username";
            spec.secret = false;
        } else if (lower == "domain") {
            spec.label = "Domain";
            spec.hint = "Leave empty if not on a domain";
            spec.secret = false;
        } else if (lower == "password") {
            spec.label = "Password";
            spec.secret = true;
        } else if (lower == "passphrase") {
            spec.label = "Key passphrase";
            spec.hint = "Passphrase of the private key";
            spec.secret = true;
        } else if (lower == "private-key") {
            spec.label = "Private key";
            spec.hint = "PEM text of the private key";
            spec.secret = true;
            spec.multiline = true;
        } else if (lower == "sftp-username") {
            spec.label = "SFTP username";
            spec.secret = false;
        } else if (lower == "sftp-password") {
            spec.label = "SFTP password";
            spec.secret = true;
        } else if (lower == "sftp-passphrase") {
            spec.label = "SFTP key passphrase";
            spec.secret = true;
        } else if (lower == "gateway-username") {
            spec.label = "Gateway username";
            spec.secret = false;
        } else if (lower == "gateway-password") {
            spec.label = "Gateway password";
            spec.secret = true;
        } else if (lower == "gateway-domain") {
            spec.label = "Gateway domain";
            spec.secret = false;
        } else {
            spec.label = humanizeParamName(item.name);
            spec.secret = isSecretParamName(item.name);
            spec.multiline = false;
        }
        specs.push_back(std::move(spec));
    }
    return specs;
}

class RequiredAnswerGuard {
public:
    void reset() noexcept
    {
        autoAnswered_.clear();
        manualPrompted_ = false;
    }

    bool canAutoAnswer(const std::vector<std::string>& params)
    {
        if (manualPrompted_ || params.empty()) {
            return false;
        }
        bool hasNonEmpty = false;
        for (const std::string& p : params) {
            if (p.empty()) continue;
            hasNonEmpty = true;
            if (autoAnswered_.find(p) != autoAnswered_.end()) {
                return false;
            }
        }
        if (!hasNonEmpty) {
            return false;
        }
        for (const std::string& p : params) {
            if (!p.empty()) {
                autoAnswered_.insert(p);
            }
        }
        return true;
    }

    void markManualPrompt() noexcept
    {
        manualPrompted_ = true;
    }

private:
    std::unordered_set<std::string> autoAnswered_;
    bool manualPrompted_ = false;
};

} // namespace omg
