#pragma once

#include "core/GuacKeysyms.h"

#include <QMap>
#include <QPushButton>
#include <QVector>
#include <QWidget>

#include <cstdint>

namespace duoguac {

/**
 * Persistent touchscreen QWERTY keyboard for DuoLinux's lower display.
 *
 * Supports sticky/lockable modifiers (Off -> Once -> Locked -> Off),
 * Fn toggle (number row <-> F1..F12), live shifted keycaps, navigation keys,
 * and 1-tap desktop macros.
 */
class TouchKeyboardWidget : public QWidget {
    Q_OBJECT

public:
    enum class Modifier {
        Ctrl,
        Alt,
        Shift,
        Super,
        AltGr,
    };

    enum class ModState {
        Off,
        Once,
        Locked,
    };

    explicit TouchKeyboardWidget(QWidget* parent = nullptr, bool compact = false);

    [[nodiscard]] ModState modifierState(Modifier mod) const noexcept;
    [[nodiscard]] bool isFnActive() const noexcept { return fnActive_; }
    [[nodiscard]] bool isSymbolsActive() const noexcept { return symbolsActive_; }

    void tapModifier(Modifier mod);
    void setFnActive(bool active);
    void setSymbolsActive(bool active);
    void releaseLockedModifiers();

    QVector<KeyEvent> pressCharKey(char32_t unshiftedChar);
    QVector<KeyEvent> pressNamedKey(uint32_t keysym);
    QVector<KeyEvent> triggerCombo(
        bool ctrl,
        bool alt,
        bool shift,
        bool super,
        uint32_t baseKeysym,
        char32_t printableChar = 0);

signals:
    void keyEventsGenerated(const QVector<duoguac::KeyEvent>& events);

private:
    struct CharKeyBinding {
        QPushButton* button = nullptr;
        char32_t unshifted = 0;
        QString normalLabel;
        QString shiftedLabel;
        int row = 0;
    };

    struct NumFnBinding {
        QPushButton* button = nullptr;
        char32_t unshifted = 0;
        QString normalLabel;
        QString shiftedLabel;
        uint32_t fnKeysym = 0;
        QString fnLabel;
    };

    struct CompactKeyBinding {
        QPushButton* button = nullptr;
        char32_t normalChar = 0;
        QString normalLabel;
        QString shiftedLabel;
        char32_t symChar = 0;
        QString symLabel;
        uint32_t fnKeysym = 0;
        QString fnLabel;
    };

    void buildUi();
    void buildCompactUi();
    void applyKeyboardStyle();
    void updateModifierStyles();
    void updateKeycapLabels();
    void clearOneShotModifiers();
    QPushButton* makeKeyButton(const QString& text, const QString& role = {});

    static uint32_t keysymForModifier(Modifier mod) noexcept;

    QMap<Modifier, ModState> modStates_;
    QMap<Modifier, QVector<QPushButton*>> modButtons_;
    QVector<CharKeyBinding> charKeys_;
    QVector<NumFnBinding> numFnKeys_;
    QVector<CompactKeyBinding> compactKeys_;
    QPushButton* fnButton_ = nullptr;
    QPushButton* symbolsButton_ = nullptr;
    bool compact_ = false;
    bool fnActive_ = false;
    bool symbolsActive_ = false;
};

} // namespace duoguac
