#pragma once

#include "core/GuacInstruction.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QString>
#include <QStringList>
#include <QStringView>

#include <cstdint>
#include <functional>

namespace duoguac {

/**
 * High-throughput incremental streaming parser for the Guacamole instruction protocol.
 *
 * Supports both UTF-16 (`receive(QStringView)`) and byte-oriented UTF-8
 * (`receiveUtf8(QByteArrayView)`) streams with arbitrary chunk boundaries,
 * including splits inside element lengths, multi-byte UTF-8 sequences,
 * UTF-16 surrogate pairs, and terminators.
 *
 * Strictly enforces length digit limits (<= 10 digits) and element codepoint
 * limits (<= 16,777,216), halting on any framing error until `reset()`.
 */
class GuacParser {
public:
    enum class ErrorCode {
        None,
        EmptyLength,
        NonNumericLength,
        OverflowLength,
        InvalidTerminator,
    };

    static constexpr int kMaxLengthDigits = 10;
    static constexpr qsizetype kMaxElementCodePoints = 16777216;

    std::function<void(GuacInstruction)> onInstruction;
    std::function<void(const QString&)> onError;

    void receive(QStringView chunk);
    void receiveUtf8(QByteArrayView chunk);
    void reset();

    [[nodiscard]] bool hasError() const noexcept { return hasError_; }
    [[nodiscard]] ErrorCode errorCode() const noexcept { return errorCode_; }
    [[nodiscard]] static QString errorCodeName(ErrorCode code);

private:
    enum class State {
        ReadingLength,
        ReadingElement,
        ExpectingTerminator,
    };

    void fail(ErrorCode code, const QString& message);
    void emitCurrentElement(char16_t terminator, uint64_t gen);
    void flushPendingUtf8Sequence();

    State state_ = State::ReadingLength;
    uint64_t parsedLength_ = 0;
    int lengthDigits_ = 0;
    QString elementBuf_;
    QString currentOpcode_;
    QStringList currentArgs_;
    bool hasOpcode_ = false;
    qsizetype remainingCodepoints_ = 0;
    char16_t pendingHighSurrogate_ = 0;

    // Incremental UTF-8 multi-byte codepoint reassembly buffer (max 4 bytes)
    uint8_t utf8Pending_[4] = {0, 0, 0, 0};
    uint8_t utf8PendingLen_ = 0;
    uint8_t utf8ExpectedLen_ = 0;

    bool hasError_ = false;
    ErrorCode errorCode_ = ErrorCode::None;
    uint64_t resetGeneration_ = 0;
};

} // namespace duoguac
