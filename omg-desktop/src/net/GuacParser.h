#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace omg {

struct GuacInstruction {
    std::string opcode;
    std::vector<std::string> args;
};

// Serializes an Apache Guacamole wire instruction using UTF-8 Unicode codepoint lengths.
std::string serializeGuacInstruction(std::string_view opcode, const std::vector<std::string>& args = {});

// Streaming Apache Guacamole wire protocol parser (supports arbitrary chunk splits & UTF-8 codepoint lengths).
class GuacParser {
public:
    static constexpr size_t kMaxElementCodePoints = 16u * 1024u * 1024u;
    static constexpr size_t kMaxTotalInstructionBytes = 32u * 1024u * 1024u;
    static constexpr int kMaxLengthDigits = 10;

    std::function<void(GuacInstruction&&)> onInstruction;
    std::function<void(const std::string&)> onError;

    void reset();
    void stop() noexcept { stopped_ = true; }
    void receive(std::string_view utf8Chunk);
    bool hasError() const noexcept { return hasError_; }
    bool isStopped() const noexcept { return stopped_; }

private:
    enum class State {
        ReadingLength,
        ReadingElement,
        ReadingTerminator,
    };

    void fail(const std::string& msg);
    void emitElement(char terminator);

    State state_ = State::ReadingLength;
    uint64_t parsedLength_ = 0;
    int lengthDigits_ = 0;
    size_t remainingCodePoints_ = 0;
    size_t instructionBytes_ = 0;
    uint8_t utf8Expected_ = 0;
    uint8_t utf8Seen_ = 0;

    std::string elementBuf_;
    std::string opcode_;
    std::vector<std::string> args_;
    bool hasOpcode_ = false;
    bool hasError_ = false;
    bool stopped_ = false;
    uint64_t generation_ = 0;
};

} // namespace omg
