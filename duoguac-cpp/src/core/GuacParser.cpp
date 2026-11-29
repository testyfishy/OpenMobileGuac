#include "core/GuacParser.h"

#include <algorithm>

namespace duoguac {

namespace {

constexpr qsizetype kMaxLengthDigits = 10;
constexpr qsizetype kMaxElementReserve = 1024 * 1024;

} // namespace

void GuacParser::reset()
{
    ++resetGeneration_;
    state_ = State::ReadingLength;
    lengthBuf_.clear();
    elementBuf_.clear();
    currentElements_.clear();
    remainingCodepoints_ = 0;
    pendingHighSurrogate_ = 0;
    hasError_ = false;
}

void GuacParser::fail(const QString& message)
{
    hasError_ = true;
    const auto cb = onError;
    if (cb) {
        cb(message);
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

    while (pos < size && !hasError_ && resetGeneration_ == gen) {
        switch (state_) {
        case State::ReadingLength: {
            const char16_t u = chunk[pos++].unicode();
            if (u == u'.') {
                if (lengthBuf_.isEmpty()) {
                    fail(QStringLiteral("Missing element length before '.'"));
                    return;
                }
                bool ok = false;
                const qint64 parsed = lengthBuf_.toLongLong(&ok);
                if (!ok || parsed < 0) {
                    fail(QStringLiteral("Invalid element length"));
                    return;
                }
                remainingCodepoints_ = static_cast<qsizetype>(parsed);
                lengthBuf_.clear();
                elementBuf_.clear();
                pendingHighSurrogate_ = 0;
                if (remainingCodepoints_ == 0) {
                    state_ = State::ExpectingTerminator;
                } else {
                    elementBuf_.reserve(std::min(remainingCodepoints_, kMaxElementReserve));
                    state_ = State::ReadingElement;
                }
            } else if (u >= u'0' && u <= u'9') {
                if (lengthBuf_.size() >= kMaxLengthDigits) {
                    fail(QStringLiteral("Element length exceeds maximum digit count"));
                    return;
                }
                lengthBuf_.append(QChar(u));
            } else {
                fail(QStringLiteral("Non-numeric character in element length"));
                return;
            }
            break;
        }

        case State::ReadingElement: {
            if (pendingHighSurrogate_ != 0) {
                const char16_t u = chunk[pos].unicode();
                if (u >= 0xDC00 && u <= 0xDFFF) {
                    elementBuf_.append(QChar(pendingHighSurrogate_));
                    elementBuf_.append(QChar(u));
                    pendingHighSurrogate_ = 0;
                    --remainingCodepoints_;
                    ++pos;
                } else {
                    // Lone high surrogate counts as 1 codepoint; reprocess `u`.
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
                const char16_t u = chunk[pos + run].unicode();
                if (u >= 0xD800 && u <= 0xDBFF) {
                    break;
                }
                ++run;
            }

            if (run > 0) {
                elementBuf_.append(chunk.sliced(pos, run));
                pos += run;
                remainingCodepoints_ -= run;
            }

            if (remainingCodepoints_ == 0) {
                state_ = State::ExpectingTerminator;
            } else if (pos < size) {
                // Next UTF-16 unit is guaranteed to be a high surrogate.
                pendingHighSurrogate_ = chunk[pos++].unicode();
            }
            break;
        }

        case State::ExpectingTerminator: {
            const char16_t term = chunk[pos++].unicode();
            if (term != u',' && term != u';') {
                fail(QStringLiteral("Invalid element terminator (expected ',' or ';')"));
                return;
            }

            currentElements_.append(std::move(elementBuf_));
            elementBuf_.clear();
            state_ = State::ReadingLength;

            if (term == u';') {
                GuacInstruction instr;
                instr.opcode = currentElements_.takeFirst();
                instr.args = std::move(currentElements_);
                currentElements_.clear();

                const auto cb = onInstruction;
                if (cb) {
                    cb(std::move(instr));
                    if (resetGeneration_ != gen) {
                        return;
                    }
                }
            }
            break;
        }
        }
    }
}

} // namespace duoguac
