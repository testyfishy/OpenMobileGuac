#include "net/GuacParser.h"

#include "core/Utf8.h"

#include <algorithm>
#include <cstdio>

namespace omg {

namespace {

uint8_t utf8LeadBytes(uint8_t b) noexcept
{
    if (b < 0x80u) return 1;
    if ((b & 0xE0u) == 0xC0u) return 2;
    if ((b & 0xF0u) == 0xE0u) return 3;
    if ((b & 0xF8u) == 0xF0u) return 4;
    return 1;
}

void appendElement(std::string& out, std::string_view elem)
{
    char lenBuf[32];
    std::snprintf(lenBuf, sizeof(lenBuf), "%zu.", utf8CodePointLength(elem));
    out += lenBuf;
    out.append(elem.data(), elem.size());
}

} // namespace

std::string serializeGuacInstruction(std::string_view opcode, const std::vector<std::string>& args)
{
    std::string out;
    out.reserve(opcode.size() + args.size() * 16 + 16);
    appendElement(out, opcode);
    for (const std::string& arg : args) {
        out.push_back(',');
        appendElement(out, arg);
    }
    out.push_back(';');
    return out;
}

void GuacParser::reset()
{
    ++generation_;
    state_ = State::ReadingLength;
    parsedLength_ = 0;
    lengthDigits_ = 0;
    remainingCodePoints_ = 0;
    instructionBytes_ = 0;
    utf8Expected_ = 0;
    utf8Seen_ = 0;
    elementBuf_.clear();
    opcode_.clear();
    args_.clear();
    hasOpcode_ = false;
    hasError_ = false;
    stopped_ = false;
}

void GuacParser::fail(const std::string& msg)
{
    hasError_ = true;
    if (onError) {
        onError(msg);
    }
}

void GuacParser::emitElement(char terminator)
{
    if (!hasOpcode_) {
        opcode_ = std::move(elementBuf_);
        hasOpcode_ = true;
    } else {
        if (args_.size() >= 4096) {
            fail("Guacamole instruction exceeds maximum argument count");
            return;
        }
        args_.push_back(std::move(elementBuf_));
    }
    elementBuf_.clear();
    state_ = State::ReadingLength;
    parsedLength_ = 0;
    lengthDigits_ = 0;

    if (terminator == ';') {
        GuacInstruction instr;
        instr.opcode = std::move(opcode_);
        instr.args = std::move(args_);
        opcode_.clear();
        args_.clear();
        hasOpcode_ = false;
        instructionBytes_ = 0;
        if (onInstruction) {
            onInstruction(std::move(instr));
        }
    }
}

void GuacParser::receive(std::string_view utf8Chunk)
{
    if (hasError_ || stopped_ || utf8Chunk.empty()) return;
    const uint64_t gen = generation_;

    size_t pos = 0;
    const size_t n = utf8Chunk.size();
    while (pos < n && !hasError_ && !stopped_ && generation_ == gen) {
        const unsigned char b = static_cast<unsigned char>(utf8Chunk[pos]);

        switch (state_) {
        case State::ReadingLength:
            ++pos;
            if (b >= '0' && b <= '9') {
                if (lengthDigits_ >= kMaxLengthDigits) {
                    fail("Guacamole element length exceeds 10 digits");
                    return;
                }
                parsedLength_ = parsedLength_ * 10u + static_cast<uint64_t>(b - '0');
                ++lengthDigits_;
                if (parsedLength_ > kMaxElementCodePoints) {
                    fail("Guacamole element length exceeds maximum allowed size");
                    return;
                }
            } else if (b == '.') {
                if (lengthDigits_ == 0) {
                    fail("Missing Guacamole element length before '.'");
                    return;
                }
                remainingCodePoints_ = static_cast<size_t>(parsedLength_);
                if (remainingCodePoints_ > kMaxTotalInstructionBytes
                    || instructionBytes_ > kMaxTotalInstructionBytes - remainingCodePoints_) {
                    fail("Guacamole instruction exceeds 32 MiB maximum size");
                    return;
                }
                elementBuf_.clear();
                if (remainingCodePoints_ == 0) {
                    state_ = State::ReadingTerminator;
                } else {
                    if (remainingCodePoints_ <= 65536) {
                        elementBuf_.reserve(remainingCodePoints_);
                    }
                    state_ = State::ReadingElement;
                }
            } else {
                fail("Invalid non-numeric character in Guacamole element length");
                return;
            }
            break;

        case State::ReadingElement:
            // Fast path for pure ASCII runs (overwhelmingly common for base64 blobs & opcodes)
            if (utf8Expected_ == 0 && b < 0x80u) {
                const size_t start = pos;
                const size_t avail = std::min(remainingCodePoints_, n - pos);
                size_t taken = 0;
                while (taken < avail && static_cast<unsigned char>(utf8Chunk[pos + taken]) < 0x80u) {
                    ++taken;
                }
                if (taken > kMaxTotalInstructionBytes - instructionBytes_) {
                    fail("Guacamole instruction exceeds 32 MiB maximum size");
                    return;
                }
                elementBuf_.append(utf8Chunk.data() + start, taken);
                instructionBytes_ += taken;
                pos += taken;
                remainingCodePoints_ -= taken;
                if (remainingCodePoints_ == 0) {
                    state_ = State::ReadingTerminator;
                }
                break;
            }

            if (instructionBytes_ >= kMaxTotalInstructionBytes) {
                fail("Guacamole instruction exceeds 32 MiB maximum size");
                return;
            }
            ++pos;
            elementBuf_.push_back(static_cast<char>(b));
            ++instructionBytes_;
            if (utf8Expected_ == 0) {
                utf8Expected_ = utf8LeadBytes(b);
                utf8Seen_ = 1;
            } else {
                ++utf8Seen_;
            }
            if (utf8Seen_ >= utf8Expected_) {
                utf8Expected_ = 0;
                utf8Seen_ = 0;
                --remainingCodePoints_;
                if (remainingCodePoints_ == 0) {
                    state_ = State::ReadingTerminator;
                }
            }
            break;

        case State::ReadingTerminator:
            ++pos;
            if (b == ',' || b == ';') {
                emitElement(static_cast<char>(b));
            } else {
                fail("Invalid Guacamole instruction terminator (expected ',' or ';')");
                return;
            }
            break;
        }
    }
}

} // namespace omg
