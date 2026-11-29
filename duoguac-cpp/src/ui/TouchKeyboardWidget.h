#pragma once

#include "core/GuacKeysyms.h"

#include <QMap>
#include <QPushButton>
#include <QVector>
#include <QWidget>

#include <cstdint>

class QLabel;
class QStackedWidget;

namespace duoguac {

/**
 * Mobile-centric Gboard-style touchscreen keyboard for DuoLinux's lower display.
 *
 * Features hardware LRA haptic feedback on press/long-press/repeat, floating key
 * preview bubble, long-press alternate characters (digits/symbols on letters),
 * ?123 and =/< symbol layers, Fn/desktop-shortcut layer, auto-repeating Backspace
 * and arrows, Spacebar horizontal cursor sliding, and sticky/locked modifiers.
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
    [[nodiscard]] bool isExtendedSymbolsActive() const noexcept { return extendedSymbolsActive_; }
    [[nodiscard]] bool isKeyPreviewEnabled() const noexcept { return keyPreviewEnabled_; }
    [[nodiscard]] bool isSpacebarSlideEnabled() const noexcept { return spacebarSlideEnabled_; }

    void tapModifier(Modifier mod);
    void setFnActive(bool active);
    void setSymbolsActive(bool active);
    void setExtendedSymbolsActive(bool active);
    void setKeyPreviewEnabled(bool enabled);
    void setSpacebarSlideEnabled(bool enabled);
    void syncHapticsIndicator();
    void releaseLockedModifiers();

    QVector<KeyEvent> pressCharKey(char32_t unshiftedChar, bool applyShift = true);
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
    };

    void buildUi();
    void buildLayerPages();
    QWidget* buildLettersPage();
    QWidget* buildSymbolsPage();
    QWidget* buildExtSymbolsPage();
    QWidget* buildFnPage();

    void updateModifierStyles();
    void updateKeycapLabels();
    void syncActiveLayerPage();
    void clearOneShotModifiers();

    void showKeyPreview(QWidget* keyWidget, const QString& text, bool isAlternate);
    void hideKeyPreview(QWidget* keyWidget);

    static uint32_t keysymForModifier(Modifier mod) noexcept;

    QMap<Modifier, ModState> modStates_;
    QMap<Modifier, QVector<QPushButton*>> modButtons_;
    QVector<CharKeyBinding> letterKeys_;

    QStackedWidget* layerStack_ = nullptr;
    QPushButton* fnButton_ = nullptr;
    QPushButton* symbolsButton_ = nullptr;
    QPushButton* hapticsButton_ = nullptr;
    QLabel* previewBubble_ = nullptr;
    QWidget* previewOwner_ = nullptr;

    bool compact_ = false;
    bool fnActive_ = false;
    bool symbolsActive_ = false;
    bool extendedSymbolsActive_ = false;
    bool keyPreviewEnabled_ = true;
    bool spacebarSlideEnabled_ = true;
};

} // namespace duoguac
