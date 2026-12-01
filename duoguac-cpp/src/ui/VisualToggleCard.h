#pragma once

#include <QWidget>

class QLabel;

namespace duoguac {

/**
 * Touch-friendly dark settings card featuring a custom-painted visual
 * illustration of the setting/gesture on the left, title + description in the
 * middle, and a tactile pill toggle switch on the right.
 */
class VisualToggleCard : public QWidget {
    Q_OBJECT

public:
    enum class IconKind {
        TapOneFinger,
        TapTwoFingers,
        TwoFingerScroll,
        NaturalScroll,
        PointerAccel,
        SpeedBar,
        ScrollButtons,
        Haptics,
        KeyPreview,
        SpaceSlide,
        VoiceTypeKeys,
        VoiceTrailingSpace,
        VoiceLiveDraft,
        VoiceTwoPass,
        MagneticPrecision,
        PrecisionLoupe,
        SmartFollow,
        PredictiveEcho,
    };

    VisualToggleCard(
        IconKind icon,
        const QString& title,
        const QString& subtitle,
        bool checked = false,
        QWidget* parent = nullptr);

    [[nodiscard]] bool isChecked() const noexcept { return checked_; }
    void setChecked(bool checked);
    void toggle();

signals:
    void toggled(bool checked);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    class GlyphWidget;
    class PillSwitch;

    bool checked_ = false;
    bool pressed_ = false;
    GlyphWidget* glyph_ = nullptr;
    QLabel* titleLabel_ = nullptr;
    QLabel* subtitleLabel_ = nullptr;
    PillSwitch* switchWidget_ = nullptr;
};

} // namespace duoguac
