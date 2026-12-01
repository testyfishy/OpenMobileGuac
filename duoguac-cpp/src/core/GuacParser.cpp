#include "core/GuacParser.h"

#include <algorithm>

namespace duoguac {

namespace {

constexpr qsizetype kMaxElementReserve = 1024 * 1024;

inline uint8_t utf8SequenceLength(uint8_t lead) noexcept
{
    if (lead < 0x80u) {
        return 1;
    }
    if ((lead & 0xE0u) == 0xC0u) {
        return 2;
    }
    if ((lead & 0xF0u) == 0xE0u) {
        return 3;
    }
    if ((lead & 0xF8u) == 0xF0u) {
        return 4;
    }
    return 1;
}

inline void appendCodePointUtf16(QString& out, uint32_t cp)
{
    if (cp <= 0xFFFFu) {
        out.append(QChar(static_cast<char16_t>(cp)));
    } else if (cp <= 0x10FFFFu) {
        const uint32_t v = cp - 0x10000u;
        out.append(QChar(static_cast<char16_t>(0xD800u + (v >> 10))));
        out.append(QChar(static_cast<char16_t>(0xDC00u + (v & 0x3FFu))));
    } else {
        out.append(QChar(0xFFFD));
    }
}

inline uint32_t decodeUtf8CodePoint(const uint8_t* bytes, uint8_t len) noexcept
{
    switch (len) {
    case 1:
        return bytes[0];
    case 2:
        return ((static_cast<uint32_t>(bytes[0] & 0x1Fu)) << 6)
            | static_cast<uint32_t>(bytes[1] & 0x3Fu);
    case 3:
        return ((static_cast<uint32_t>(bytes[0] & 0x0Fu)) << 12)
            | ((static_cast<uint32_t>(bytes[1] & 0x3Fu)) << 6)
            | static_cast<uint32_t>(bytes[2] & 0x3Fu);
    case 4:
        return ((static_cast<uint32_t>(bytes[0] & 0x07u)) << 18)
            | ((static_cast<uint32_t>(bytes[1] & 0x3Fu)) << 12)
            | ((static_cast<uint32_t>(bytes[2] & 0x3Fu)) << 6)
            | static_cast<uint32_t>(bytes[3] & 0x3Fu);
    default:
        return 0xFFFDu;
    }
}

} // namespace

QString GuacParser::errorCodeName(ErrorCode code)
{
    switch (code) {
    case ErrorCode::None:
        return QStringLiteral("NONE");
    case ErrorCode::EmptyLength:
        return QStringLiteral("EMPTY_LENGTH");
    case ErrorCode::NonNumericLength:
        return QStringLiteral("NON_NUMERIC_LENGTH");
    case ErrorCode::OverflowLength:
        return QStringLiteral("OVERFLOW_LENGTH");
    case ErrorCode::InvalidTerminator:
        return QStringLiteral("INVALID_TERMINATOR");
    }
    return QStringLiteral("NONE");
}

void GuacParser::reset()
{
    ++resetGeneration_;
    state_ = State::ReadingLength;
    parsedLength_ = 0;
    lengthDigits_ = 0;
    elementBuf_.clear();
    currentOpcode_.clear();
    currentArgs_.clear();
    hasOpcode_ = false;
    remainingCodepoints_ = 0;
    pendingHighSurrogate_ = 0;
    utf8PendingLen_ = 0;
    utf8ExpectedLen_ = 0;
    hasError_ = false;
    errorCode_ = ErrorCode::None;
}

void GuacParser::fail(ErrorCode code, const QString& message)
{
    hasError_ = true;
    errorCode_ = code;
    const auto cb = onError;
    if (cb) {
        cb(message);
    }
}

void GuacParser::emitCurrentElement(char16_t terminator, uint64_t gen)
{
    if (!hasOpcode_) {
        currentOpcode_ = std::move(elementBuf_);
        hasOpcode_ = true;
    } else {
        currentArgs_.append(std::move(elementBuf_));
    }
    elementBuf_.clear();
    state_ = State::ReadingLength;

    if (terminator == u';') {
        GuacInstruction instr;
        instr.opcode = std::move(currentOpcode_);
        instr.args = std::move(currentArgs_);
        currentOpcode_.clear();
        currentArgs_.clear();
        hasOpcode_ = false;

        const auto cb = onInstruction;
        if (cb) {
            cb(std::move(instr));
            if (resetGeneration_ != gen) {
                return;
            }
        }
    }
}

void GuacParser::receive(QStringView chunk)
{
    if (hasError_ || chunk.isEmpty()) {
        return;
    }

    const uint64_t gen = resetGeneration_;
    qsizetype pos = 0;
    const qsizetype size = chunk.size();
    const QChar* data = chunk.data();

    while (pos < size && !hasError_ && resetGeneration_ == gen) {
        switch (state_) {
        case State::ReadingLength: {
            const char16_t u = data[pos++].unicode();
            if (u == u'.') {
                if (lengthDigits_ == 0) {
                    fail(ErrorCode::EmptyLength, QStringLiteral("Missing element length before '.'"));
                    return;
                }
                if (parsedLength_ > static_cast<uint64_t>(kMaxElementCodePoints)) {
                    fail(ErrorCode::OverflowLength, QStringLiteral("Element length exceeds maximum codepoint limit"));
                    return;
                }
                remainingCodepoints_ = static_cast<qsizetype>(parsedLength_);
                parsedLength_ = 0;
                lengthDigits_ = 0;
                elementBuf_.clear();
                pendingHighSurrogate_ = 0;
                if (remainingCodepoints_ == 0) {
                    state_ = State::ExpectingTerminator;
                } else {
                    elementBuf_.reserve(std::min(remainingCodepoints_, kMaxElementReserve));
                    state_ = State::ReadingElement;
                }
            } else if (u >= u'0' && u <= u'9') {
                if (lengthDigits_ >= kMaxLengthDigits) {
                    fail(ErrorCode::OverflowLength, QStringLiteral("Element length exceeds maximum digit count"));
                    return;
                }
                parsedLength_ = parsedLength_ * 10u + static_cast<uint64_t>(u - u'0');
                ++lengthDigits_;
            } else {
                fail(ErrorCode::NonNumericLength, QStringLiteral("Non-numeric character in element length"));
                return;
            }
            break;
        }

        case State::ReadingElement: {
            if (pendingHighSurrogate_ != 0) {
                const char16_t u = data[pos].unicode();
                if (u >= 0xDC00u && u <= 0xDFFFu) {
                    elementBuf_.append(QChar(pendingHighSurrogate_));
                    elementBuf_.append(QChar(u));
                    pendingHighSurrogate_ = 0;
                    --remainingCodepoints_;
                    ++pos;
                } else {
                    elementBuf_.append(QChar(pendingHighSurrogate_));
                    pendingHighSurrogate_ = 0;
                    --remainingCodepoints_;
                }
                if (remainingCodepoints_ == 0) {
                    state_ = State::ExpectingTerminator;
                }
                break;
            }

            const qsizetype maxTake = std::min(size - pos, remainingCodepoints_);
            qsizetype run = 0;
            while (run < maxTake) {
                const char16_t u = data[pos + run].unicode();
                if (u >= 0xD800u && u <= 0xDBFFu) {
                    break;
                }
                ++run;
            }

            if (run > 0) {
                elementBuf_.append(data + pos, run);
                pos += run;
                remainingCodepoints_ -= run;
            }

            if (remainingCodepoints_ == 0) {
                state_ = State::ExpectingTerminator;
            } else if (pos < size) {
                pendingHighSurrogate_ = data[pos++].unicode();
            }
            break;
        }

        case State::ExpectingTerminator: {
            const char16_t term = data[pos++].unicode();
            if (term != u',' && term != u';') {
                fail(ErrorCode::InvalidTerminator, QStringLiteral("Invalid element terminator (expected ',' or ';')"));
                return;
            }
            emitCurrentElement(term, gen);
            break;
        }
        }
    }
}

void GuacParser::flushPendingUtf8Sequence()
{
    if (utf8PendingLen_ == 0) {
        return;
    }
    const uint32_t cp = decodeUtf8CodePoint(utf8Pending_, utf8PendingLen_);
    appendCodePointUtf16(elementBuf_, cp);
    utf8PendingLen_ = 0;
    utf8ExpectedLen_ = 0;
    --remainingCodepoints_;
    if (remainingCodepoints_ == 0) {
        state_ = State::ExpectingTerminator;
    }
}

void GuacParser::receiveUtf8(QByteArrayView chunk)
{
    if (hasError_ || chunk.isEmpty()) {
        return;
    }

    const uint64_t gen = resetGeneration_;
    const auto* bytes = reinterpret_cast<const uint8_t*>(chunk.data());
    const qsizetype size = chunk.size();
    qsizetype pos = 0;

    while (pos < size && !hasError_ && resetGeneration_ == gen) {
        switch (state_) {
        case State::ReadingLength: {
            const uint8_t b = bytes[pos++];
            if (b == static_cast<uint8_t>('.')) {
                if (lengthDigits_ == 0) {
                    fail(ErrorCode::EmptyLength, QStringLiteral("Missing element length before '.'"));
                    return;
                }
                if (parsedLength_ > static_cast<uint64_t>(kMaxElementCodePoints)) {
                    fail(ErrorCode::OverflowLength, QStringLiteral("Element length exceeds maximum codepoint limit"));
                    return;
                }
                remainingCodepoints_ = static_cast<qsizetype>(parsedLength_);
                parsedLength_ = 0;
                lengthDigits_ = 0;
                elementBuf_.clear();
                utf8PendingLen_ = 0;
                utf8ExpectedLen_ = 0;
                if (remainingCodepoints_ == 0) {
                    state_ = State::ExpectingTerminator;
                } else {
                    elementBuf_.reserve(std::min(remainingCodepoints_, kMaxElementReserve));
                    state_ = State::ReadingElement;
                }
            } else if (b >= static_cast<uint8_t>('0') && b <= static_cast<uint8_t>('9')) {
                if (lengthDigits_ >= kMaxLengthDigits) {
                    fail(ErrorCode::OverflowLength, QStringLiteral("Element length exceeds maximum digit count"));
                    return;
                }
                parsedLength_ = parsedLength_ * 10u + static_cast<uint64_t>(b - static_cast<uint8_t>('0'));
                ++lengthDigits_;
            } else {
                fail(ErrorCode::NonNumericLength, QStringLiteral("Non-numeric character in element length"));
                return;
            }
            break;
        }

        case State::ReadingElement: {
            if (utf8PendingLen_ > 0) {
                const uint8_t b = bytes[pos];
                if ((b & 0xC0u) == 0x80u) {
                    utf8Pending_[utf8PendingLen_++] = b;
                    ++pos;
                    if (utf8PendingLen_ == utf8ExpectedLen_) {
                        flushPendingUtf8Sequence();
                    }
                } else {
                    // Invalid continuation: emit replacement for truncated sequence and reprocess byte.
                    appendCodePointUtf16(elementBuf_, 0xFFFDu);
                    utf8PendingLen_ = 0;
                    utf8ExpectedLen_ = 0;
                    --remainingCodepoints_;
                    if (remainingCodepoints_ == 0) {
                        state_ = State::ExpectingTerminator;
                    }
                }
                break;
            }

            // Fast-path pure ASCII run (covers Base64 blobs, numbers, opcodes)
            const qsizetype maxTake = std::min(size - pos, remainingCodepoints_);
            qsizetype asciiRun = 0;
            while (asciiRun < maxTake && bytes[pos + asciiRun] < 0x80u) {
                ++asciiRun;
            }

            if (asciiRun > 0) {
                elementBuf_.append(QLatin1StringView(
                    reinterpret_cast<const char*>(bytes + pos),
                    asciiRun));
                pos += asciiRun;
                remainingCodepoints_ -= asciiRun;
                if (remainingCodepoints_ == 0) {
                    state_ = State::ExpectingTerminator;
                }
                break;
            }

            // Multi-byte UTF-8 sequence starting at bytes[pos]
            const uint8_t lead = bytes[pos++];
            const uint8_t seqLen = utf8SequenceLength(lead);
            if (seqLen == 1) {
                appendCodePointUtf16(elementBuf_, 0xFFFDu);
                --remainingCodepoints_;
                if (remainingCodepoints_ == 0) {
                    state_ = State::ExpectingTerminator;
                }
                break;
            }

            utf8Pending_[0] = lead;
            utf8PendingLen_ = 1;
            utf8ExpectedLen_ = seqLen;
            while (pos < size && utf8PendingLen_ < utf8ExpectedLen_) {
                const uint8_t next = bytes[pos];
                if ((next & 0xC0u) != 0x80u) {
                    break;
                }
                utf8Pending_[utf8PendingLen_++] = next;
                ++pos;
            }
            if (utf8PendingLen_ == utf8ExpectedLen_) {
                flushPendingUtf8Sequence();
            } else if (pos < size) {
                // Unexpected non-continuation before sequence finished
                appendCodePointUtf16(elementBuf_, 0xFFFDu);
                utf8PendingLen_ = 0;
                utf8ExpectedLen_ = 0;
                --remainingCodepoints_;
                if (remainingCodepoints_ == 0) {
                    state_ = State::ExpectingTerminator;
                }
            }
            break;
        }

        case State::ExpectingTerminator: {
            const uint8_t term = bytes[pos++];
            if (term != static_cast<uint8_t>(',') && term != static_cast<uint8_t>(';')) {
                fail(ErrorCode::InvalidTerminator, QStringLiteral("Invalid element terminator (expected ',' or ';')"));
                return;
            }
            emitCurrentElement(static_cast<char16_t>(term), gen);
            break;
        }
        }
    }
}

} // namespace duoguac
