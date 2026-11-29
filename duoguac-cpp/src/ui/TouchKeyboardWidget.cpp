#include "ui/TouchKeyboardWidget.h"

#include "ui/HapticFeedback.h"

#include <QEventPoint>
#include <QHideEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QSizePolicy>
#include <QStackedWidget>
#include <QTimer>
#include <QTouchEvent>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <functional>

namespace duoguac {

namespace {

constexpr int kLongPressDelayMs = 320;
constexpr int kRepeatDelayMs = 350;
constexpr int kRepeatIntervalMs = 68;
constexpr int kSpaceSlideStepPx = 18;

QString escapeButtonText(const QString& label)
{
    QString escaped = label;
    escaped.replace(QLatin1Char('&'), QStringLiteral("&&"));
    return escaped;
}

class GboardKeyButton final : public QPushButton {
public:
    enum class Role {
        Normal,
        Utility,
        Modifier,
        Accent,
        Space,
    };

    explicit GboardKeyButton(
        const QString& mainLabel,
        Role role,
        TouchKeyboardWidget* owner,
        bool compact)
        : QPushButton(escapeButtonText(mainLabel), owner)
        , owner_(owner)
        , role_(role)
        , mainLabel_(mainLabel)
        , compact_(compact)
    {
        setAttribute(Qt::WA_AcceptTouchEvents, true);
        setFocusPolicy(Qt::NoFocus);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setMinimumWidth(0);

        longPressTimer_.setSingleShot(true);
        QObject::connect(&longPressTimer_, &QTimer::timeout, this, [this]() {
            if (!pressed_ || !onLongPress || hintLabel_.isEmpty()) {
                return;
            }
            longPressed_ = true;
            HapticFeedback::instance().trigger(HapticStrength::Medium);
            const auto prevCb = showPreview;
            if (prevCb) {
                prevCb(this, hintLabel_, true);
            }
        });

        repeatDelayTimer_.setSingleShot(true);
        QObject::connect(&repeatDelayTimer_, &QTimer::timeout, this, [this]() {
            const auto repCb = onRepeat;
            if (!pressed_ || !repCb) {
                return;
            }
            repeated_ = true;
            HapticFeedback::instance().trigger(HapticStrength::Light);
            repCb();
            repeatTimer_.start(kRepeatIntervalMs);
        });

        repeatTimer_.setSingleShot(false);
        QObject::connect(&repeatTimer_, &QTimer::timeout, this, [this]() {
            const auto repCb = onRepeat;
            if (!pressed_ || !repCb) {
                repeatTimer_.stop();
                return;
            }
            repeated_ = true;
            HapticFeedback::instance().trigger(HapticStrength::Light);
            repCb();
        });
    }

    void setHintLabel(const QString& hint)
    {
        hintLabel_ = hint;
        update();
    }

    void setKeyLabels(const QString& mainLbl, const QString& previewLbl = {})
    {
        mainLabel_ = mainLbl;
        previewLabel_ = previewLbl;
        setText(escapeButtonText(mainLbl));
        update();
    }

    void setModVisual(TouchKeyboardWidget::ModState st)
    {
        modState_ = st;
        update();
    }

    void setToggleActive(bool active)
    {
        toggleActive_ = active;
        update();
    }

    std::function<void()> onTap;
    std::function<void()> onLongPress;
    std::function<void()> onRepeat;
    std::function<void(int steps)> onSpaceSlide;
    std::function<void(QWidget*, const QString&, bool)> showPreview;
    std::function<void(QWidget*)> hidePreview;

protected:
    bool event(QEvent* ev) override
    {
        switch (ev->type()) {
        case QEvent::TouchBegin: {
            auto* tev = static_cast<QTouchEvent*>(ev);
            if (!touchActive_ && !tev->points().isEmpty()) {
                const QEventPoint& pt = tev->points().constFirst();
                touchActive_ = true;
                activeTouchId_ = pt.id();
                lastTouchPos_ = pt.position();
                handlePointerPress(lastTouchPos_);
                ev->accept();
                return true;
            }
            break;
        }
        case QEvent::TouchUpdate: {
            if (touchActive_) {
                auto* tev = static_cast<QTouchEvent*>(ev);
                for (const QEventPoint& pt : tev->points()) {
                    if (pt.id() == activeTouchId_) {
                        lastTouchPos_ = pt.position();
                        if (pt.state() == QEventPoint::Released) {
                            touchActive_ = false;
                            activeTouchId_ = -1;
                            handlePointerRelease(lastTouchPos_);
                        } else {
                            handlePointerMove(lastTouchPos_);
                        }
                        break;
                    }
                }
                ev->accept();
                return true;
            }
            break;
        }
        case QEvent::TouchEnd: {
            if (touchActive_) {
                auto* tev = static_cast<QTouchEvent*>(ev);
                for (const QEventPoint& pt : tev->points()) {
                    if (pt.id() == activeTouchId_) {
                        lastTouchPos_ = pt.position();
                        break;
                    }
                }
                touchActive_ = false;
                activeTouchId_ = -1;
                handlePointerRelease(lastTouchPos_);
                ev->accept();
                return true;
            }
            break;
        }
        case QEvent::TouchCancel:
            if (touchActive_) {
                touchActive_ = false;
                activeTouchId_ = -1;
                cancelPointerState();
                ev->accept();
                return true;
            }
            break;
        default:
            break;
        }
        return QPushButton::event(ev);
    }

    void mousePressEvent(QMouseEvent* ev) override
    {
        if (touchActive_ || ev->source() != Qt::MouseEventNotSynthesized) {
            ev->accept();
            return;
        }
        if (ev->button() != Qt::LeftButton) {
            QPushButton::mousePressEvent(ev);
            return;
        }
        ev->accept();
        handlePointerPress(ev->position());
    }

    void mouseMoveEvent(QMouseEvent* ev) override
    {
        if (touchActive_ || ev->source() != Qt::MouseEventNotSynthesized) {
            ev->accept();
            return;
        }
        if (!pressed_) {
            QPushButton::mouseMoveEvent(ev);
            return;
        }
        ev->accept();
        handlePointerMove(ev->position());
    }

    void hideEvent(QHideEvent* ev) override
    {
        touchActive_ = false;
        activeTouchId_ = -1;
        cancelPointerState();
        QPushButton::hideEvent(ev);
    }

    void mouseReleaseEvent(QMouseEvent* ev) override
    {
        if (touchActive_ || ev->source() != Qt::MouseEventNotSynthesized) {
            ev->accept();
            return;
        }
        if (ev->button() != Qt::LeftButton || !pressed_) {
            QPushButton::mouseReleaseEvent(ev);
            return;
        }
        ev->accept();
        handlePointerRelease(ev->position());
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -1.5);
        const qreal radius = compact_ ? 6.0 : 8.0;

        QColor fill(0x33, 0x35, 0x39);
        QColor textColor(0xf1, 0xf3, 0xf4);
        QColor hintColor(0x9a, 0xa0, 0xa6);

        if (role_ == Role::Accent) {
            fill = pressed_ ? QColor(0x2b, 0x7d, 0xe9) : QColor(0x1a, 0x73, 0xe8);
            textColor = QColor(0xff, 0xff, 0xff);
        } else if (role_ == Role::Modifier) {
            if (modState_ == TouchKeyboardWidget::ModState::Locked) {
                fill = QColor(0x1a, 0x73, 0xe8);
                textColor = QColor(0xff, 0xff, 0xff);
            } else if (modState_ == TouchKeyboardWidget::ModState::Once) {
                fill = QColor(0x28, 0x4b, 0x7e);
                textColor = QColor(0xff, 0xff, 0xff);
            } else {
                fill = pressed_ ? QColor(0x3a, 0x3d, 0x42) : QColor(0x24, 0x26, 0x2a);
                textColor = QColor(0xd2, 0xd7, 0xdf);
            }
        } else if (role_ == Role::Utility) {
            if (toggleActive_) {
                fill = QColor(0x1a, 0x73, 0xe8);
                textColor = QColor(0xff, 0xff, 0xff);
            } else {
                fill = pressed_ ? QColor(0x3a, 0x3d, 0x42) : QColor(0x24, 0x26, 0x2a);
                textColor = QColor(0xd2, 0xd7, 0xdf);
            }
        } else {
            if (pressed_) {
                fill = QColor(0x4b, 0x4f, 0x57);
            }
        }

        // Subtle Gboard bottom elevation rim.
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0x0c, 0x0e, 0x11));
        p.drawRoundedRect(r.translated(0.0, 1.2), radius, radius);

        p.setBrush(fill);
        if (role_ == Role::Modifier && modState_ == TouchKeyboardWidget::ModState::Once) {
            p.setPen(QPen(QColor(0x66, 0xa3, 0xff), 1.2));
        } else if (role_ == Role::Modifier && modState_ == TouchKeyboardWidget::ModState::Locked) {
            p.setPen(QPen(QColor(0x93, 0xc5, 0xfd), 1.2));
        } else {
            p.setPen(Qt::NoPen);
        }
        p.drawRoundedRect(r, radius, radius);

        if (!hintLabel_.isEmpty()) {
            QFont hf = font();
            hf.setPixelSize(compact_ ? 9 : 10);
            hf.setWeight(QFont::DemiBold);
            p.setFont(hf);
            p.setPen(hintColor);
            p.drawText(r.adjusted(2.0, 2.0, -5.0, 0.0), Qt::AlignTop | Qt::AlignRight, hintLabel_);
        }

        QFont mf = font();
        if ((role_ == Role::Normal || mainLabel_ == QLatin1String(",") || mainLabel_ == QLatin1String("."))
            && mainLabel_.size() == 1) {
            mf.setPixelSize(compact_ ? 16 : 19);
            mf.setWeight(QFont::Medium);
        } else if (role_ == Role::Space) {
            mf.setPixelSize(compact_ ? 11 : 12);
            mf.setWeight(QFont::Medium);
            textColor = QColor(0x9a, 0xa0, 0xa6);
        } else if (mainLabel_.size() >= 4) {
            mf.setPixelSize(compact_ ? 10 : 11);
            mf.setWeight(QFont::DemiBold);
        } else {
            mf.setPixelSize(compact_ ? 12 : 14);
            mf.setWeight(QFont::DemiBold);
        }
        p.setFont(mf);
        p.setPen(textColor);
        p.drawText(r.adjusted(2.0, 0.0, -2.0, 0.0), Qt::AlignCenter, mainLabel_);
    }

private:
    void handlePointerPress(const QPointF& pos)
    {
        pressed_ = true;
        longPressed_ = false;
        repeated_ = false;
        sliding_ = false;
        pressPos_ = pos;
        lastMovePos_ = pos;
        slideAccumX_ = 0.0;

        HapticFeedback::instance().trigger(
            role_ == Role::Normal ? HapticStrength::Light : HapticStrength::Medium);

        const bool wantPreview = (role_ == Role::Normal)
            || (mainLabel_ == QLatin1String(",") || mainLabel_ == QLatin1String("."));
        if (showPreview && wantPreview) {
            const auto prevCb = showPreview;
            const QString& bubbleText = previewLabel_.isEmpty() ? mainLabel_ : previewLabel_;
            prevCb(this, bubbleText, false);
        }

        if (onLongPress && !hintLabel_.isEmpty()) {
            longPressTimer_.start(kLongPressDelayMs);
        } else if (onRepeat) {
            repeatDelayTimer_.start(kRepeatDelayMs);
        }
        update();
    }

    void handlePointerMove(const QPointF& pos)
    {
        if (!pressed_) {
            return;
        }
        if (role_ == Role::Space && onSpaceSlide) {
            const qreal dx = pos.x() - pressPos_.x();
            if (!sliding_ && std::abs(dx) >= kSpaceSlideStepPx) {
                sliding_ = true;
                slideAccumX_ = dx;
            } else if (sliding_) {
                slideAccumX_ += (pos.x() - lastMovePos_.x());
            }
            lastMovePos_ = pos;

            if (sliding_) {
                int steps = 0;
                while (slideAccumX_ >= kSpaceSlideStepPx) {
                    ++steps;
                    slideAccumX_ -= kSpaceSlideStepPx;
                }
                while (slideAccumX_ <= -kSpaceSlideStepPx) {
                    --steps;
                    slideAccumX_ += kSpaceSlideStepPx;
                }
                if (steps != 0) {
                    HapticFeedback::instance().trigger(HapticStrength::Light);
                    const auto slideCb = onSpaceSlide;
                    if (slideCb) {
                        slideCb(steps);
                    }
                }
            }
            return;
        }
        lastMovePos_ = pos;
    }

    void handlePointerRelease(const QPointF& pos)
    {
        longPressTimer_.stop();
        repeatDelayTimer_.stop();
        repeatTimer_.stop();

        if (hidePreview) {
            const auto hideCb = hidePreview;
            hideCb(this);
        }

        const QRect hitRect = rect().adjusted(-10, -10, 10, 10);
        const bool inside = hitRect.contains(pos.toPoint());

        const bool wasLong = longPressed_;
        const bool wasRepeated = repeated_;
        const bool wasSliding = sliding_;

        pressed_ = false;
        longPressed_ = false;
        repeated_ = false;
        sliding_ = false;
        update();

        if (wasSliding) {
            return;
        }
        if (wasLong) {
            const auto lpCb = onLongPress;
            if (lpCb) {
                lpCb();
            }
            return;
        }
        if (wasRepeated) {
            return;
        }
        if (inside && onTap) {
            const auto tapCb = onTap;
            tapCb();
        }
    }

    void cancelPointerState()
    {
        longPressTimer_.stop();
        repeatDelayTimer_.stop();
        repeatTimer_.stop();
        if (pressed_ && hidePreview) {
            const auto hideCb = hidePreview;
            hideCb(this);
        }
        pressed_ = false;
        longPressed_ = false;
        repeated_ = false;
        sliding_ = false;
        update();
    }

    TouchKeyboardWidget* owner_ = nullptr;
    Role role_ = Role::Normal;
    QString mainLabel_;
    QString previewLabel_;
    QString hintLabel_;
    bool compact_ = false;

    bool pressed_ = false;
    bool longPressed_ = false;
    bool repeated_ = false;
    bool sliding_ = false;
    bool touchActive_ = false;
    int activeTouchId_ = -1;
    QPointF lastTouchPos_;
    QPointF pressPos_;
    QPointF lastMovePos_;
    qreal slideAccumX_ = 0.0;
    QTimer longPressTimer_;
    QTimer repeatDelayTimer_;
    QTimer repeatTimer_;
    TouchKeyboardWidget::ModState modState_ = TouchKeyboardWidget::ModState::Off;
    bool toggleActive_ = false;
};

struct LetterSpec {
    char32_t ch;
    const char* lower;
    const char* upper;
    char32_t altChar;
    const char* altLabel;
};

struct CharKeySpec {
    char32_t ch;
    const char* label;
    char32_t altChar;
    const char* altLabel;
};

GboardKeyButton* createGboardKey(
    const QString& label,
    GboardKeyButton::Role role,
    TouchKeyboardWidget* owner,
    bool compact,
    const QString& hint = {})
{
    auto* btn = new GboardKeyButton(label, role, owner, compact);
    if (!hint.isEmpty()) {
        btn->setHintLabel(hint);
    }
    return btn;
}

} // namespace

TouchKeyboardWidget::TouchKeyboardWidget(QWidget* parent, bool compact)
    : QWidget(parent)
    , compact_(compact)
{
    modStates_.insert(Modifier::Ctrl, ModState::Off);
    modStates_.insert(Modifier::Alt, ModState::Off);
    modStates_.insert(Modifier::Shift, ModState::Off);
    modStates_.insert(Modifier::Super, ModState::Off);
    modStates_.insert(Modifier::AltGr, ModState::Off);

    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(QStringLiteral("background-color: #1b1c1f;"));

    previewBubble_ = new QLabel(this);
    previewBubble_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    previewBubble_->setAlignment(Qt::AlignCenter);
    previewBubble_->hide();

    buildUi();
    updateModifierStyles();
    updateKeycapLabels();
    syncActiveLayerPage();
}

uint32_t TouchKeyboardWidget::keysymForModifier(Modifier mod) noexcept
{
    switch (mod) {
    case Modifier::Ctrl:
        return keysym::ControlL;
    case Modifier::Alt:
        return keysym::AltL;
    case Modifier::Shift:
        return keysym::ShiftL;
    case Modifier::Super:
        return keysym::SuperL;
    case Modifier::AltGr:
        return keysym::IsoLevel3Shift;
    }
    return keysym::ControlL;
}

TouchKeyboardWidget::ModState TouchKeyboardWidget::modifierState(Modifier mod) const noexcept
{
    return modStates_.value(mod, ModState::Off);
}

void TouchKeyboardWidget::tapModifier(Modifier mod)
{
    const ModState cur = modifierState(mod);
    const uint32_t ks = keysymForModifier(mod);

    switch (cur) {
    case ModState::Off:
        modStates_[mod] = ModState::Once;
        break;
    case ModState::Once:
        modStates_[mod] = ModState::Locked;
        emit keyEventsGenerated({KeyEvent{true, ks}});
        break;
    case ModState::Locked:
        modStates_[mod] = ModState::Off;
        emit keyEventsGenerated({KeyEvent{false, ks}});
        break;
    }

    updateModifierStyles();
    updateKeycapLabels();
}

void TouchKeyboardWidget::setFnActive(bool active)
{
    if (fnActive_ == active) {
        return;
    }
    fnActive_ = active;
    if (fnActive_) {
        symbolsActive_ = false;
        extendedSymbolsActive_ = false;
    }
    syncActiveLayerPage();
    updateModifierStyles();
    updateKeycapLabels();
}

void TouchKeyboardWidget::setSymbolsActive(bool active)
{
    if (symbolsActive_ == active && (!active || !extendedSymbolsActive_)) {
        return;
    }
    symbolsActive_ = active;
    extendedSymbolsActive_ = false;
    if (symbolsActive_) {
        fnActive_ = false;
    }
    syncActiveLayerPage();
    updateModifierStyles();
    updateKeycapLabels();
}

void TouchKeyboardWidget::setExtendedSymbolsActive(bool active)
{
    if (active) {
        symbolsActive_ = true;
        extendedSymbolsActive_ = true;
        fnActive_ = false;
    } else {
        extendedSymbolsActive_ = false;
    }
    syncActiveLayerPage();
    updateModifierStyles();
    updateKeycapLabels();
}

void TouchKeyboardWidget::releaseLockedModifiers()
{
    QVector<KeyEvent> events;
    const QVector<Modifier> order = {
        Modifier::AltGr,
        Modifier::Shift,
        Modifier::Super,
        Modifier::Alt,
        Modifier::Ctrl,
    };

    for (Modifier mod : order) {
        if (modStates_.value(mod) == ModState::Locked) {
            events.append(KeyEvent{false, keysymForModifier(mod)});
        }
        modStates_[mod] = ModState::Off;
    }

    updateModifierStyles();
    updateKeycapLabels();

    if (!events.isEmpty()) {
        emit keyEventsGenerated(events);
    }
}

void TouchKeyboardWidget::clearOneShotModifiers()
{
    bool changed = false;
    for (auto it = modStates_.begin(); it != modStates_.end(); ++it) {
        if (it.value() == ModState::Once) {
            it.value() = ModState::Off;
            changed = true;
        }
    }
    if (changed) {
        updateModifierStyles();
        updateKeycapLabels();
    }
}

QVector<KeyEvent> TouchKeyboardWidget::pressCharKey(char32_t unshiftedChar, bool applyShift)
{
    const bool shiftHeld = applyShift && (modifierState(Modifier::Shift) != ModState::Off);
    const bool shiftLocked = modifierState(Modifier::Shift) == ModState::Locked;
    const bool ctrlOnce = modifierState(Modifier::Ctrl) == ModState::Once;
    const bool altOnce = modifierState(Modifier::Alt) == ModState::Once;
    const bool superOnce = modifierState(Modifier::Super) == ModState::Once;
    const bool shiftOnce = applyShift && (modifierState(Modifier::Shift) == ModState::Once);
    const bool altGrOnce = modifierState(Modifier::AltGr) == ModState::Once;

    char32_t resolvedChar = unshiftedChar;
    if (applyShift) {
        if (unshiftedChar >= U'a' && unshiftedChar <= U'z') {
            resolvedChar = shiftHeld
                ? static_cast<char32_t>(unshiftedChar - (U'a' - U'A'))
                : unshiftedChar;
        } else if (shiftHeld) {
            resolvedChar = shiftUsChar(unshiftedChar);
        }
    }

    const uint32_t targetKs = unicodeToKeysym(resolvedChar);
    if (targetKs == 0) {
        clearOneShotModifiers();
        return {};
    }

    QVector<uint32_t> oneShotMods;
    if (ctrlOnce) {
        oneShotMods.append(keysym::ControlL);
    }
    if (altOnce) {
        oneShotMods.append(keysym::AltL);
    }
    if (superOnce) {
        oneShotMods.append(keysym::SuperL);
    }
    if (altGrOnce) {
        oneShotMods.append(keysym::IsoLevel3Shift);
    }
    if (shiftOnce || (!shiftLocked && isShiftedUsChar(resolvedChar) && !(resolvedChar >= U'A' && resolvedChar <= U'Z'))) {
        if (!oneShotMods.contains(keysym::ShiftL)) {
            oneShotMods.append(keysym::ShiftL);
        }
    }

    QVector<KeyEvent> events;
    events.reserve(oneShotMods.size() * 2 + 2);
    for (uint32_t ks : oneShotMods) {
        events.append({true, ks});
    }
    events.append({true, targetKs});
    events.append({false, targetKs});
    for (qsizetype i = oneShotMods.size() - 1; i >= 0; --i) {
        events.append({false, oneShotMods[i]});
    }

    clearOneShotModifiers();
    emit keyEventsGenerated(events);
    return events;
}

QVector<KeyEvent> TouchKeyboardWidget::pressNamedKey(uint32_t ks)
{
    if (ks == 0) {
        return {};
    }

    QVector<uint32_t> oneShotMods;
    if (modifierState(Modifier::Ctrl) == ModState::Once) {
        oneShotMods.append(keysym::ControlL);
    }
    if (modifierState(Modifier::Alt) == ModState::Once) {
        oneShotMods.append(keysym::AltL);
    }
    if (modifierState(Modifier::Super) == ModState::Once) {
        oneShotMods.append(keysym::SuperL);
    }
    if (modifierState(Modifier::AltGr) == ModState::Once) {
        oneShotMods.append(keysym::IsoLevel3Shift);
    }
    if (modifierState(Modifier::Shift) == ModState::Once) {
        oneShotMods.append(keysym::ShiftL);
    }

    QVector<KeyEvent> events;
    events.reserve(oneShotMods.size() * 2 + 2);
    for (uint32_t m : oneShotMods) {
        events.append({true, m});
    }
    events.append({true, ks});
    events.append({false, ks});
    for (qsizetype i = oneShotMods.size() - 1; i >= 0; --i) {
        events.append({false, oneShotMods[i]});
    }

    clearOneShotModifiers();
    emit keyEventsGenerated(events);
    return events;
}

QVector<KeyEvent> TouchKeyboardWidget::triggerCombo(
    bool ctrl,
    bool alt,
    bool shift,
    bool super,
    uint32_t baseKeysym,
    char32_t printableChar)
{
    const QVector<KeyEvent> events = buildChordEvents(ctrl, alt, shift, super, baseKeysym, printableChar);
    if (!events.isEmpty()) {
        emit keyEventsGenerated(events);
    }
    return events;
}

void TouchKeyboardWidget::setKeyPreviewEnabled(bool enabled)
{
    keyPreviewEnabled_ = enabled;
    if (!enabled && previewBubble_ != nullptr) {
        previewOwner_ = nullptr;
        previewBubble_->hide();
    }
}

void TouchKeyboardWidget::setSpacebarSlideEnabled(bool enabled)
{
    spacebarSlideEnabled_ = enabled;
}

void TouchKeyboardWidget::syncHapticsIndicator()
{
    if (auto* vibBtn = static_cast<GboardKeyButton*>(hapticsButton_)) {
        vibBtn->setToggleActive(HapticFeedback::instance().isEnabled());
    }
}

void TouchKeyboardWidget::showKeyPreview(QWidget* keyWidget, const QString& text, bool isAlternate)
{
    if (!keyPreviewEnabled_ || previewBubble_ == nullptr || keyWidget == nullptr || text.isEmpty()) {
        return;
    }
    previewOwner_ = keyWidget;
    previewBubble_->setText(text);

    const int bw = std::max(compact_ ? 40 : 52, keyWidget->width() + 10);
    const int bh = compact_ ? 44 : 56;
    const QPoint topCenter = keyWidget->mapTo(this, QPoint(keyWidget->width() / 2, 0));
    const int x = std::clamp(topCenter.x() - bw / 2, 4, std::max(4, width() - bw - 4));
    const int y = std::max(2, topCenter.y() - bh - 4);

    if (isAlternate) {
        previewBubble_->setStyleSheet(QStringLiteral(
            "background-color: #1a73e8; color: #ffffff; border: 1px solid #93c5fd;"
            "border-radius: 10px; font-size: 22px; font-weight: 700;"));
    } else {
        previewBubble_->setStyleSheet(QStringLiteral(
            "background-color: #4b4f57; color: #ffffff; border: 1px solid #6b7280;"
            "border-radius: 10px; font-size: 22px; font-weight: 700;"));
    }

    previewBubble_->setGeometry(x, y, bw, bh);
    previewBubble_->show();
    previewBubble_->raise();
}

void TouchKeyboardWidget::hideKeyPreview(QWidget* keyWidget)
{
    if (previewBubble_ != nullptr && previewOwner_ == keyWidget) {
        previewOwner_ = nullptr;
        previewBubble_->hide();
    }
}

void TouchKeyboardWidget::buildUi()
{
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(compact_ ? 3 : 6, compact_ ? 3 : 5, compact_ ? 3 : 6, compact_ ? 4 : 6);
    root->setSpacing(compact_ ? 4 : 6);

    // Row 0: Mobile toolbar / desktop modifiers
    auto* bar = new QHBoxLayout();
    bar->setSpacing(compact_ ? 3 : 5);

    auto makeBtn = [this](const QString& label, GboardKeyButton::Role role, const QString& hint = {}) {
        auto* btn = createGboardKey(label, role, this, compact_, hint);
        btn->setMinimumHeight(compact_ ? 34 : 38);
        btn->showPreview = [this](QWidget* w, const QString& text, bool isAlt) {
            showKeyPreview(w, text, isAlt);
        };
        btn->hidePreview = [this](QWidget* w) {
            hideKeyPreview(w);
        };
        return btn;
    };

    auto addNamedBarBtn = [&](const QString& label, uint32_t ks, bool repeat = false) {
        auto* btn = makeBtn(label, GboardKeyButton::Role::Utility);
        btn->onTap = [this, ks]() { pressNamedKey(ks); };
        if (repeat) {
            btn->onRepeat = [this, ks]() { pressNamedKey(ks); };
        }
        bar->addWidget(btn, 1);
        return btn;
    };

    auto addModBarBtn = [&](const QString& label, Modifier mod) {
        auto* btn = makeBtn(label, GboardKeyButton::Role::Modifier);
        btn->onTap = [this, mod]() { tapModifier(mod); };
        modButtons_[mod].append(btn);
        bar->addWidget(btn, 1);
        return btn;
    };

    if (compact_) {
        addModBarBtn(QStringLiteral("Ctrl"), Modifier::Ctrl);
        addModBarBtn(QStringLiteral("Alt"), Modifier::Alt);
        addModBarBtn(QStringLiteral("Win"), Modifier::Super);

        auto* symBtn = makeBtn(QStringLiteral("123"), GboardKeyButton::Role::Utility);
        symBtn->onTap = [this]() { setSymbolsActive(!symbolsActive_); };
        symbolsButton_ = symBtn;
        bar->addWidget(symBtn, 1);

        auto* fnBtn = makeBtn(QStringLiteral("Fn"), GboardKeyButton::Role::Utility);
        fnBtn->onTap = [this]() { setFnActive(!fnActive_); };
        fnButton_ = fnBtn;
        bar->addWidget(fnBtn, 1);

        addNamedBarBtn(QStringLiteral("Esc"), keysym::Escape);
        addNamedBarBtn(QStringLiteral("Tab"), keysym::Tab);
    } else {
        addNamedBarBtn(QStringLiteral("Esc"), keysym::Escape);
        addNamedBarBtn(QStringLiteral("Tab"), keysym::Tab);
        addModBarBtn(QStringLiteral("Ctrl"), Modifier::Ctrl);
        addModBarBtn(QStringLiteral("Alt"), Modifier::Alt);
        addModBarBtn(QStringLiteral("Win"), Modifier::Super);
        addNamedBarBtn(QStringLiteral("Del"), keysym::Delete, true);
        addNamedBarBtn(QStringLiteral("←"), keysym::Left, true);
        addNamedBarBtn(QStringLiteral("↓"), keysym::Down, true);
        addNamedBarBtn(QStringLiteral("↑"), keysym::Up, true);
        addNamedBarBtn(QStringLiteral("→"), keysym::Right, true);

        auto* fnBtn = makeBtn(QStringLiteral("Fn"), GboardKeyButton::Role::Utility);
        fnBtn->onTap = [this]() { setFnActive(!fnActive_); };
        fnButton_ = fnBtn;
        bar->addWidget(fnBtn, 1);

        auto* vibBtn = makeBtn(QStringLiteral("Vib"), GboardKeyButton::Role::Utility);
        vibBtn->setToggleActive(HapticFeedback::instance().isEnabled());
        vibBtn->onTap = [this, vibBtn]() {
            const bool next = !HapticFeedback::instance().isEnabled();
            HapticFeedback::instance().setEnabled(next);
            vibBtn->setToggleActive(next);
            if (next) {
                HapticFeedback::instance().trigger(HapticStrength::Medium);
            }
        };
        hapticsButton_ = vibBtn;
        bar->addWidget(vibBtn, 1);
    }

    root->addLayout(bar);

    buildLayerPages();
    root->addWidget(layerStack_, 1);
}

void TouchKeyboardWidget::buildLayerPages()
{
    layerStack_ = new QStackedWidget(this);
    layerStack_->addWidget(buildLettersPage());
    layerStack_->addWidget(buildSymbolsPage());
    layerStack_->addWidget(buildExtSymbolsPage());
    layerStack_->addWidget(buildFnPage());
}

QWidget* TouchKeyboardWidget::buildLettersPage()
{
    auto* page = new QWidget(layerStack_);
    auto* rows = new QVBoxLayout(page);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(compact_ ? 4 : 7);

    const int gap = compact_ ? 3 : 6;
    const int minH = compact_ ? 42 : 52;

    auto makeLetterBtn = [&](const LetterSpec& s) {
        auto* btn = createGboardKey(
            QString::fromLatin1(s.lower),
            GboardKeyButton::Role::Normal,
            this,
            compact_,
            QString::fromLatin1(s.altLabel));
        btn->setMinimumHeight(minH);
        const char32_t ch = s.ch;
        const char32_t altCh = s.altChar;
        btn->onTap = [this, ch]() { pressCharKey(ch); };
        btn->onLongPress = [this, altCh]() { pressCharKey(altCh, false); };
        btn->showPreview = [this](QWidget* w, const QString& text, bool isAlt) {
            showKeyPreview(w, text, isAlt);
        };
        btn->hidePreview = [this](QWidget* w) {
            hideKeyPreview(w);
        };
        letterKeys_.append({
            btn,
            s.ch,
            QString::fromLatin1(s.lower),
            QString::fromLatin1(s.upper),
        });
        return btn;
    };

    auto makeUtilBtn = [&](const QString& label, GboardKeyButton::Role role) {
        auto* btn = createGboardKey(label, role, this, compact_);
        btn->setMinimumHeight(minH);
        btn->showPreview = [this](QWidget* w, const QString& text, bool isAlt) {
            showKeyPreview(w, text, isAlt);
        };
        btn->hidePreview = [this](QWidget* w) {
            hideKeyPreview(w);
        };
        return btn;
    };

    // Row 1: Q W E R T Y U I O P (long-press 1..0)
    auto* r1 = new QHBoxLayout();
    r1->setSpacing(gap);
    static constexpr LetterSpec row1Specs[] = {
        {U'q', "q", "Q", U'1', "1"},
        {U'w', "w", "W", U'2', "2"},
        {U'e', "e", "E", U'3', "3"},
        {U'r', "r", "R", U'4', "4"},
        {U't', "t", "T", U'5', "5"},
        {U'y', "y", "Y", U'6', "6"},
        {U'u', "u", "U", U'7', "7"},
        {U'i', "i", "I", U'8', "8"},
        {U'o', "o", "O", U'9', "9"},
        {U'p', "p", "P", U'0', "0"},
    };
    for (const auto& spec : row1Specs) {
        r1->addWidget(makeLetterBtn(spec), 2);
    }
    rows->addLayout(r1, 1);

    // Row 2: Indented A S D F G H J K L (long-press @ # $ _ & - + ( ))
    auto* r2 = new QHBoxLayout();
    r2->setSpacing(gap);
    r2->addStretch(1);
    static constexpr LetterSpec row2Specs[] = {
        {U'a', "a", "A", U'@', "@"},
        {U's', "s", "S", U'#', "#"},
        {U'd', "d", "D", U'$', "$"},
        {U'f', "f", "F", U'_', "_"},
        {U'g', "g", "G", U'&', "&"},
        {U'h', "h", "H", U'-', "-"},
        {U'j', "j", "J", U'+', "+"},
        {U'k', "k", "K", U'(', "("},
        {U'l', "l", "L", U')', ")"},
    };
    for (const auto& spec : row2Specs) {
        r2->addWidget(makeLetterBtn(spec), 2);
    }
    r2->addStretch(1);
    rows->addLayout(r2, 1);

    // Row 3: Shift + Z X C V B N M + Backspace
    auto* r3 = new QHBoxLayout();
    r3->setSpacing(gap);
    auto* shiftBtn = makeUtilBtn(QStringLiteral("⇧"), GboardKeyButton::Role::Modifier);
    shiftBtn->onTap = [this]() { tapModifier(Modifier::Shift); };
    modButtons_[Modifier::Shift].append(shiftBtn);
    r3->addWidget(shiftBtn, 3);

    static constexpr LetterSpec row3Specs[] = {
        {U'z', "z", "Z", U'*', "*"},
        {U'x', "x", "X", U'"', "\""},
        {U'c', "c", "C", U'\'', "'"},
        {U'v', "v", "V", U':', ":"},
        {U'b', "b", "B", U';', ";"},
        {U'n', "n", "N", U'!', "!"},
        {U'm', "m", "M", U'?', "?"},
    };
    for (const auto& spec : row3Specs) {
        r3->addWidget(makeLetterBtn(spec), 2);
    }

    auto* bkspBtn = makeUtilBtn(QStringLiteral("⌫"), GboardKeyButton::Role::Utility);
    bkspBtn->onTap = [this]() { pressNamedKey(keysym::BackSpace); };
    bkspBtn->onRepeat = [this]() { pressNamedKey(keysym::BackSpace); };
    r3->addWidget(bkspBtn, 3);
    rows->addLayout(r3, 1);

    // Row 4: ?123 , Space . Enter (Gboard bottom row)
    auto* r4 = new QHBoxLayout();
    r4->setSpacing(gap);

    auto* symSwitchBtn = makeUtilBtn(QStringLiteral("?123"), GboardKeyButton::Role::Utility);
    symSwitchBtn->onTap = [this]() { setSymbolsActive(true); };
    r4->addWidget(symSwitchBtn, 3);

    auto* commaBtn = createGboardKey(
        QStringLiteral(","),
        GboardKeyButton::Role::Utility,
        this,
        compact_,
        QStringLiteral("-"));
    commaBtn->setMinimumHeight(minH);
    commaBtn->onTap = [this]() { pressCharKey(U',', false); };
    commaBtn->onLongPress = [this]() { pressCharKey(U'-', false); };
    commaBtn->showPreview = [this](QWidget* w, const QString& text, bool isAlt) {
        showKeyPreview(w, text, isAlt);
    };
    commaBtn->hidePreview = [this](QWidget* w) {
        hideKeyPreview(w);
    };
    r4->addWidget(commaBtn, 2);

    auto* spaceBtn = createGboardKey(
        QStringLiteral("Space"),
        GboardKeyButton::Role::Space,
        this,
        compact_);
    spaceBtn->setMinimumHeight(minH);
    spaceBtn->onTap = [this]() { pressNamedKey(0x20u); };
    spaceBtn->onSpaceSlide = [this](int steps) {
        if (!spacebarSlideEnabled_) {
            return;
        }
        const uint32_t ks = (steps > 0) ? keysym::Right : keysym::Left;
        const int count = std::abs(steps);
        for (int i = 0; i < count; ++i) {
            pressNamedKey(ks);
        }
    };
    r4->addWidget(spaceBtn, 10);

    auto* dotBtn = createGboardKey(
        QStringLiteral("."),
        GboardKeyButton::Role::Utility,
        this,
        compact_,
        QStringLiteral("/"));
    dotBtn->setMinimumHeight(minH);
    dotBtn->onTap = [this]() { pressCharKey(U'.', false); };
    dotBtn->onLongPress = [this]() { pressCharKey(U'/', false); };
    dotBtn->showPreview = [this](QWidget* w, const QString& text, bool isAlt) {
        showKeyPreview(w, text, isAlt);
    };
    dotBtn->hidePreview = [this](QWidget* w) {
        hideKeyPreview(w);
    };
    r4->addWidget(dotBtn, 2);

    auto* enterBtn = makeUtilBtn(QStringLiteral("↵"), GboardKeyButton::Role::Accent);
    enterBtn->onTap = [this]() { pressNamedKey(keysym::Return); };
    r4->addWidget(enterBtn, 3);
    rows->addLayout(r4, 1);

    return page;
}

QWidget* TouchKeyboardWidget::buildSymbolsPage()
{
    auto* page = new QWidget(layerStack_);
    auto* rows = new QVBoxLayout(page);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(compact_ ? 4 : 7);

    const int gap = compact_ ? 3 : 6;
    const int minH = compact_ ? 42 : 52;

    auto makeSymBtn = [&](const CharKeySpec& s) {
        auto* btn = createGboardKey(
            QString::fromLatin1(s.label),
            GboardKeyButton::Role::Normal,
            this,
            compact_,
            s.altLabel != nullptr ? QString::fromLatin1(s.altLabel) : QString());
        btn->setMinimumHeight(minH);
        const char32_t ch = s.ch;
        const char32_t altCh = s.altChar;
        btn->onTap = [this, ch]() { pressCharKey(ch, false); };
        if (altCh != 0) {
            btn->onLongPress = [this, altCh]() { pressCharKey(altCh, false); };
        }
        btn->showPreview = [this](QWidget* w, const QString& text, bool isAlt) {
            showKeyPreview(w, text, isAlt);
        };
        btn->hidePreview = [this](QWidget* w) {
            hideKeyPreview(w);
        };
        return btn;
    };

    auto makeUtilBtn = [&](const QString& label, GboardKeyButton::Role role) {
        auto* btn = createGboardKey(label, role, this, compact_);
        btn->setMinimumHeight(minH);
        return btn;
    };

    // Row 1: 1..0
    auto* r1 = new QHBoxLayout();
    r1->setSpacing(gap);
    static constexpr CharKeySpec row1[] = {
        {U'1', "1", U'!', "!"},
        {U'2', "2", U'@', "@"},
        {U'3', "3", U'#', "#"},
        {U'4', "4", U'$', "$"},
        {U'5', "5", U'%', "%"},
        {U'6', "6", U'^', "^"},
        {U'7', "7", U'&', "&"},
        {U'8', "8", U'*', "*"},
        {U'9', "9", U'(', "("},
        {U'0', "0", U')', ")"},
    };
    for (const auto& spec : row1) {
        r1->addWidget(makeSymBtn(spec), 2);
    }
    rows->addLayout(r1, 1);

    // Row 2: @ # $ _ & - + ( ) /
    auto* r2 = new QHBoxLayout();
    r2->setSpacing(gap);
    static constexpr CharKeySpec row2[] = {
        {U'@', "@", 0, nullptr},
        {U'#', "#", 0, nullptr},
        {U'$', "$", 0, nullptr},
        {U'_', "_", 0, nullptr},
        {U'&', "&", 0, nullptr},
        {U'-', "-", U'~', "~"},
        {U'+', "+", U'=', "="},
        {U'(', "(", U'[', "["},
        {U')', ")", U']', "]"},
        {U'/', "/", U'\\', "\\"},
    };
    for (const auto& spec : row2) {
        r2->addWidget(makeSymBtn(spec), 2);
    }
    rows->addLayout(r2, 1);

    // Row 3: =\< + * " ' : ; ! ? + Backspace
    auto* r3 = new QHBoxLayout();
    r3->setSpacing(gap);
    auto* extBtn = makeUtilBtn(QStringLiteral("=\\<"), GboardKeyButton::Role::Utility);
    extBtn->onTap = [this]() { setExtendedSymbolsActive(true); };
    r3->addWidget(extBtn, 3);

    static constexpr CharKeySpec row3[] = {
        {U'*', "*", 0, nullptr},
        {U'"', "\"", 0, nullptr},
        {U'\'', "'", U'`', "`"},
        {U':', ":", 0, nullptr},
        {U';', ";", 0, nullptr},
        {U'!', "!", 0, nullptr},
        {U'?', "?", 0, nullptr},
    };
    for (const auto& spec : row3) {
        r3->addWidget(makeSymBtn(spec), 2);
    }

    auto* bkspBtn = makeUtilBtn(QStringLiteral("⌫"), GboardKeyButton::Role::Utility);
    bkspBtn->onTap = [this]() { pressNamedKey(keysym::BackSpace); };
    bkspBtn->onRepeat = [this]() { pressNamedKey(keysym::BackSpace); };
    r3->addWidget(bkspBtn, 3);
    rows->addLayout(r3, 1);

    // Row 4: ABC , Space . Enter
    auto* r4 = new QHBoxLayout();
    r4->setSpacing(gap);
    auto* abcBtn = makeUtilBtn(QStringLiteral("ABC"), GboardKeyButton::Role::Utility);
    abcBtn->onTap = [this]() { setSymbolsActive(false); };
    r4->addWidget(abcBtn, 3);

    auto* commaBtn = makeSymBtn({U',', ",", U'<', "<"});
    r4->addWidget(commaBtn, 2);

    auto* spaceBtn = makeUtilBtn(QStringLiteral("Space"), GboardKeyButton::Role::Space);
    spaceBtn->onTap = [this]() { pressNamedKey(0x20u); };
    spaceBtn->onSpaceSlide = [this](int steps) {
        if (!spacebarSlideEnabled_) {
            return;
        }
        const uint32_t ks = (steps > 0) ? keysym::Right : keysym::Left;
        for (int i = 0; i < std::abs(steps); ++i) {
            pressNamedKey(ks);
        }
    };
    r4->addWidget(spaceBtn, 10);

    auto* dotBtn = makeSymBtn({U'.', ".", U'>', ">"});
    r4->addWidget(dotBtn, 2);

    auto* enterBtn = makeUtilBtn(QStringLiteral("↵"), GboardKeyButton::Role::Accent);
    enterBtn->onTap = [this]() { pressNamedKey(keysym::Return); };
    r4->addWidget(enterBtn, 3);
    rows->addLayout(r4, 1);

    return page;
}

QWidget* TouchKeyboardWidget::buildExtSymbolsPage()
{
    auto* page = new QWidget(layerStack_);
    auto* rows = new QVBoxLayout(page);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(compact_ ? 4 : 7);

    const int gap = compact_ ? 3 : 6;
    const int minH = compact_ ? 42 : 52;

    auto makeSymBtn = [&](const CharKeySpec& s) {
        auto* btn = createGboardKey(
            QString::fromLatin1(s.label),
            GboardKeyButton::Role::Normal,
            this,
            compact_,
            s.altLabel != nullptr ? QString::fromLatin1(s.altLabel) : QString());
        btn->setMinimumHeight(minH);
        const char32_t ch = s.ch;
        btn->onTap = [this, ch]() { pressCharKey(ch, false); };
        btn->showPreview = [this](QWidget* w, const QString& text, bool isAlt) {
            showKeyPreview(w, text, isAlt);
        };
        btn->hidePreview = [this](QWidget* w) {
            hideKeyPreview(w);
        };
        return btn;
    };

    auto makeNamedBtn = [&](const QString& label, uint32_t ks) {
        auto* btn = createGboardKey(label, GboardKeyButton::Role::Normal, this, compact_);
        btn->setMinimumHeight(minH);
        btn->onTap = [this, ks]() { pressNamedKey(ks); };
        return btn;
    };

    auto makeUtilBtn = [&](const QString& label, GboardKeyButton::Role role) {
        auto* btn = createGboardKey(label, role, this, compact_);
        btn->setMinimumHeight(minH);
        return btn;
    };

    // Row 1: ~ ` | ^ % = [ ] { }
    auto* r1 = new QHBoxLayout();
    r1->setSpacing(gap);
    static constexpr CharKeySpec row1[] = {
        {U'~', "~", 0, nullptr},
        {U'`', "`", 0, nullptr},
        {U'|', "|", 0, nullptr},
        {U'^', "^", 0, nullptr},
        {U'%', "%", 0, nullptr},
        {U'=', "=", 0, nullptr},
        {U'[', "[", 0, nullptr},
        {U']', "]", 0, nullptr},
        {U'{', "{", 0, nullptr},
        {U'}', "}", 0, nullptr},
    };
    for (const auto& spec : row1) {
        r1->addWidget(makeSymBtn(spec), 2);
    }
    rows->addLayout(r1, 1);

    // Row 2: \ < > ! @ # $ ( ) /
    auto* r2 = new QHBoxLayout();
    r2->setSpacing(gap);
    static constexpr CharKeySpec row2[] = {
        {U'\\', "\\", 0, nullptr},
        {U'<', "<", 0, nullptr},
        {U'>', ">", 0, nullptr},
        {U'!', "!", 0, nullptr},
        {U'@', "@", 0, nullptr},
        {U'#', "#", 0, nullptr},
        {U'$', "$", 0, nullptr},
        {U'(', "(", 0, nullptr},
        {U')', ")", 0, nullptr},
        {U'/', "/", 0, nullptr},
    };
    for (const auto& spec : row2) {
        r2->addWidget(makeSymBtn(spec), 2);
    }
    rows->addLayout(r2, 1);

    // Row 3: ?123 + Home End PgUp PgDn Ins - _ + Backspace
    auto* r3 = new QHBoxLayout();
    r3->setSpacing(gap);
    auto* backSymBtn = makeUtilBtn(QStringLiteral("?123"), GboardKeyButton::Role::Utility);
    backSymBtn->onTap = [this]() { setExtendedSymbolsActive(false); };
    r3->addWidget(backSymBtn, 3);

    r3->addWidget(makeNamedBtn(QStringLiteral("Home"), keysym::Home), 2);
    r3->addWidget(makeNamedBtn(QStringLiteral("End"), keysym::End), 2);
    r3->addWidget(makeNamedBtn(QStringLiteral("PgUp"), keysym::PageUp), 2);
    r3->addWidget(makeNamedBtn(QStringLiteral("PgDn"), keysym::PageDown), 2);
    r3->addWidget(makeNamedBtn(QStringLiteral("Ins"), keysym::Insert), 2);
    r3->addWidget(makeSymBtn({U'-', "-", 0, nullptr}), 2);
    r3->addWidget(makeSymBtn({U'_', "_", 0, nullptr}), 2);

    auto* bkspBtn = makeUtilBtn(QStringLiteral("⌫"), GboardKeyButton::Role::Utility);
    bkspBtn->onTap = [this]() { pressNamedKey(keysym::BackSpace); };
    bkspBtn->onRepeat = [this]() { pressNamedKey(keysym::BackSpace); };
    r3->addWidget(bkspBtn, 3);
    rows->addLayout(r3, 1);

    // Row 4: ABC , Space . Enter
    auto* r4 = new QHBoxLayout();
    r4->setSpacing(gap);
    auto* abcBtn = makeUtilBtn(QStringLiteral("ABC"), GboardKeyButton::Role::Utility);
    abcBtn->onTap = [this]() { setSymbolsActive(false); };
    r4->addWidget(abcBtn, 3);

    r4->addWidget(makeSymBtn({U',', ",", 0, nullptr}), 2);

    auto* spaceBtn = makeUtilBtn(QStringLiteral("Space"), GboardKeyButton::Role::Space);
    spaceBtn->onTap = [this]() { pressNamedKey(0x20u); };
    spaceBtn->onSpaceSlide = [this](int steps) {
        if (!spacebarSlideEnabled_) {
            return;
        }
        const uint32_t ks = (steps > 0) ? keysym::Right : keysym::Left;
        for (int i = 0; i < std::abs(steps); ++i) {
            pressNamedKey(ks);
        }
    };
    r4->addWidget(spaceBtn, 10);

    r4->addWidget(makeSymBtn({U'.', ".", 0, nullptr}), 2);

    auto* enterBtn = makeUtilBtn(QStringLiteral("↵"), GboardKeyButton::Role::Accent);
    enterBtn->onTap = [this]() { pressNamedKey(keysym::Return); };
    r4->addWidget(enterBtn, 3);
    rows->addLayout(r4, 1);

    return page;
}

QWidget* TouchKeyboardWidget::buildFnPage()
{
    auto* page = new QWidget(layerStack_);
    auto* rows = new QVBoxLayout(page);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(compact_ ? 4 : 7);

    const int gap = compact_ ? 3 : 6;
    const int minH = compact_ ? 42 : 52;

    auto makeFnBtn = [&](const QString& label, uint32_t ks) {
        auto* btn = createGboardKey(label, GboardKeyButton::Role::Normal, this, compact_);
        btn->setMinimumHeight(minH);
        btn->onTap = [this, ks]() {
            pressNamedKey(ks);
            setFnActive(false);
        };
        return btn;
    };

    auto makeMacroBtn = [&](
                            const QString& label,
                            bool ctrl,
                            bool alt,
                            bool shift,
                            bool super,
                            uint32_t ks,
                            char32_t ch = 0) {
        auto* btn = createGboardKey(label, GboardKeyButton::Role::Utility, this, compact_);
        btn->setMinimumHeight(minH);
        btn->onTap = [this, ctrl, alt, shift, super, ks, ch]() {
            triggerCombo(ctrl, alt, shift, super, ks, ch);
            setFnActive(false);
        };
        return btn;
    };

    auto makeUtilBtn = [&](const QString& label, GboardKeyButton::Role role) {
        auto* btn = createGboardKey(label, role, this, compact_);
        btn->setMinimumHeight(minH);
        return btn;
    };

    // Row 1: F1..F10
    auto* r1 = new QHBoxLayout();
    r1->setSpacing(gap);
    for (int i = 0; i < 10; ++i) {
        r1->addWidget(makeFnBtn(QStringLiteral("F%1").arg(i + 1), keysym::F1 + static_cast<uint32_t>(i)), 2);
    }
    rows->addLayout(r1, 1);

    // Row 2: F11 F12 Ins Del Home End PgUp PgDn PrtSc
    auto* r2 = new QHBoxLayout();
    r2->setSpacing(gap);
    r2->addWidget(makeFnBtn(QStringLiteral("F11"), keysym::F1 + 10), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("F12"), keysym::F1 + 11), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("Ins"), keysym::Insert), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("Del"), keysym::Delete), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("Home"), keysym::Home), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("End"), keysym::End), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("PgUp"), keysym::PageUp), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("PgDn"), keysym::PageDown), 2);
    r2->addWidget(makeFnBtn(QStringLiteral("Prt"), keysym::Print), 2);
    rows->addLayout(r2, 1);

    // Row 3: Quick desktop shortcut combos + Backspace
    auto* r3 = new QHBoxLayout();
    r3->setSpacing(gap);
    r3->addWidget(makeMacroBtn(QStringLiteral("C+A+Del"), true, true, false, false, keysym::Delete), 3);
    r3->addWidget(makeMacroBtn(QStringLiteral("Alt+Tab"), false, true, false, false, keysym::Tab), 3);
    r3->addWidget(makeMacroBtn(QStringLiteral("C+S+Esc"), true, false, true, false, keysym::Escape), 3);
    r3->addWidget(makeMacroBtn(QStringLiteral("Win+D"), false, false, false, true, 0, U'd'), 2);
    r3->addWidget(makeMacroBtn(QStringLiteral("Copy"), true, false, false, false, 0, U'c'), 2);
    r3->addWidget(makeMacroBtn(QStringLiteral("Paste"), true, false, false, false, 0, U'v'), 2);
    r3->addWidget(makeMacroBtn(QStringLiteral("Undo"), true, false, false, false, 0, U'z'), 2);

    auto* bkspBtn = makeUtilBtn(QStringLiteral("⌫"), GboardKeyButton::Role::Utility);
    bkspBtn->onTap = [this]() { pressNamedKey(keysym::BackSpace); };
    bkspBtn->onRepeat = [this]() { pressNamedKey(keysym::BackSpace); };
    r3->addWidget(bkspBtn, 3);
    rows->addLayout(r3, 1);

    // Row 4: ABC , Space . Enter
    auto* r4 = new QHBoxLayout();
    r4->setSpacing(gap);
    auto* abcBtn = makeUtilBtn(QStringLiteral("ABC"), GboardKeyButton::Role::Utility);
    abcBtn->onTap = [this]() { setFnActive(false); };
    r4->addWidget(abcBtn, 3);

    auto* commaBtn = createGboardKey(QStringLiteral(","), GboardKeyButton::Role::Utility, this, compact_);
    commaBtn->setMinimumHeight(minH);
    commaBtn->onTap = [this]() { pressCharKey(U',', false); };
    r4->addWidget(commaBtn, 2);

    auto* spaceBtn = makeUtilBtn(QStringLiteral("Space"), GboardKeyButton::Role::Space);
    spaceBtn->onTap = [this]() { pressNamedKey(0x20u); };
    spaceBtn->onSpaceSlide = [this](int steps) {
        if (!spacebarSlideEnabled_) {
            return;
        }
        const uint32_t ks = (steps > 0) ? keysym::Right : keysym::Left;
        for (int i = 0; i < std::abs(steps); ++i) {
            pressNamedKey(ks);
        }
    };
    r4->addWidget(spaceBtn, 10);

    auto* dotBtn = createGboardKey(QStringLiteral("."), GboardKeyButton::Role::Utility, this, compact_);
    dotBtn->setMinimumHeight(minH);
    dotBtn->onTap = [this]() { pressCharKey(U'.', false); };
    r4->addWidget(dotBtn, 2);

    auto* enterBtn = makeUtilBtn(QStringLiteral("↵"), GboardKeyButton::Role::Accent);
    enterBtn->onTap = [this]() { pressNamedKey(keysym::Return); };
    r4->addWidget(enterBtn, 3);
    rows->addLayout(r4, 1);

    return page;
}

void TouchKeyboardWidget::syncActiveLayerPage()
{
    if (layerStack_ == nullptr) {
        return;
    }
    if (fnActive_) {
        layerStack_->setCurrentIndex(3);
    } else if (symbolsActive_) {
        layerStack_->setCurrentIndex(extendedSymbolsActive_ ? 2 : 1);
    } else {
        layerStack_->setCurrentIndex(0);
    }

    if (auto* fnBtn = static_cast<GboardKeyButton*>(fnButton_)) {
        fnBtn->setToggleActive(fnActive_);
    }
    if (auto* symBtn = static_cast<GboardKeyButton*>(symbolsButton_)) {
        symBtn->setToggleActive(symbolsActive_);
    }
}

void TouchKeyboardWidget::updateModifierStyles()
{
    for (auto it = modButtons_.cbegin(); it != modButtons_.cend(); ++it) {
        const ModState st = modStates_.value(it.key(), ModState::Off);
        for (QPushButton* rawBtn : it.value()) {
            if (auto* btn = static_cast<GboardKeyButton*>(rawBtn)) {
                btn->setModVisual(st);
                if (it.key() == Modifier::Shift) {
                    btn->setKeyLabels(
                        st == ModState::Locked ? QStringLiteral("⇪") : QStringLiteral("⇧"));
                }
            }
        }
    }
}

void TouchKeyboardWidget::updateKeycapLabels()
{
    const bool shiftHeld = modifierState(Modifier::Shift) != ModState::Off;
    for (const CharKeyBinding& binding : letterKeys_) {
        if (auto* btn = static_cast<GboardKeyButton*>(binding.button)) {
            const QString& label = shiftHeld ? binding.shiftedLabel : binding.normalLabel;
            btn->setKeyLabels(label, label);
        }
    }
}

} // namespace duoguac
