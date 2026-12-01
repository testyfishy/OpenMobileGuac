#include "ui/TrackpadWidget.h"

#include "ui/HapticFeedback.h"

#include <QElapsedTimer>
#include <QEvent>
#include <QEventPoint>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
#include <QSignalBlocker>
#include <QStringList>
#include <QTouchEvent>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace duoguac {

namespace {

constexpr qreal kTapSlopPx = 8.0;
constexpr qint64 kTapMaxMs = 300;
constexpr qreal kScrollStepPx = 28.0;

} // namespace

class TrackpadWidget::PadSurface : public QWidget {
public:
    explicit PadSurface(TrackpadWidget* owner, bool compact = false)
        : QWidget(owner)
        , owner_(owner)
        , compact_(compact)
    {
        setAttribute(Qt::WA_AcceptTouchEvents, true);
        setFocusPolicy(Qt::NoFocus);
        setMinimumHeight(compact_ ? 120 : 160);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.fillRect(rect(), QColor(18, 22, 29));

        const qreal inset = compact_ ? 2.0 : 4.0;
        const QRectF r = QRectF(rect()).adjusted(inset, inset, -inset, -inset);
        p.setPen(QPen(QColor(49, 58, 75), 1.5));
        p.setBrush(QColor(22, 27, 36));
        p.drawRoundedRect(r, 10.0, 10.0);

        p.setPen(QColor(110, 124, 148));
        QFont f = font();
        f.setPointSize(compact_ ? 9 : 10);
        p.setFont(f);

        const TrackpadSettings st = owner_->settings();
        QStringList hints;
        if (st.tapToLeftClick) {
            hints.append(compact_ ? QStringLiteral("1-tap Left") : QStringLiteral("1-finger tap = Left"));
        }
        if (st.twoFingerRightClick) {
            hints.append(compact_ ? QStringLiteral("2-tap Right") : QStringLiteral("2-finger tap = Right"));
        }
        if (st.twoFingerScroll) {
            hints.append(compact_ ? QStringLiteral("2-drag Scroll") : QStringLiteral("2-finger drag = Scroll"));
        }
        const QString subtitle = hints.isEmpty()
            ? QStringLiteral("1-finger move")
            : hints.join(QStringLiteral("  •  "));
        const QString hint = QStringLiteral("Trackpad\n%1").arg(subtitle);
        p.drawText(r.adjusted(10.0, 8.0, -10.0, -8.0), Qt::AlignCenter | Qt::TextWordWrap, hint);
    }

    bool event(QEvent* ev) override
    {
        switch (ev->type()) {
        case QEvent::TouchBegin:
        case QEvent::TouchUpdate:
        case QEvent::TouchEnd:
        case QEvent::TouchCancel:
            return handleTouch(static_cast<QTouchEvent*>(ev));
        default:
            break;
        }
        return QWidget::event(ev);
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (touchActive_) {
            return;
        }
        mouseDragging_ = true;
        mouseMoved_ = false;
        mousePressPos_ = event->position();
        lastMousePos_ = event->position();
        timer_.restart();
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (touchActive_ || !mouseDragging_) {
            return;
        }
        const QPointF cur = event->position();
        if (!mouseMoved_ && std::hypot(cur.x() - mousePressPos_.x(), cur.y() - mousePressPos_.y()) > kTapSlopPx) {
            mouseMoved_ = true;
        }
        if (mouseMoved_) {
            owner_->handleSurfacePointerDelta(cur - lastMousePos_);
        }
        lastMousePos_ = cur;
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (touchActive_ || !mouseDragging_) {
            return;
        }
        mouseDragging_ = false;
        if (!mouseMoved_ && timer_.elapsed() <= kTapMaxMs) {
            owner_->handleSurfaceTap(1);
        }
        event->accept();
    }

private:
    bool handleTouch(QTouchEvent* ev)
    {
        const auto& pts = ev->points();
        if (ev->type() == QEvent::TouchBegin) {
            touchActive_ = true;
            maxFingers_ = static_cast<int>(pts.size());
            moved_ = false;
            timer_.restart();
            if (!pts.isEmpty()) {
                anchorPos_ = centroid(pts);
                lastPos_ = anchorPos_;
            }
            ev->accept();
            return true;
        }

        if (ev->type() == QEvent::TouchUpdate) {
            maxFingers_ = std::max(maxFingers_, static_cast<int>(pts.size()));
            if (!pts.isEmpty()) {
                const QPointF cur = centroid(pts);
                if (!moved_ && std::hypot(cur.x() - anchorPos_.x(), cur.y() - anchorPos_.y()) > kTapSlopPx) {
                    moved_ = true;
                }
                if (moved_) {
                    const QPointF delta = cur - lastPos_;
                    if (pts.size() >= 2) {
                        owner_->handleSurfaceScrollDelta(delta.y());
                    } else {
                        owner_->handleSurfacePointerDelta(delta);
                    }
                }
                lastPos_ = cur;
            }
            ev->accept();
            return true;
        }

        if (ev->type() == QEvent::TouchEnd) {
            if (!moved_ && timer_.elapsed() <= kTapMaxMs && maxFingers_ >= 1) {
                owner_->handleSurfaceTap(std::min(maxFingers_, 2));
            }
            touchActive_ = false;
            ev->accept();
            return true;
        }

        if (ev->type() == QEvent::TouchCancel) {
            touchActive_ = false;
            ev->accept();
            return true;
        }
        return false;
    }

    static QPointF centroid(const QList<QEventPoint>& pts)
    {
        QPointF sum(0.0, 0.0);
        for (const QEventPoint& pt : pts) {
            sum += pt.position();
        }
        return sum / static_cast<qreal>(pts.size());
    }

    TrackpadWidget* owner_ = nullptr;
    bool compact_ = false;
    QElapsedTimer timer_;
    bool touchActive_ = false;
    bool moved_ = false;
    int maxFingers_ = 0;
    QPointF anchorPos_;
    QPointF lastPos_;

    bool mouseDragging_ = false;
    bool mouseMoved_ = false;
    QPointF mousePressPos_;
    QPointF lastMousePos_;
};

TrackpadWidget::TrackpadWidget(QWidget* parent, bool compact)
    : QWidget(parent)
{
    setStyleSheet(QStringLiteral(
        "QSlider::groove:horizontal { height: 8px; background: #2a3345; border-radius: 4px; }"
        "QSlider::handle:horizontal { background: #3b82f6; border: 2px solid #93c5fd; width: 26px; height: 26px; margin: -9px 0; border-radius: 13px; }"));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(compact ? 2 : 6, 4, compact ? 2 : 6, 6);
    root->setSpacing(6);

    surface_ = new PadSurface(this, compact);
    root->addWidget(surface_, 1);

    const int primaryHeight = compact ? 48 : 56;
    const int secondaryHeight = compact ? 40 : 44;
    const QString primaryFontStyle = compact
        ? QStringLiteral("padding: 2px 4px; font-size: 13px;")
        : QStringLiteral("font-size: 14px;");

    auto* btnRow1 = new QHBoxLayout();
    btnRow1->setSpacing(5);

    auto makeHoldButton = [&](const QString& label, int buttonBit) {
        auto* btn = new QPushButton(label, this);
        btn->setFocusPolicy(Qt::NoFocus);
        btn->setMinimumWidth(0);
        btn->setMinimumHeight(primaryHeight);
        btn->setStyleSheet(primaryFontStyle);
        connect(btn, &QPushButton::pressed, this, [this, buttonBit]() {
            HapticFeedback::instance().trigger(HapticStrength::Light);
            emit mouseButtonChanged(buttonBit, true);
        });
        connect(btn, &QPushButton::released, this, [this, buttonBit]() {
            emit mouseButtonChanged(buttonBit, false);
        });
        return btn;
    };

    btnRow1->addWidget(makeHoldButton(QStringLiteral("Left"), 1), 3);

    dragLockButton_ = new QPushButton(
        compact ? QStringLiteral("Drag") : QStringLiteral("Drag Lock"),
        this);
    dragLockButton_->setFocusPolicy(Qt::NoFocus);
    dragLockButton_->setCheckable(true);
    dragLockButton_->setMinimumWidth(0);
    dragLockButton_->setMinimumHeight(primaryHeight);
    dragLockButton_->setStyleSheet(primaryFontStyle);
    connect(dragLockButton_, &QPushButton::toggled, this, [this](bool checked) {
        setDragLocked(checked);
    });
    btnRow1->addWidget(dragLockButton_, 2);

    btnRow1->addWidget(
        makeHoldButton(compact ? QStringLiteral("Mid") : QStringLiteral("Middle"), 2),
        compact ? 2 : 1);
    btnRow1->addWidget(makeHoldButton(QStringLiteral("Right"), 4), 3);

    loupeButton_ = new QPushButton(QStringLiteral("🔍"), this);
    loupeButton_->setObjectName(QStringLiteral("trackpadLoupeButton"));
    loupeButton_->setToolTip(QStringLiteral("Toggle 3x Precision Loupe"));
    loupeButton_->setFocusPolicy(Qt::NoFocus);
    loupeButton_->setCheckable(true);
    loupeButton_->setMinimumWidth(0);
    loupeButton_->setMinimumHeight(primaryHeight);
    loupeButton_->setStyleSheet(primaryFontStyle);
    connect(loupeButton_, &QPushButton::toggled, this, [this](bool checked) {
        HapticFeedback::instance().trigger(HapticStrength::Light);
        setLoupeActive(checked);
    });
    btnRow1->addWidget(loupeButton_, compact ? 2 : 1);
    root->addLayout(btnRow1);

    // Optional auxiliary bar (Scroll buttons and/or Speed slider — hidden by default,
    // toggled via Settings -> Trackpad).
    auxRowWidget_ = new QWidget(this);
    auxRowWidget_->setObjectName(QStringLiteral("trackpadAuxRow"));
    auto* btnRow2 = new QHBoxLayout(auxRowWidget_);
    btnRow2->setContentsMargins(0, 0, 0, 0);
    btnRow2->setSpacing(5);

    scrUpButton_ = new QPushButton(QStringLiteral("Scr ↑"), auxRowWidget_);
    scrUpButton_->setObjectName(QStringLiteral("trackpadScrollUpButton"));
    scrUpButton_->setFocusPolicy(Qt::NoFocus);
    scrUpButton_->setMinimumWidth(0);
    scrUpButton_->setMinimumHeight(secondaryHeight);
    connect(scrUpButton_, &QPushButton::clicked, this, [this]() { emit wheelScroll(1); });
    btnRow2->addWidget(scrUpButton_, 1);

    scrDnButton_ = new QPushButton(QStringLiteral("Scr ↓"), auxRowWidget_);
    scrDnButton_->setObjectName(QStringLiteral("trackpadScrollDownButton"));
    scrDnButton_->setFocusPolicy(Qt::NoFocus);
    scrDnButton_->setMinimumWidth(0);
    scrDnButton_->setMinimumHeight(secondaryHeight);
    connect(scrDnButton_, &QPushButton::clicked, this, [this]() { emit wheelScroll(-1); });
    btnRow2->addWidget(scrDnButton_, 1);

    speedLabel_ = new QLabel(QStringLiteral("Speed"), auxRowWidget_);
    btnRow2->addWidget(speedLabel_);

    speedSlider_ = new QSlider(Qt::Horizontal, auxRowWidget_);
    speedSlider_->setObjectName(QStringLiteral("trackpadSpeedSlider"));
    speedSlider_->setFocusPolicy(Qt::NoFocus);
    speedSlider_->setMinimumWidth(60);
    speedSlider_->setMinimumHeight(secondaryHeight);
    speedSlider_->setRange(5, 30);
    speedSlider_->setValue(14);
    btnRow2->addWidget(speedSlider_, 2);

    speedValueLabel_ = new QLabel(QStringLiteral("1.4x"), auxRowWidget_);
    speedValueLabel_->setMinimumWidth(34);
    speedValueLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    btnRow2->addWidget(speedValueLabel_);

    connect(speedSlider_, &QSlider::valueChanged, this, [this](int val) {
        const qreal next = std::clamp(static_cast<qreal>(val) / 10.0, 0.5, 3.0);
        if (std::abs(settings_.sensitivity - next) < 1e-6) {
            return;
        }
        settings_.sensitivity = next;
        if (speedValueLabel_ != nullptr) {
            speedValueLabel_->setText(QString::number(settings_.sensitivity, 'f', 1) + QLatin1Char('x'));
        }
        emit sensitivityChanged(settings_.sensitivity);
    });

    root->addWidget(auxRowWidget_);
    syncAuxBarVisibility();
}

void TrackpadWidget::applySettings(const TrackpadSettings& settings)
{
    settings_ = settings;
    settings_.sensitivity = std::clamp(settings_.sensitivity, 0.5, 3.0);

    if (speedSlider_ != nullptr) {
        const QSignalBlocker blocker(speedSlider_);
        speedSlider_->setValue(static_cast<int>(std::round(settings_.sensitivity * 10.0)));
    }
    if (speedValueLabel_ != nullptr) {
        speedValueLabel_->setText(QString::number(settings_.sensitivity, 'f', 1) + QLatin1Char('x'));
    }

    syncAuxBarVisibility();
    if (surface_ != nullptr) {
        surface_->update();
    }
}

void TrackpadWidget::setSensitivity(qreal sensitivity)
{
    const qreal clamped = std::clamp(sensitivity, 0.5, 3.0);
    settings_.sensitivity = clamped;
    if (speedSlider_ != nullptr) {
        const QSignalBlocker blocker(speedSlider_);
        speedSlider_->setValue(static_cast<int>(std::round(clamped * 10.0)));
    }
    if (speedValueLabel_ != nullptr) {
        speedValueLabel_->setText(QString::number(clamped, 'f', 1) + QLatin1Char('x'));
    }
}

void TrackpadWidget::setDragLocked(bool locked)
{
    if (dragLocked_ == locked) {
        return;
    }
    dragLocked_ = locked;
    if (dragLockButton_ != nullptr && dragLockButton_->isChecked() != locked) {
        dragLockButton_->setChecked(locked);
    }
    emit mouseButtonChanged(1, dragLocked_);
}

void TrackpadWidget::setCursorClass(CursorClassifier::CursorClass cursorClass) noexcept
{
    cursorClass_ = cursorClass;
}

void TrackpadWidget::setLoupeActive(bool active)
{
    if (loupeActive_ == active) {
        return;
    }
    loupeActive_ = active;
    if (loupeButton_ != nullptr && loupeButton_->isChecked() != active) {
        const QSignalBlocker blocker(loupeButton_);
        loupeButton_->setChecked(active);
    }
    emit loupeToggled(loupeActive_);
}

bool TrackpadWidget::isSpeedBarVisible() const noexcept
{
    return settings_.showSpeedBar;
}

bool TrackpadWidget::areScrollButtonsVisible() const noexcept
{
    return settings_.showScrollButtons;
}

void TrackpadWidget::syncAuxBarVisibility()
{
    const bool showScroll = settings_.showScrollButtons;
    const bool showSpeed = settings_.showSpeedBar;
    if (scrUpButton_ != nullptr) {
        scrUpButton_->setVisible(showScroll);
    }
    if (scrDnButton_ != nullptr) {
        scrDnButton_->setVisible(showScroll);
    }
    if (speedLabel_ != nullptr) {
        speedLabel_->setVisible(showSpeed);
    }
    if (speedSlider_ != nullptr) {
        speedSlider_->setVisible(showSpeed);
    }
    if (speedValueLabel_ != nullptr) {
        speedValueLabel_->setVisible(showSpeed);
    }
    if (auxRowWidget_ != nullptr) {
        auxRowWidget_->setVisible(showScroll || showSpeed);
    }
}

QPointF TrackpadWidget::scaleRelativeDelta(const QPointF& rawDelta) const noexcept
{
    const qreal dist = std::hypot(rawDelta.x(), rawDelta.y());
    const qreal magnetic = settings_.magneticPrecision
        ? static_cast<qreal>(CursorClassifier::magneticGain(cursorClass_, static_cast<double>(dist)))
        : 1.0;

    if (!settings_.pointerAcceleration) {
        const qreal factor = settings_.sensitivity * magnetic;
        return QPointF(rawDelta.x() * factor, rawDelta.y() * factor);
    }
    const qreal accel = 1.0 + std::min(1.5, dist / 24.0);
    const qreal factor = settings_.sensitivity * accel * magnetic;
    return QPointF(rawDelta.x() * factor, rawDelta.y() * factor);
}

void TrackpadWidget::triggerTapGesture(int fingerCount)
{
    handleSurfaceTap(fingerCount);
}

void TrackpadWidget::triggerScrollDelta(qreal dy)
{
    handleSurfaceScrollDelta(dy);
}

void TrackpadWidget::handleSurfacePointerDelta(const QPointF& rawDelta)
{
    const QPointF scaled = scaleRelativeDelta(rawDelta);
    emit relativeMove(scaled.x(), scaled.y());
}

void TrackpadWidget::handleSurfaceTap(int fingerCount)
{
    if (fingerCount >= 2) {
        if (!settings_.twoFingerRightClick) {
            return;
        }
        HapticFeedback::instance().trigger(HapticStrength::Light);
        emit mouseClick(4);
        return;
    }
    if (dragLocked_) {
        setDragLocked(false);
        return;
    }
    if (!settings_.tapToLeftClick) {
        return;
    }
    HapticFeedback::instance().trigger(HapticStrength::Light);
    emit mouseClick(1);
}

void TrackpadWidget::handleSurfaceScrollDelta(qreal dy)
{
    if (!settings_.twoFingerScroll) {
        return;
    }
    const qreal signedDy = settings_.naturalScroll ? -dy : dy;
    scrollAccum_ += signedDy;
    const int steps = static_cast<int>(scrollAccum_ / kScrollStepPx);
    if (steps != 0) {
        scrollAccum_ -= static_cast<qreal>(steps) * kScrollStepPx;
        emit wheelScroll(steps);
    }
}

} // namespace duoguac
