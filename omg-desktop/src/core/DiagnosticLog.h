#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace omg {

enum class LogLevel { Info, Warn, Error };

struct LogEntry {
    int64_t timestampMs = 0;
    LogLevel level = LogLevel::Info;
    std::string category;
    std::string message;
};

class DiagnosticLog {
public:
    static DiagnosticLog& instance();

    void log(LogLevel level, std::string_view category, std::string_view message);
    void info(std::string_view cat, std::string_view msg);
    void warn(std::string_view cat, std::string_view msg);
    void error(std::string_view cat, std::string_view msg);

    std::vector<LogEntry> entries() const;
    void clear();
    std::string formatReport(bool hideHosts = true) const;

    static std::string redactSecrets(std::string_view input);
    static std::string redactHostnames(std::string_view input);

private:
    DiagnosticLog() = default;

    static constexpr size_t kMaxEntries = 500;
    mutable std::mutex mu_;
    std::deque<LogEntry> entries_;
};

inline DiagnosticLog& diagLog() { return DiagnosticLog::instance(); }

} // namespace omg
