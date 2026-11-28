#include "ui/TrackpadWidget.h"

#include <QElapsedTimer>
#include <QEvent>
#include <QEventPoint>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPen>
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
        setMinimumHeight(compact_ ? 110 : 140);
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
        const QString hint = compact_
            ? QStringLiteral("Trackpad\n1-finger move/tap • 2-finger tap/scroll")
            : QStringLiteral("Trackpad\n1-finger move / tap=Left   •   2-finger tap=Right / drag=Scroll");
        p.drawText(r.adjusted(8.0, 8.0, -8.0, -8.0), Qt::AlignCenter | Qt::TextWordWrap, hint);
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

    const int primaryHeight = compact ? 44 : 52;
    const int secondaryHeight = compact ? 38 : 44;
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
    root->addLayout(btnRow1);

    auto* btnRow2 = new QHBoxLayout();
    btnRow2->setSpacing(5);

    auto* scrUp = new QPushButton(QStringLiteral("Scr ↑"), this);
    scrUp->setFocusPolicy(Qt::NoFocus);
    scrUp->setMinimumWidth(0);
    scrUp->setMinimumHeight(secondaryHeight);
    connect(scrUp, &QPushButton::clicked, this, [this]() { emit wheelScroll(1); });
    btnRow2->addWidget(scrUp, 1);

    auto* scrDn = new QPushButton(QStringLiteral("Scr ↓"), this);
    scrDn->setFocusPolicy(Qt::NoFocus);
    scrDn->setMinimumWidth(0);
    scrDn->setMinimumHeight(secondaryHeight);
    connect(scrDn, &QPushButton::clicked, this, [this]() { emit wheelScroll(-1); });
    btnRow2->addWidget(scrDn, 1);

    auto* speedLbl = new QLabel(QStringLiteral("Speed"), this);
    btnRow2->addWidget(speedLbl);

    speedSlider_ = new QSlider(Qt::Horizontal, this);
    speedSlider_->setFocusPolicy(Qt::NoFocus);
    speedSlider_->setMinimumWidth(60);
    speedSlider_->setMinimumHeight(secondaryHeight);
    speedSlider_->setRange(5, 30);
    speedSlider_->setValue(14);
    btnRow2->addWidget(speedSlider_, 2);

    speedValueLabel_ = new QLabel(QStringLiteral("1.4x"), this);
    speedValueLabel_->setMinimumWidth(34);
    speedValueLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    btnRow2->addWidget(speedValueLabel_);

    connect(speedSlider_, &QSlider::valueChanged, this, [this](int val) {
        sensitivity_ = static_cast<qreal>(val) / 10.0;
        if (speedValueLabel_ != nullptr) {
            speedValueLabel_->setText(QString::number(sensitivity_, 'f', 1) + QLatin1Char('x'));
        }
    });

    root->addLayout(btnRow2);
}

void TrackpadWidget::setSensitivity(qreal sensitivity)
{
    sensitivity_ = std::clamp(sensitivity, 0.5, 3.0);
    if (speedSlider_ != nullptr) {
        speedSlider_->setValue(static_cast<int>(std::round(sensitivity_ * 10.0)));
    }
    if (speedValueLabel_ != nullptr) {
        speedValueLabel_->setText(QString::number(sensitivity_, 'f', 1) + QLatin1Char('x'));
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

QPointF TrackpadWidget::scaleRelativeDelta(const QPointF& rawDelta) const noexcept
{
    const qreal dist = std::hypot(rawDelta.x(), rawDelta.y());
    const qreal accel = 1.0 + std::min(1.5, dist / 24.0);
    const qreal factor = sensitivity_ * accel;
    return QPointF(rawDelta.x() * factor, rawDelta.y() * factor);
}

void TrackpadWidget::handleSurfacePointerDelta(const QPointF& rawDelta)
{
    const QPointF scaled = scaleRelativeDelta(rawDelta);
    emit relativeMove(scaled.x(), scaled.y());
}

void TrackpadWidget::handleSurfaceTap(int fingerCount)
{
    if (fingerCount >= 2) {
        emit mouseClick(4);
        return;
    }
    if (dragLocked_) {
        setDragLocked(false);
        return;
    }
    emit mouseClick(1);
}

void TrackpadWidget::handleSurfaceScrollDelta(qreal dy)
{
    scrollAccum_ += dy;
    const int steps = static_cast<int>(scrollAccum_ / kScrollStepPx);
    if (steps != 0) {
        scrollAccum_ -= static_cast<qreal>(steps) * kScrollStepPx;
        emit wheelScroll(steps);
    }
}

} // namespace duoguac
