#include "ui/VisualToggleCard.h"

#include "ui/HapticFeedback.h"

#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QVBoxLayout>

namespace duoguac {

class VisualToggleCard::GlyphWidget final : public QWidget {
public:
    explicit GlyphWidget(IconKind kind, QWidget* parent = nullptr)
        : QWidget(parent)
        , kind_(kind)
    {
        setFixedSize(84, 54);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
    }

    void setActive(bool active)
    {
        if (active_ == active) {
            return;
        }
        active_ = active;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF box = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);
        const QColor bg = active_ ? QColor(24, 33, 49) : QColor(22, 26, 34);
        const QColor border = active_ ? QColor(62, 102, 168) : QColor(47, 56, 72);
        const QColor accent = active_ ? QColor(74, 152, 255) : QColor(115, 130, 154);
        const QColor accentSoft = active_ ? QColor(74, 152, 255, 70) : QColor(115, 130, 154, 45);
        const QColor fg = active_ ? QColor(235, 243, 255) : QColor(154, 166, 186);

        p.setPen(QPen(border, 1.4));
        p.setBrush(bg);
        p.drawRoundedRect(box, 8.0, 8.0);

        auto drawTouchDot = [&](const QPointF& c, bool withRipple) {
            if (withRipple) {
                p.setPen(QPen(accent, 1.3));
                p.setBrush(accentSoft);
                p.drawEllipse(c, 10.0, 10.0);
            }
            p.setPen(Qt::NoPen);
            p.setBrush(fg);
            p.drawEllipse(c, 4.4, 4.4);
        };

        auto drawBadge = [&](const QRectF& r, const QString& text) {
            p.setPen(Qt::NoPen);
            p.setBrush(accent);
            p.drawRoundedRect(r, 4.0, 4.0);
            QFont f = font();
            f.setPixelSize(10);
            f.setBold(true);
            p.setFont(f);
            p.setPen(QColor(255, 255, 255));
            p.drawText(r, Qt::AlignCenter, text);
        };

        switch (kind_) {
        case IconKind::TapOneFinger: {
            drawTouchDot(QPointF(30.0, 28.0), true);
            drawBadge(QRectF(52.0, 17.0, 22.0, 20.0), QStringLiteral("L"));
            break;
        }
        case IconKind::TapTwoFingers: {
            drawTouchDot(QPointF(21.0, 29.0), true);
            drawTouchDot(QPointF(41.0, 25.0), true);
            drawBadge(QRectF(56.0, 17.0, 20.0, 20.0), QStringLiteral("R"));
            break;
        }
        case IconKind::TwoFingerScroll: {
            drawTouchDot(QPointF(22.0, 27.0), false);
            drawTouchDot(QPointF(36.0, 27.0), false);
            p.setPen(QPen(accent, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            // Up/down scroll arrow on right
            p.drawLine(QPointF(58.0, 14.0), QPointF(58.0, 40.0));
            p.drawLine(QPointF(53.0, 19.0), QPointF(58.0, 14.0));
            p.drawLine(QPointF(63.0, 19.0), QPointF(58.0, 14.0));
            p.drawLine(QPointF(53.0, 35.0), QPointF(58.0, 40.0));
            p.drawLine(QPointF(63.0, 35.0), QPointF(58.0, 40.0));
            break;
        }
        case IconKind::NaturalScroll: {
            // Left: page lines moving with finger direction
            p.setPen(QPen(fg, 1.8, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(14.0, 18.0), QPointF(34.0, 18.0));
            p.drawLine(QPointF(14.0, 27.0), QPointF(38.0, 27.0));
            p.drawLine(QPointF(14.0, 36.0), QPointF(30.0, 36.0));
            // Right: upward arrow if natural, opposing pair if standard
            p.setPen(QPen(accent, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawLine(QPointF(58.0, 38.0), QPointF(58.0, 15.0));
            p.drawLine(QPointF(52.0, 21.0), QPointF(58.0, 15.0));
            p.drawLine(QPointF(64.0, 21.0), QPointF(58.0, 15.0));
            drawTouchDot(QPointF(58.0, 38.0), false);
            break;
        }
        case IconKind::PointerAccel: {
            // Dashed linear baseline
            p.setPen(QPen(border.lighter(135), 1.3, Qt::DashLine));
            p.drawLine(QPointF(14.0, 42.0), QPointF(70.0, 14.0));
            // Curved acceleration profile
            QPainterPath path;
            path.moveTo(14.0, 42.0);
            path.quadTo(48.0, 39.0, 70.0, 11.0);
            p.setPen(QPen(accent, 2.3, Qt::SolidLine, Qt::RoundCap));
            p.setBrush(Qt::NoBrush);
            p.drawPath(path);
            p.setPen(Qt::NoPen);
            p.setBrush(fg);
            p.drawEllipse(QPointF(70.0, 11.0), 3.2, 3.2);
            break;
        }
        case IconKind::SpeedBar: {
            // Mini trackpad body
            p.setPen(QPen(border.lighter(120), 1.2));
            p.setBrush(QColor(17, 21, 29));
            p.drawRoundedRect(QRectF(12.0, 8.0, 60.0, 24.0), 4.0, 4.0);
            // Highlighted bottom slider bar
            p.setPen(QPen(accent, 3.0, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(14.0, 42.0), QPointF(70.0, 42.0));
            p.setPen(QPen(fg, 1.4));
            p.setBrush(accent);
            p.drawEllipse(QPointF(46.0, 42.0), 5.5, 5.5);
            break;
        }
        case IconKind::ScrollButtons: {
            // Mini trackpad body
            p.setPen(QPen(border.lighter(120), 1.2));
            p.setBrush(QColor(17, 21, 29));
            p.drawRoundedRect(QRectF(12.0, 8.0, 60.0, 21.0), 4.0, 4.0);
            // Highlighted Scr ↑ / Scr ↓ buttons below
            drawBadge(QRectF(12.0, 33.0, 28.0, 15.0), QStringLiteral("↑"));
            drawBadge(QRectF(44.0, 33.0, 28.0, 15.0), QStringLiteral("↓"));
            break;
        }
        case IconKind::Haptics: {
            // Keycap in middle
            p.setPen(QPen(fg, 1.4));
            p.setBrush(QColor(48, 54, 66));
            p.drawRoundedRect(QRectF(28.0, 14.0, 28.0, 26.0), 5.0, 5.0);
            // Vibration arcs left & right
            p.setPen(QPen(accent, 2.0, Qt::SolidLine, Qt::RoundCap));
            p.setBrush(Qt::NoBrush);
            p.drawArc(QRectF(15.0, 16.0, 14.0, 22.0), 125 * 16, 110 * 16);
            p.drawArc(QRectF(55.0, 16.0, 14.0, 22.0), -55 * 16, 110 * 16);
            p.drawArc(QRectF(9.0, 12.0, 18.0, 30.0), 130 * 16, 100 * 16);
            p.drawArc(QRectF(57.0, 12.0, 18.0, 30.0), -50 * 16, 100 * 16);
            break;
        }
        case IconKind::KeyPreview: {
            // Base keycap
            p.setPen(QPen(border.lighter(130), 1.2));
            p.setBrush(QColor(46, 51, 61));
            p.drawRoundedRect(QRectF(31.0, 31.0, 22.0, 16.0), 4.0, 4.0);
            // Floating popup bubble above
            drawBadge(QRectF(27.0, 7.0, 30.0, 21.0), QStringLiteral("A"));
            break;
        }
        case IconKind::SpaceSlide: {
            // Wide spacebar
            p.setPen(QPen(border.lighter(125), 1.3));
            p.setBrush(QColor(44, 50, 62));
            p.drawRoundedRect(QRectF(10.0, 15.0, 64.0, 24.0), 6.0, 6.0);
            // Left / right slide arrows + dot
            p.setPen(QPen(accent, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawLine(QPointF(20.0, 27.0), QPointF(64.0, 27.0));
            p.drawLine(QPointF(25.0, 22.0), QPointF(20.0, 27.0));
            p.drawLine(QPointF(25.0, 32.0), QPointF(20.0, 27.0));
            p.drawLine(QPointF(59.0, 22.0), QPointF(64.0, 27.0));
            p.drawLine(QPointF(59.0, 32.0), QPointF(64.0, 27.0));
            p.setPen(Qt::NoPen);
            p.setBrush(fg);
            p.drawEllipse(QPointF(42.0, 27.0), 3.6, 3.6);
            break;
        }
        case IconKind::VoiceTypeKeys: {
            // Mic capsule on left
            p.setPen(QPen(fg, 1.6));
            p.setBrush(accentSoft);
            p.drawRoundedRect(QRectF(14.0, 12.0, 12.0, 20.0), 6.0, 6.0);
            p.drawArc(QRectF(10.0, 16.0, 20.0, 20.0), 200 * 16, 140 * 16);
            p.drawLine(QPointF(20.0, 36.0), QPointF(20.0, 42.0));
            // Arrow
            p.setPen(QPen(accent, 1.8, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(33.0, 27.0), QPointF(44.0, 27.0));
            p.drawLine(QPointF(40.0, 23.0), QPointF(44.0, 27.0));
            p.drawLine(QPointF(40.0, 31.0), QPointF(44.0, 27.0));
            // Key/paste badge on right
            drawBadge(QRectF(49.0, 16.0, 25.0, 22.0), active_ ? QStringLiteral("Paste") : QStringLiteral("Aa"));
            break;
        }
        case IconKind::VoiceTrailingSpace: {
            QFont f = font();
            f.setPixelSize(13);
            f.setBold(true);
            p.setFont(f);
            p.setPen(fg);
            p.drawText(QRectF(12.0, 14.0, 34.0, 26.0), Qt::AlignCenter, QStringLiteral("Hi"));
            drawBadge(QRectF(48.0, 16.0, 24.0, 22.0), QStringLiteral("␣"));
            break;
        }
        case IconKind::VoiceLiveDraft: {
            // Live pulse dot + wavy audio bars + streaming text lines
            p.setPen(Qt::NoPen);
            p.setBrush(active_ ? QColor(239, 83, 80) : accent);
            p.drawEllipse(QPointF(16.0, 17.0), 4.0, 4.0);
            p.setPen(QPen(accent, 2.0, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(12.0, 34.0), QPointF(12.0, 38.0));
            p.drawLine(QPointF(17.0, 29.0), QPointF(17.0, 42.0));
            p.drawLine(QPointF(22.0, 32.0), QPointF(22.0, 39.0));
            // Streaming draft text lines
            p.setPen(QPen(fg, 2.0, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(32.0, 17.0), QPointF(70.0, 17.0));
            p.drawLine(QPointF(32.0, 27.0), QPointF(64.0, 27.0));
            p.setPen(QPen(accent, 2.0, Qt::DashLine, Qt::RoundCap));
            p.drawLine(QPointF(32.0, 37.0), QPointF(58.0, 37.0));
            break;
        }
        case IconKind::VoiceTwoPass: {
            // Pass 1 (Fast) -> Pass 2 (Polish)
            p.setPen(QPen(border.lighter(135), 1.3));
            p.setBrush(QColor(34, 41, 54));
            p.drawRoundedRect(QRectF(10.0, 16.0, 22.0, 22.0), 5.0, 5.0);
            QFont f = font();
            f.setPixelSize(10);
            f.setBold(true);
            p.setFont(f);
            p.setPen(fg);
            p.drawText(QRectF(10.0, 16.0, 22.0, 22.0), Qt::AlignCenter, QStringLiteral("1"));
            p.setPen(QPen(accent, 1.8, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(36.0, 27.0), QPointF(46.0, 27.0));
            p.drawLine(QPointF(42.0, 23.0), QPointF(46.0, 27.0));
            p.drawLine(QPointF(42.0, 31.0), QPointF(46.0, 27.0));
            drawBadge(QRectF(50.0, 15.0, 24.0, 24.0), QStringLiteral("2★"));
            break;
        }
        case IconKind::MagneticPrecision: {
            // Double-arrow resize handle with concentric precision ring
            p.setPen(QPen(accent, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.setBrush(accentSoft);
            p.drawEllipse(QPointF(42.0, 27.0), 16.0, 16.0);
            p.setPen(QPen(fg, 2.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.drawLine(QPointF(22.0, 27.0), QPointF(62.0, 27.0));
            p.drawLine(QPointF(27.0, 22.0), QPointF(22.0, 27.0));
            p.drawLine(QPointF(27.0, 32.0), QPointF(22.0, 27.0));
            p.drawLine(QPointF(57.0, 22.0), QPointF(62.0, 27.0));
            p.drawLine(QPointF(57.0, 32.0), QPointF(62.0, 27.0));
            break;
        }
        case IconKind::PrecisionLoupe: {
            // Magnifier circle + 3x crosshair
            p.setPen(QPen(accent, 2.2));
            p.setBrush(accentSoft);
            p.drawEllipse(QPointF(36.0, 24.0), 13.0, 13.0);
            p.setPen(QPen(fg, 1.5, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(30.0, 24.0), QPointF(42.0, 24.0));
            p.drawLine(QPointF(36.0, 18.0), QPointF(36.0, 30.0));
            p.setPen(QPen(accent, 2.8, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(46.0, 34.0), QPointF(58.0, 44.0));
            drawBadge(QRectF(56.0, 10.0, 20.0, 16.0), QStringLiteral("3x"));
            break;
        }
        case IconKind::SmartFollow: {
            // Viewport frame + caret focus box
            p.setPen(QPen(border.lighter(135), 1.4));
            p.setBrush(QColor(17, 21, 29));
            p.drawRoundedRect(QRectF(12.0, 10.0, 60.0, 34.0), 5.0, 5.0);
            p.setPen(QPen(accent, 1.8));
            p.setBrush(accentSoft);
            p.drawRoundedRect(QRectF(36.0, 18.0, 24.0, 16.0), 4.0, 4.0);
            p.setPen(QPen(fg, 2.0, Qt::SolidLine, Qt::RoundCap));
            p.drawLine(QPointF(48.0, 21.0), QPointF(48.0, 31.0));
            break;
        }
        case IconKind::PredictiveEcho: {
            // Translucent fast-typing echo pill
            p.setPen(QPen(accent, 1.6));
            p.setBrush(accentSoft);
            p.drawRoundedRect(QRectF(14.0, 14.0, 56.0, 26.0), 8.0, 8.0);
            QFont f = font();
            f.setPixelSize(12);
            f.setBold(true);
            p.setFont(f);
            p.setPen(fg);
            p.drawText(QRectF(14.0, 14.0, 56.0, 26.0), Qt::AlignCenter, QStringLiteral("abc|"));
            break;
        }
        }
    }

private:
    IconKind kind_;
    bool active_ = false;
};

class VisualToggleCard::PillSwitch final : public QWidget {
public:
    explicit PillSwitch(QWidget* parent = nullptr)
        : QWidget(parent)
    {
        setFixedSize(54, 30);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
    }

    void setChecked(bool checked)
    {
        if (checked_ == checked) {
            return;
        }
        checked_ = checked;
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);

        const QRectF track = QRectF(rect()).adjusted(1.0, 1.0, -1.0, -1.0);
        p.setPen(QPen(checked_ ? QColor(124, 180, 255) : QColor(72, 85, 108), 1.4));
        p.setBrush(checked_ ? QColor(29, 111, 232) : QColor(42, 50, 66));
        p.drawRoundedRect(track, track.height() / 2.0, track.height() / 2.0);

        const qreal knobDia = track.height() - 6.0;
        const qreal knobX = checked_ ? (track.right() - knobDia - 3.0) : (track.left() + 3.0);
        const QRectF knob(knobX, track.top() + 3.0, knobDia, knobDia);
        p.setPen(Qt::NoPen);
        p.setBrush(checked_ ? QColor(255, 255, 255) : QColor(186, 198, 218));
        p.drawEllipse(knob);
    }

private:
    bool checked_ = false;
};

VisualToggleCard::VisualToggleCard(
    IconKind icon,
    const QString& title,
    const QString& subtitle,
    bool checked,
    QWidget* parent)
    : QWidget(parent)
    , checked_(checked)
{
    setFocusPolicy(Qt::NoFocus);
    setCursor(Qt::PointingHandCursor);
    setMinimumHeight(74);

    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(10, 10, 14, 10);
    row->setSpacing(12);

    glyph_ = new GlyphWidget(icon, this);
    glyph_->setActive(checked_);
    row->addWidget(glyph_, 0, Qt::AlignVCenter);

    auto* textCol = new QVBoxLayout();
    textCol->setContentsMargins(0, 0, 0, 0);
    textCol->setSpacing(2);

    titleLabel_ = new QLabel(title, this);
    titleLabel_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    titleLabel_->setStyleSheet(QStringLiteral(
        "background: transparent; color: #f1f3f4; font-size: 15px; font-weight: 700;"));
    textCol->addWidget(titleLabel_);

    subtitleLabel_ = new QLabel(subtitle, this);
    subtitleLabel_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    subtitleLabel_->setWordWrap(true);
    subtitleLabel_->setStyleSheet(QStringLiteral(
        "background: transparent; color: #95a8c4; font-size: 12px; font-weight: 500;"));
    textCol->addWidget(subtitleLabel_);

    row->addLayout(textCol, 1);

    switchWidget_ = new PillSwitch(this);
    switchWidget_->setChecked(checked_);
    row->addWidget(switchWidget_, 0, Qt::AlignVCenter);
}

void VisualToggleCard::setChecked(bool checked)
{
    if (checked_ == checked) {
        return;
    }
    checked_ = checked;
    if (glyph_ != nullptr) {
        glyph_->setActive(checked_);
    }
    if (switchWidget_ != nullptr) {
        switchWidget_->setChecked(checked_);
    }
    update();
    emit toggled(checked_);
}

void VisualToggleCard::toggle()
{
    setChecked(!checked_);
}

void VisualToggleCard::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        pressed_ = true;
        update();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void VisualToggleCard::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton && pressed_) {
        pressed_ = false;
        update();
        if (rect().contains(event->position().toPoint())) {
            HapticFeedback::instance().trigger(HapticStrength::Light);
            toggle();
        }
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void VisualToggleCard::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QRectF r = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    QColor fill = pressed_ ? QColor(36, 44, 59) : QColor(26, 32, 43);
    QColor border = checked_ ? QColor(59, 91, 143) : QColor(44, 53, 69);

    p.setPen(QPen(border, 1.2));
    p.setBrush(fill);
    p.drawRoundedRect(r, 10.0, 10.0);
}

} // namespace duoguac
