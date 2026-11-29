#pragma once

#include "core/GuacInstruction.h"

#include <QString>
#include <QStringList>
#include <QStringView>

#include <cstdint>
#include <functional>

namespace duoguac {

/**
 * Incremental streaming parser for the Guacamole instruction protocol.
 *
 * Accepts arbitrary UTF-16 chunks, including splits inside element lengths,
 * payloads, UTF-16 surrogate pairs, or terminators.
 */
class GuacParser {
public:
    std::function<void(GuacInstruction)> onInstruction;
    std::function<void(const QString&)> onError;

    void receive(QStringView chunk);
    void reset();

    [[nodiscard]] bool hasError() const noexcept { return hasError_; }

private:
    enum class State {
        ReadingLength,
        ReadingElement,
        ExpectingTerminator,
    };

    void fail(const QString& message);

    State state_ = State::ReadingLength;
    QString lengthBuf_;
    QString elementBuf_;
    QStringList currentElements_;
    qsizetype remainingCodepoints_ = 0;
    char16_t pendingHighSurrogate_ = 0;
    bool hasError_ = false;
    uint64_t resetGeneration_ = 0;
};

} // namespace duoguac
