#include "ui/TouchKeyboardWidget.h"

#include <QGridLayout>
#include <QHBoxLayout>
#include <QSizePolicy>
#include <QStyle>
#include <QVBoxLayout>

namespace duoguac {

namespace {

QString escapeButtonText(const QString& label)
{
    QString escaped = label;
    escaped.replace(QLatin1Char('&'), QStringLiteral("&&"));
    return escaped;
}

void applyToggleState(QPushButton* btn, bool active)
{
    if (btn == nullptr) {
        return;
    }
    btn->setProperty("modState", active ? QStringLiteral("locked") : QStringLiteral("off"));
    btn->style()->unpolish(btn);
    btn->style()->polish(btn);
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

    applyKeyboardStyle();
    if (compact_) {
        buildCompactUi();
    } else {
        buildUi();
    }
    updateModifierStyles();
    updateKeycapLabels();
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
    if (fnActive_ && symbolsActive_) {
        symbolsActive_ = false;
        applyToggleState(symbolsButton_, false);
    }
    applyToggleState(fnButton_, fnActive_);
    updateKeycapLabels();
}

void TouchKeyboardWidget::setSymbolsActive(bool active)
{
    if (symbolsActive_ == active) {
        return;
    }
    symbolsActive_ = active;
    if (symbolsActive_ && fnActive_) {
        fnActive_ = false;
        applyToggleState(fnButton_, false);
    }
    applyToggleState(symbolsButton_, symbolsActive_);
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

QVector<KeyEvent> TouchKeyboardWidget::pressCharKey(char32_t unshiftedChar)
{
    const bool shiftHeld = modifierState(Modifier::Shift) != ModState::Off;
    const bool shiftLocked = modifierState(Modifier::Shift) == ModState::Locked;
    const bool ctrlOnce = modifierState(Modifier::Ctrl) == ModState::Once;
    const bool altOnce = modifierState(Modifier::Alt) == ModState::Once;
    const bool superOnce = modifierState(Modifier::Super) == ModState::Once;
    const bool shiftOnce = modifierState(Modifier::Shift) == ModState::Once;
    const bool altGrOnce = modifierState(Modifier::AltGr) == ModState::Once;

    // Resolve final keysym respecting locked/one-shot Shift state without
    // re-pressing or releasing modifiers that are already Locked on the remote.
    char32_t resolvedChar = unshiftedChar;
    if (unshiftedChar >= U'a' && unshiftedChar <= U'z') {
        resolvedChar = shiftHeld
            ? static_cast<char32_t>(unshiftedChar - (U'a' - U'A'))
            : unshiftedChar;
    } else if (shiftHeld) {
        resolvedChar = shiftUsChar(unshiftedChar);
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

QPushButton* TouchKeyboardWidget::makeKeyButton(const QString& text, const QString& role)
{
    auto* btn = new QPushButton(escapeButtonText(text), this);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    btn->setMinimumWidth(0);
    btn->setMinimumHeight(compact_ ? 38 : 34);
    if (!role.isEmpty()) {
        btn->setProperty("keyRole", role);
    }
    return btn;
}

void TouchKeyboardWidget::applyKeyboardStyle()
{
    const QString keyFontSize = compact_ ? QStringLiteral("13px") : QStringLiteral("14px");
    const QString padRule = compact_ ? QStringLiteral("2px 1px") : QStringLiteral("2px 4px");
    setStyleSheet(QStringLiteral(
        "QWidget { background-color: #141820; }"
        "QPushButton {"
        "  background-color: #232936;"
        "  color: #e6ecf5;"
        "  border: 1px solid #323a4b;"
        "  border-radius: 6px;"
        "  font-size: %1;"
        "  font-weight: 600;"
        "  padding: %2;"
        "}"
        "QPushButton:pressed { background-color: #3a465e; }"
        "QPushButton[keyRole=\"util\"] { background-color: #1c222e; color: #b7c3d6; font-size: 12px; padding: 2px 2px; }"
        "QPushButton[keyRole=\"macro\"] { background-color: #243044; color: #9fc5ff; font-size: 11px; padding: 2px 2px; }"
        "QPushButton[modState=\"once\"] { background-color: #2b4c7e; border-color: #5b9bff; color: #ffffff; }"
        "QPushButton[modState=\"locked\"] { background-color: #1d6fe8; border-color: #93c5fd; color: #ffffff; }")
                      .arg(keyFontSize, padRule));
}

void TouchKeyboardWidget::buildUi()
{
    auto* rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(6, 4, 6, 6);
    rootLayout->setSpacing(4);

    // Row 0: Utility & quick combo bar
    auto* utilRow = new QHBoxLayout();
    utilRow->setSpacing(4);

    auto addNamedBtn = [&](QHBoxLayout* layout, const QString& label, uint32_t ks, const QString& role = QStringLiteral("util"), int stretch = 1) {
        QPushButton* btn = makeKeyButton(label, role);
        connect(btn, &QPushButton::clicked, this, [this, ks]() { pressNamedKey(ks); });
        layout->addWidget(btn, stretch);
        return btn;
    };

    addNamedBtn(utilRow, QStringLiteral("Esc"), keysym::Escape);

    fnButton_ = makeKeyButton(QStringLiteral("Fn"), QStringLiteral("util"));
    connect(fnButton_, &QPushButton::clicked, this, [this]() { setFnActive(!fnActive_); });
    utilRow->addWidget(fnButton_, 1);

    addNamedBtn(utilRow, QStringLiteral("Ins"), keysym::Insert);
    addNamedBtn(utilRow, QStringLiteral("Del"), keysym::Delete);
    addNamedBtn(utilRow, QStringLiteral("Home"), keysym::Home);
    addNamedBtn(utilRow, QStringLiteral("End"), keysym::End);
    addNamedBtn(utilRow, QStringLiteral("PgUp"), keysym::PageUp);
    addNamedBtn(utilRow, QStringLiteral("PgDn"), keysym::PageDown);
    addNamedBtn(utilRow, QStringLiteral("PrtSc"), keysym::Print);

    auto addMacroBtn = [&](const QString& label, bool ctrl, bool alt, bool shift, bool super, uint32_t ks) {
        QPushButton* btn = makeKeyButton(label, QStringLiteral("macro"));
        connect(btn, &QPushButton::clicked, this, [this, ctrl, alt, shift, super, ks]() {
            triggerCombo(ctrl, alt, shift, super, ks);
        });
        utilRow->addWidget(btn, 2);
    };

    addMacroBtn(QStringLiteral("C+A+Del"), true, true, false, false, keysym::Delete);
    addMacroBtn(QStringLiteral("Alt+Tab"), false, true, false, false, keysym::Tab);
    addMacroBtn(QStringLiteral("C+S+Esc"), true, false, true, false, keysym::Escape);
    rootLayout->addLayout(utilRow);

    auto addCharBtn = [&](QHBoxLayout* layout, char32_t ch, const QString& normal, const QString& shifted, int rowIdx, int stretch = 2) {
        QPushButton* btn = makeKeyButton(normal);
        connect(btn, &QPushButton::clicked, this, [this, ch]() { pressCharKey(ch); });
        layout->addWidget(btn, stretch);
        charKeys_.append({btn, ch, normal, shifted, rowIdx});
    };

    // Row 1: ` 1..0 - = Bksp (toggles 1..= <-> F1..F12 when Fn active)
    auto* row1 = new QHBoxLayout();
    row1->setSpacing(4);
    addCharBtn(row1, U'`', QStringLiteral("`"), QStringLiteral("~"), 1, 2);

    struct NumSpec {
        char32_t ch;
        const char* normal;
        const char* shifted;
        uint32_t fnKs;
        const char* fnLabel;
    };
    const NumSpec numSpecs[] = {
        {U'1', "1", "!", keysym::F1, "F1"},
        {U'2', "2", "@", keysym::F1 + 1, "F2"},
        {U'3', "3", "#", keysym::F1 + 2, "F3"},
        {U'4', "4", "$", keysym::F1 + 3, "F4"},
        {U'5', "5", "%", keysym::F1 + 4, "F5"},
        {U'6', "6", "^", keysym::F1 + 5, "F6"},
        {U'7', "7", "&", keysym::F1 + 6, "F7"},
        {U'8', "8", "*", keysym::F1 + 7, "F8"},
        {U'9', "9", "(", keysym::F1 + 8, "F9"},
        {U'0', "0", ")", keysym::F1 + 9, "F10"},
        {U'-', "-", "_", keysym::F1 + 10, "F11"},
        {U'=', "=", "+", keysym::F1 + 11, "F12"},
    };
    for (const auto& spec : numSpecs) {
        QPushButton* btn = makeKeyButton(QString::fromLatin1(spec.normal));
        const char32_t ch = spec.ch;
        const uint32_t fnKs = spec.fnKs;
        connect(btn, &QPushButton::clicked, this, [this, ch, fnKs]() {
            if (fnActive_) {
                pressNamedKey(fnKs);
                setFnActive(false);
            } else {
                pressCharKey(ch);
            }
        });
        row1->addWidget(btn, 2);
        numFnKeys_.append({
            btn,
            spec.ch,
            QString::fromLatin1(spec.normal),
            QString::fromLatin1(spec.shifted),
            spec.fnKs,
            QString::fromLatin1(spec.fnLabel),
        });
    }
    addNamedBtn(row1, QStringLiteral("Bksp"), keysym::BackSpace, QStringLiteral("util"), 3);
    rootLayout->addLayout(row1);

    // Row 2: Tab Q..P [ ] backslash
    auto* row2 = new QHBoxLayout();
    row2->setSpacing(4);
    addNamedBtn(row2, QStringLiteral("Tab"), keysym::Tab, QStringLiteral("util"), 3);
    for (const char* letters = "qwertyuiop"; *letters != '\0'; ++letters) {
        const char32_t ch = static_cast<char32_t>(*letters);
        const QString lower = QString(QChar(*letters));
        addCharBtn(row2, ch, lower, lower.toUpper(), 2, 2);
    }
    addCharBtn(row2, U'[', QStringLiteral("["), QStringLiteral("{"), 2, 2);
    addCharBtn(row2, U']', QStringLiteral("]"), QStringLiteral("}"), 2, 2);
    addCharBtn(row2, U'\\', QStringLiteral("\\"), QStringLiteral("|"), 2, 2);
    rootLayout->addLayout(row2);

    // Row 3: A..L ; ' Enter
    auto* row3 = new QHBoxLayout();
    row3->setSpacing(4);
    row3->addSpacing(14);
    for (const char* letters = "asdfghjkl"; *letters != '\0'; ++letters) {
        const char32_t ch = static_cast<char32_t>(*letters);
        const QString lower = QString(QChar(*letters));
        addCharBtn(row3, ch, lower, lower.toUpper(), 3, 2);
    }
    addCharBtn(row3, U';', QStringLiteral(";"), QStringLiteral(":"), 3, 2);
    addCharBtn(row3, U'\'', QStringLiteral("'"), QStringLiteral("\""), 3, 2);
    addNamedBtn(row3, QStringLiteral("Enter"), keysym::Return, QStringLiteral("util"), 4);
    rootLayout->addLayout(row3);

    auto addModBtn = [&](QHBoxLayout* layout, const QString& label, Modifier mod, int stretch) {
        QPushButton* btn = makeKeyButton(label, QStringLiteral("util"));
        connect(btn, &QPushButton::clicked, this, [this, mod]() { tapModifier(mod); });
        layout->addWidget(btn, stretch);
        modButtons_[mod].append(btn);
    };

    // Row 4: Shift Z..M , . / Up Shift
    auto* row4 = new QHBoxLayout();
    row4->setSpacing(4);
    addModBtn(row4, QStringLiteral("Shift"), Modifier::Shift, 3);
    for (const char* letters = "zxcvbnm"; *letters != '\0'; ++letters) {
        const char32_t ch = static_cast<char32_t>(*letters);
        const QString lower = QString(QChar(*letters));
        addCharBtn(row4, ch, lower, lower.toUpper(), 4, 2);
    }
    addCharBtn(row4, U',', QStringLiteral(","), QStringLiteral("<"), 4, 2);
    addCharBtn(row4, U'.', QStringLiteral("."), QStringLiteral(">"), 4, 2);
    addCharBtn(row4, U'/', QStringLiteral("/"), QStringLiteral("?"), 4, 2);
    addNamedBtn(row4, QStringLiteral("↑"), keysym::Up, QStringLiteral("util"), 2);
    addModBtn(row4, QStringLiteral("Shift"), Modifier::Shift, 3);
    rootLayout->addLayout(row4);

    // Row 5: Ctrl Super Alt Space AltGr Left Down Right
    auto* row5 = new QHBoxLayout();
    row5->setSpacing(4);
    addModBtn(row5, QStringLiteral("Ctrl"), Modifier::Ctrl, 2);
    addModBtn(row5, QStringLiteral("Win"), Modifier::Super, 2);
    addModBtn(row5, QStringLiteral("Alt"), Modifier::Alt, 2);
    addNamedBtn(row5, QStringLiteral("Space"), 0x20u, QString(), 8);
    addModBtn(row5, QStringLiteral("AltGr"), Modifier::AltGr, 2);
    addNamedBtn(row5, QStringLiteral("←"), keysym::Left, QStringLiteral("util"), 2);
    addNamedBtn(row5, QStringLiteral("↓"), keysym::Down, QStringLiteral("util"), 2);
    addNamedBtn(row5, QStringLiteral("→"), keysym::Right, QStringLiteral("util"), 2);
    rootLayout->addLayout(row5);
}

void TouchKeyboardWidget::buildCompactUi()
{
    auto* rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(2, 2, 2, 2);
    rootLayout->setSpacing(3);

    auto addNamedBtn = [&](QHBoxLayout* layout, const QString& label, uint32_t ks, const QString& role = QStringLiteral("util"), int stretch = 1) {
        QPushButton* btn = makeKeyButton(label, role);
        connect(btn, &QPushButton::clicked, this, [this, ks]() { pressNamedKey(ks); });
        layout->addWidget(btn, stretch);
        return btn;
    };
    auto addModBtn = [&](QHBoxLayout* layout, const QString& label, Modifier mod, int stretch) {
        QPushButton* btn = makeKeyButton(label, QStringLiteral("util"));
        connect(btn, &QPushButton::clicked, this, [this, mod]() { tapModifier(mod); });
        layout->addWidget(btn, stretch);
        modButtons_[mod].append(btn);
        return btn;
    };

    // Row 0: Sticky modifiers + layer switches + Esc/Tab
    auto* row0 = new QHBoxLayout();
    row0->setSpacing(3);
    addModBtn(row0, QStringLiteral("Ctrl"), Modifier::Ctrl, 1);
    addModBtn(row0, QStringLiteral("Alt"), Modifier::Alt, 1);
    addModBtn(row0, QStringLiteral("Win"), Modifier::Super, 1);

    symbolsButton_ = makeKeyButton(QStringLiteral("123"), QStringLiteral("util"));
    connect(symbolsButton_, &QPushButton::clicked, this, [this]() { setSymbolsActive(!symbolsActive_); });
    row0->addWidget(symbolsButton_, 1);

    fnButton_ = makeKeyButton(QStringLiteral("Fn"), QStringLiteral("util"));
    connect(fnButton_, &QPushButton::clicked, this, [this]() { setFnActive(!fnActive_); });
    row0->addWidget(fnButton_, 1);

    addNamedBtn(row0, QStringLiteral("Esc"), keysym::Escape, QStringLiteral("util"), 1);
    addNamedBtn(row0, QStringLiteral("Tab"), keysym::Tab, QStringLiteral("util"), 1);
    rootLayout->addLayout(row0, 1);

    struct CompactSpec {
        char32_t normalChar;
        const char* normalLabel;
        const char* shiftedLabel;
        char32_t symChar;
        const char* symLabel;
        uint32_t fnKeysym;
        const char* fnLabel;
    };

    auto addCompactSpecs = [&](QHBoxLayout* layout, const CompactSpec* specs, int count, int stretch) {
        for (int i = 0; i < count; ++i) {
            const CompactSpec& s = specs[i];
            const QString normLbl = QString::fromUtf8(s.normalLabel);
            QPushButton* btn = makeKeyButton(normLbl);
            const char32_t normCh = s.normalChar;
            const char32_t symCh = s.symChar;
            const uint32_t fnKs = s.fnKeysym;
            connect(btn, &QPushButton::clicked, this, [this, normCh, symCh, fnKs]() {
                if (fnActive_ && fnKs != 0) {
                    pressNamedKey(fnKs);
                    setFnActive(false);
                } else if (symbolsActive_ && symCh != 0) {
                    pressCharKey(symCh);
                } else {
                    pressCharKey(normCh);
                }
            });
            layout->addWidget(btn, stretch);
            compactKeys_.append({
                btn,
                normCh,
                normLbl,
                QString::fromUtf8(s.shiftedLabel),
                symCh,
                QString::fromUtf8(s.symLabel),
                fnKs,
                QString::fromUtf8(s.fnLabel),
            });
        }
    };

    // Row 1: Q..P / 1..0 / F1..F10
    auto* row1 = new QHBoxLayout();
    row1->setSpacing(3);
    const CompactSpec row1Specs[] = {
        {U'q', "q", "Q", U'1', "1", keysym::F1, "F1"},
        {U'w', "w", "W", U'2', "2", keysym::F1 + 1, "F2"},
        {U'e', "e", "E", U'3', "3", keysym::F1 + 2, "F3"},
        {U'r', "r", "R", U'4', "4", keysym::F1 + 3, "F4"},
        {U't', "t", "T", U'5', "5", keysym::F1 + 4, "F5"},
        {U'y', "y", "Y", U'6', "6", keysym::F1 + 5, "F6"},
        {U'u', "u", "U", U'7', "7", keysym::F1 + 6, "F7"},
        {U'i', "i", "I", U'8', "8", keysym::F1 + 7, "F8"},
        {U'o', "o", "O", U'9', "9", keysym::F1 + 8, "F9"},
        {U'p', "p", "P", U'0', "0", keysym::F1 + 9, "F10"},
    };
    addCompactSpecs(row1, row1Specs, 10, 2);
    rootLayout->addLayout(row1, 1);

    // Row 2: A..L / punctuation / F11..PrtSc
    auto* row2 = new QHBoxLayout();
    row2->setSpacing(3);
    const CompactSpec row2Specs[] = {
        {U'a', "a", "A", U'-', "-", keysym::F1 + 10, "F11"},
        {U's', "s", "S", U'=', "=", keysym::F1 + 11, "F12"},
        {U'd', "d", "D", U'[', "[", keysym::Insert, "Ins"},
        {U'f', "f", "F", U']', "]", keysym::Delete, "Del"},
        {U'g', "g", "G", U'\\', "\\", keysym::Home, "Home"},
        {U'h', "h", "H", U';', ";", keysym::End, "End"},
        {U'j', "j", "J", U'\'', "'", keysym::PageUp, "PgUp"},
        {U'k', "k", "K", U',', ",", keysym::PageDown, "PgDn"},
        {U'l', "l", "L", U'.', ".", keysym::Print, "Prt"},
    };
    addCompactSpecs(row2, row2Specs, 9, 2);
    rootLayout->addLayout(row2, 1);

    // Row 3: Shift, Z..M (`/( ) : ! ?), Backspace
    auto* row3 = new QHBoxLayout();
    row3->setSpacing(3);
    addModBtn(row3, QStringLiteral("⇧"), Modifier::Shift, 3);
    const CompactSpec row3Specs[] = {
        {U'z', "z", "Z", U'`', "`", 0, ""},
        {U'x', "x", "X", U'/', "/", 0, ""},
        {U'c', "c", "C", U'(', "(", 0, ""},
        {U'v', "v", "V", U')', ")", 0, ""},
        {U'b', "b", "B", U':', ":", 0, ""},
        {U'n', "n", "N", U'!', "!", 0, ""},
        {U'm', "m", "M", U'?', "?", 0, ""},
    };
    addCompactSpecs(row3, row3Specs, 7, 2);
    addNamedBtn(row3, QStringLiteral("⌫"), keysym::BackSpace, QStringLiteral("util"), 3);
    rootLayout->addLayout(row3, 1);

    // Row 4: Arrow cluster, Space, Enter
    auto* row4 = new QHBoxLayout();
    row4->setSpacing(3);
    addNamedBtn(row4, QStringLiteral("←"), keysym::Left, QStringLiteral("util"), 2);
    addNamedBtn(row4, QStringLiteral("↓"), keysym::Down, QStringLiteral("util"), 2);
    addNamedBtn(row4, QStringLiteral("↑"), keysym::Up, QStringLiteral("util"), 2);
    addNamedBtn(row4, QStringLiteral("→"), keysym::Right, QStringLiteral("util"), 2);
    addNamedBtn(row4, QStringLiteral("Space"), 0x20u, QString(), 6);
    addNamedBtn(row4, QStringLiteral("Enter"), keysym::Return, QStringLiteral("util"), 4);
    rootLayout->addLayout(row4, 1);
}

void TouchKeyboardWidget::updateModifierStyles()
{
    for (auto it = modButtons_.cbegin(); it != modButtons_.cend(); ++it) {
        const ModState st = modStates_.value(it.key(), ModState::Off);
        QString prop = QStringLiteral("off");
        if (st == ModState::Once) {
            prop = QStringLiteral("once");
        } else if (st == ModState::Locked) {
            prop = QStringLiteral("locked");
        }

        for (QPushButton* btn : it.value()) {
            btn->setProperty("modState", prop);
            btn->style()->unpolish(btn);
            btn->style()->polish(btn);
        }
    }
}

void TouchKeyboardWidget::updateKeycapLabels()
{
    const bool shiftHeld = modifierState(Modifier::Shift) != ModState::Off;

    for (const CharKeyBinding& binding : charKeys_) {
        const QString& label = shiftHeld ? binding.shiftedLabel : binding.normalLabel;
        binding.button->setText(escapeButtonText(label));
    }

    for (const NumFnBinding& binding : numFnKeys_) {
        QString label;
        if (fnActive_) {
            label = binding.fnLabel;
        } else {
            label = shiftHeld ? binding.shiftedLabel : binding.normalLabel;
        }
        binding.button->setText(escapeButtonText(label));
    }

    for (const CompactKeyBinding& binding : compactKeys_) {
        QString label;
        if (fnActive_ && !binding.fnLabel.isEmpty()) {
            label = binding.fnLabel;
        } else if (symbolsActive_ && !binding.symLabel.isEmpty()) {
            if (shiftHeld) {
                const char32_t shiftedSym = shiftUsChar(binding.symChar);
                label = (shiftedSym != 0)
                    ? QString::fromUcs4(&shiftedSym, 1)
                    : binding.symLabel;
            } else {
                label = binding.symLabel;
            }
        } else {
            label = shiftHeld ? binding.shiftedLabel : binding.normalLabel;
        }
        binding.button->setText(escapeButtonText(label));
    }
}

} // namespace duoguac
