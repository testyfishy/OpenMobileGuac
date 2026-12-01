#include "session/PredictiveEcho.h"

#include <algorithm>

namespace duoguac {

namespace {

bool isSinglePrintableCodePoint(const QString& key)
{
    if (key.isEmpty()) {
        return false;
    }

    uint32_t cp = 0;
    if (key.size() == 1) {
        const char16_t u = key.at(0).unicode();
        if (u >= 0xD800 && u <= 0xDFFF) {
            return false;
        }
        cp = u;
    } else if (key.size() == 2) {
        const char16_t hi = key.at(0).unicode();
        const char16_t lo = key.at(1).unicode();
        if (hi < 0xD800 || hi > 0xDBFF || lo < 0xDC00 || lo > 0xDFFF) {
            return false;
        }
        cp = QChar::surrogateToUcs4(hi, lo);
    } else {
        return false;
    }

    return cp >= 0x20u && cp != 0x7Fu;
}

bool isSuppressingKeyName(const QString& key)
{
    return key == QLatin1String("Control")
        || key == QLatin1String("Alt")
        || key == QLatin1String("Meta")
        || key == QLatin1String("Escape")
        || key == QLatin1String("Tab")
        || key == QLatin1String("Enter");
}

} // namespace

PredictiveEcho::PredictiveEcho(Config config) noexcept
    : config_(config)
{
}

void PredictiveEcho::setRtt(double rttMs) noexcept
{
    rttMs_ = std::max(0.0, rttMs);
}

void PredictiveEcho::setPasswordMode(bool enabled) noexcept
{
    passwordMode_ = enabled;
    if (enabled) {
        buffer_.clear();
    }
}

void PredictiveEcho::expireEntries(int64_t nowMs) noexcept
{
    if (buffer_.isEmpty()) {
        return;
    }
    qsizetype keepFrom = 0;
    while (keepFrom < buffer_.size()
        && (nowMs - buffer_.at(keepFrom).sentAtMs) >= config_.retireTimeoutMs) {
        ++keepFrom;
    }
    if (keepFrom > 0) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + keepFrom);
    }
}

void PredictiveEcho::suppress(int64_t timeMs) noexcept
{
    buffer_.clear();
    suppressedUntilSync_ = true;
    lastSuppressMs_ = timeMs;
}

void PredictiveEcho::onKey(int64_t timeMs, const QString& key, Modifiers mods)
{
    expireEntries(timeMs);

    if (passwordMode_) {
        buffer_.clear();
        return;
    }

    if (mods.ctrl || mods.alt || mods.meta || isSuppressingKeyName(key)) {
        suppress(timeMs);
        return;
    }

    if (suppressedUntilSync_) {
        return;
    }

    if (key == QLatin1String("Backspace")) {
        if (!buffer_.isEmpty()) {
            buffer_.removeLast();
        }
        return;
    }

    if (rttMs_ <= config_.activationRttMs) {
        return;
    }

    if (!isSinglePrintableCodePoint(key)) {
        return;
    }

    if (buffer_.size() < config_.maxBufferLength) {
        buffer_.append(Entry{key, timeMs});
    }
}

void PredictiveEcho::onClick(int64_t timeMs) noexcept
{
    expireEntries(timeMs);
    if (passwordMode_) {
        buffer_.clear();
        return;
    }
    suppress(timeMs);
}

void PredictiveEcho::onSync(int64_t timeMs, bool hasLocalizedDamage) noexcept
{
    expireEntries(timeMs);

    if (suppressedUntilSync_ && lastSuppressMs_.has_value() && timeMs >= *lastSuppressMs_) {
        suppressedUntilSync_ = false;
        lastSuppressMs_.reset();
    }

    if (passwordMode_) {
        buffer_.clear();
        return;
    }

    if (hasLocalizedDamage && !buffer_.isEmpty()) {
        const double cutoff = static_cast<double>(timeMs) - rttMs_ * 0.5;
        qsizetype removeCount = 0;
        while (removeCount < buffer_.size()
            && static_cast<double>(buffer_.at(removeCount).sentAtMs) <= cutoff) {
            ++removeCount;
        }
        if (removeCount == 0) {
            removeCount = 1;
        }
        buffer_.erase(buffer_.begin(), buffer_.begin() + removeCount);
    }
}

void PredictiveEcho::tick(int64_t timeMs) noexcept
{
    expireEntries(timeMs);
}

void PredictiveEcho::reset() noexcept
{
    rttMs_ = 0.0;
    passwordMode_ = false;
    suppressedUntilSync_ = false;
    lastSuppressMs_.reset();
    buffer_.clear();
}

QString PredictiveEcho::predictedText() const
{
    if (passwordMode_ || buffer_.isEmpty()) {
        return {};
    }
    QString out;
    out.reserve(buffer_.size());
    for (const Entry& e : buffer_) {
        out.append(e.text);
    }
    return out;
}

} // namespace duoguac
