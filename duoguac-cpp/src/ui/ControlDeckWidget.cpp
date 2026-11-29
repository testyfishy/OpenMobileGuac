#include "ui/ControlDeckWidget.h"

#include "core/GuacKeysyms.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/TouchKeyboardWidget.h"
#include "ui/TrackpadWidget.h"
#include "ui/ViewportModel.h"

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractScrollArea>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScroller>
#include <QScrollerProperties>
#include <QSettings>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSplitter>
#include <QStackedWidget>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace duoguac {

namespace {

QPushButton* makeBarButton(const QString& text, QWidget* parent, bool checkable = false)
{
    auto* btn = new QPushButton(text, parent);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setCheckable(checkable);
    btn->setMinimumWidth(0);
    btn->setMinimumHeight(34);
    return btn;
}

QPushButton* makeTopBarButton(const QString& text, QWidget* parent, int minWidth, bool checkable = false)
{
    QPushButton* btn = makeBarButton(text, parent, checkable);
    btn->setProperty("barBtn", true);
    btn->setMinimumWidth(minWidth);
    btn->setMinimumHeight(42);
    return btn;
}

int paneKindToIndex(ControlDeckWidget::SplitPaneKind kind)
{
    switch (kind) {
    case ControlDeckWidget::SplitPaneKind::Keyboard:
        return 0;
    case ControlDeckWidget::SplitPaneKind::Trackpad:
        return 1;
    case ControlDeckWidget::SplitPaneKind::Macros:
        return 2;
    case ControlDeckWidget::SplitPaneKind::Clipboard:
        return 3;
    }
    return 0;
}

ControlDeckWidget::SplitPaneKind indexToPaneKind(int index)
{
    switch (index) {
    case 0:
        return ControlDeckWidget::SplitPaneKind::Keyboard;
    case 1:
        return ControlDeckWidget::SplitPaneKind::Trackpad;
    case 2:
        return ControlDeckWidget::SplitPaneKind::Macros;
    case 3:
        return ControlDeckWidget::SplitPaneKind::Clipboard;
    default:
        return ControlDeckWidget::SplitPaneKind::Keyboard;
    }
}

QString paneKindToKey(ControlDeckWidget::SplitPaneKind kind)
{
    switch (kind) {
    case ControlDeckWidget::SplitPaneKind::Keyboard:
        return QStringLiteral("keyboard");
    case ControlDeckWidget::SplitPaneKind::Trackpad:
        return QStringLiteral("trackpad");
    case ControlDeckWidget::SplitPaneKind::Macros:
        return QStringLiteral("macros");
    case ControlDeckWidget::SplitPaneKind::Clipboard:
        return QStringLiteral("clipboard");
    }
    return QStringLiteral("keyboard");
}

void populateSplitCombo(QComboBox* combo)
{
    combo->addItem(QStringLiteral("Keyboard"));
    combo->addItem(QStringLiteral("Trackpad"));
    combo->addItem(QStringLiteral("Macros"));
    combo->addItem(QStringLiteral("Clipboard"));
    combo->setFocusPolicy(Qt::NoFocus);
    combo->setMinimumHeight(40);
    combo->setMinimumWidth(0);
    combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
}

QLabel* makeFormFieldLabel(const QString& text, QWidget* parent)
{
    auto* lbl = new QLabel(text, parent);
    lbl->setStyleSheet(QStringLiteral("font-weight: 600; font-size: 14px; color: #c7d4e8;"));
    return lbl;
}

void enableTouchScroll(QAbstractScrollArea* area)
{
    if (area == nullptr || area->viewport() == nullptr) {
        return;
    }
    QScroller::grabGesture(area->viewport(), QScroller::LeftMouseButtonGesture);
    QScroller* scroller = QScroller::scroller(area->viewport());
    QScrollerProperties props = scroller->scrollerProperties();
    props.setScrollMetric(QScrollerProperties::MousePressEventDelay, 0.05);
    props.setScrollMetric(QScrollerProperties::DragStartDistance, 0.005);
    props.setScrollMetric(
        QScrollerProperties::VerticalOvershootPolicy,
        QScrollerProperties::OvershootWhenScrollable);
    props.setScrollMetric(
        QScrollerProperties::HorizontalOvershootPolicy,
        QScrollerProperties::OvershootAlwaysOff);
    props.setScrollMetric(QScrollerProperties::OvershootDragResistanceFactor, 0.35);
    props.setScrollMetric(QScrollerProperties::OvershootDragDistanceFactor, 0.15);
    props.setScrollMetric(QScrollerProperties::DecelerationFactor, 0.25);
    scroller->setScrollerProperties(props);

    if (auto* view = qobject_cast<QAbstractItemView*>(area)) {
        view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    }
}

} // namespace

ControlDeckWidget::ControlDeckWidget(
    SessionManager* session,
    RemoteDisplayWidget* display,
    QWidget* parent)
    : QWidget(parent)
    , session_(session)
    , display_(display)
{
    loadSplitPreferences();
    buildUi();
    refreshServerList();

    connect(session_, &SessionManager::profilesChanged, this, &ControlDeckWidget::refreshServerList);
    connect(session_, &SessionManager::serverProbing, this, [this](const QString& msg) {
        statusLabel_->setText(msg);
        setServerNotice(msg, false);
        if (serverBodyStack_ != nullptr && devicesPage_ != nullptr) {
            serverBodyStack_->setCurrentWidget(devicesPage_);
        }
    });
    connect(
        session_,
        &SessionManager::serverCredentialsRequired,
        this,
        &ControlDeckWidget::showInlineLogin);
    connect(session_, &SessionManager::authSucceeded, this, [this](const AuthSession& auth) {
        const QString userLabel = auth.username.isEmpty() ? QStringLiteral("anonymous") : auth.username;
        statusLabel_->setText(QStringLiteral("Signed in: %1").arg(userLabel));
        setServerNotice(QStringLiteral("Signed in as %1 — select a device below.").arg(userLabel), false);
        if (serverBodyStack_ != nullptr && devicesPage_ != nullptr) {
            serverBodyStack_->setCurrentWidget(devicesPage_);
        }
    });
    connect(session_, &SessionManager::authFailed, this, [this](const QString& msg) {
        statusLabel_->setText(msg);
        setServerNotice(msg, true);
        if (tabs_ != nullptr) {
            tabs_->setCurrentIndex(4);
        }
        if (serverBodyStack_ != nullptr && devicesPage_ != nullptr) {
            serverBodyStack_->setCurrentWidget(devicesPage_);
        }
    });
    connect(
        session_,
        &SessionManager::additionalCredentialsRequired,
        this,
        &ControlDeckWidget::showInlineAdditionalCredentials);
    connect(
        session_,
        &SessionManager::connectionTreesReady,
        this,
        [this](const QVector<ConnectionGroupNode>& trees, const QStringList& unavailable) {
            populateConnectionTree(trees);
            if (serverBodyStack_ != nullptr && devicesPage_ != nullptr) {
                serverBodyStack_->setCurrentWidget(devicesPage_);
            }
            if (!unavailable.isEmpty()) {
                const QString msg = QStringLiteral("Loaded (unavailable: %1)").arg(unavailable.join(QStringLiteral(", ")));
                statusLabel_->setText(msg);
                setServerNotice(msg, false);
            } else {
                setServerNotice(QString(), false);
            }
        });
    connect(
        session_,
        &SessionManager::tlsCertificateUntrusted,
        this,
        &ControlDeckWidget::showInlineTrustCertificate);
    connect(
        session_,
        &SessionManager::connectionParametersRequired,
        this,
        [this](const QStringList& names) {
            if (externalRequiredPromptHandled_) {
                return;
            }
            promptRequiredParameters(names);
        });

    connect(
        session_,
        &SessionManager::connectionStateChanged,
        this,
        [this](SessionManager::ConnectionState state, const QString& text) {
            statusLabel_->setText(text);
            const bool active = (state != SessionManager::ConnectionState::Disconnected);
            disconnectButton_->setEnabled(active);
            if (state == SessionManager::ConnectionState::Disconnected) {
                lastTappedConnIdx_ = -1;
                lastConnectDeviceKey_.clear();
                keyboard_->releaseLockedModifiers();
                for (const QPointer<TouchKeyboardWidget>& kb : splitKeyboards_) {
                    if (!kb.isNull()) {
                        kb->releaseLockedModifiers();
                    }
                }
            } else if (state == SessionManager::ConnectionState::Connected && tabs_->currentIndex() == 4) {
                tabs_->setCurrentIndex(0);
            }
        });

    connect(session_, &SessionManager::remoteClipboardChanged, this, [this](const QString& text) {
        if (clipboardEdit_ != nullptr) {
            clipboardEdit_->setPlainText(text);
        }
        for (const QPointer<QPlainTextEdit>& edit : splitClipboardEdits_) {
            if (!edit.isNull()) {
                edit->setPlainText(text);
            }
        }
    });

    connect(session_, &SessionManager::pointerPositionChanged, this, [this](const QPointF& pt) {
        if (display_ != nullptr) {
            display_->followRemotePoint(pt);
        }
    });
}

ControlDeckWidget::~ControlDeckWidget() = default;

void ControlDeckWidget::setScreenInfoProvider(ScreenInfoProvider provider)
{
    screenInfoProvider_ = std::move(provider);
}

void ControlDeckWidget::setLocalKeySink(LocalKeySink sink)
{
    localKeySink_ = std::move(sink);
}

void ControlDeckWidget::setExternalRequiredPromptHandled(bool handled)
{
    externalRequiredPromptHandled_ = handled;
}

void ControlDeckWidget::selectTabByName(const QString& tabName)
{
    if (tabs_ == nullptr) {
        return;
    }
    const QString key = tabName.trimmed().toLower();
    if (key == QLatin1String("keyboard")) {
        tabs_->setCurrentIndex(0);
    } else if (key == QLatin1String("trackpad")) {
        tabs_->setCurrentIndex(1);
    } else if (key == QLatin1String("split")) {
        tabs_->setCurrentIndex(2);
    } else if (key == QLatin1String("clipboard") || key == QLatin1String("macros")) {
        tabs_->setCurrentIndex(3);
    } else if (key == QLatin1String("servers")) {
        tabs_->setCurrentIndex(4);
    }
}

std::optional<ControlDeckWidget::SplitPaneKind> ControlDeckWidget::parseSplitPaneKind(const QString& name)
{
    const QString key = name.trimmed().toLower();
    if (key == QLatin1String("keyboard") || key == QLatin1String("kbd")) {
        return SplitPaneKind::Keyboard;
    }
    if (key == QLatin1String("trackpad") || key == QLatin1String("pad") || key == QLatin1String("mouse")) {
        return SplitPaneKind::Trackpad;
    }
    if (key == QLatin1String("macros") || key == QLatin1String("macro")) {
        return SplitPaneKind::Macros;
    }
    if (key == QLatin1String("clipboard") || key == QLatin1String("clip")) {
        return SplitPaneKind::Clipboard;
    }
    return std::nullopt;
}

void ControlDeckWidget::setSplitPanes(SplitPaneKind left, SplitPaneKind right)
{
    splitLeftKind_ = left;
    splitRightKind_ = right;

    if (splitLeftCombo_ != nullptr) {
        const QSignalBlocker blocker(splitLeftCombo_);
        splitLeftCombo_->setCurrentIndex(paneKindToIndex(splitLeftKind_));
    }
    if (splitRightCombo_ != nullptr) {
        const QSignalBlocker blocker(splitRightCombo_);
        splitRightCombo_->setCurrentIndex(paneKindToIndex(splitRightKind_));
    }

    rebuildSplitSide(true, splitLeftKind_);
    rebuildSplitSide(false, splitRightKind_);
    applyDefaultSplitSizes();
    saveSplitPreferences();
}

void ControlDeckWidget::applyDefaultSplitSizes()
{
    if (splitSplitter_ == nullptr) {
        return;
    }
    if (splitLeftKind_ == SplitPaneKind::Keyboard && splitRightKind_ != SplitPaneKind::Keyboard) {
        splitSplitter_->setSizes({440, 340});
    } else if (splitRightKind_ == SplitPaneKind::Keyboard && splitLeftKind_ != SplitPaneKind::Keyboard) {
        splitSplitter_->setSizes({340, 440});
    } else {
        splitSplitter_->setSizes({390, 390});
    }
}

void ControlDeckWidget::swapSplitSides()
{
    setSplitPanes(splitRightKind_, splitLeftKind_);
}

void ControlDeckWidget::cycleFitMode()
{
    fitModeIndex_ = (fitModeIndex_ + 1) % 3;
    if (display_ != nullptr) {
        if (fitModeIndex_ == 0) {
            display_->setFitMode(ViewportModel::FitMode::FitScreen);
            display_->resetZoom();
        } else if (fitModeIndex_ == 1) {
            display_->setFitMode(ViewportModel::FitMode::FitWidth);
        } else {
            display_->setFitMode(ViewportModel::FitMode::OneToOne);
        }
    }
    if (fitModeButton_ != nullptr) {
        const QString labels[] = {
            QStringLiteral("Fit"),
            QStringLiteral("Fit W"),
            QStringLiteral("1:1"),
        };
        fitModeButton_->setText(labels[fitModeIndex_]);
    }
}

void ControlDeckWidget::loadSplitPreferences()
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    const QString leftKey = settings.value(QStringLiteral("ui/splitLeft"), QStringLiteral("keyboard")).toString();
    const QString rightKey = settings.value(QStringLiteral("ui/splitRight"), QStringLiteral("trackpad")).toString();
    splitLeftKind_ = parseSplitPaneKind(leftKey).value_or(SplitPaneKind::Keyboard);
    splitRightKind_ = parseSplitPaneKind(rightKey).value_or(SplitPaneKind::Trackpad);
}

void ControlDeckWidget::saveSplitPreferences() const
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    settings.setValue(QStringLiteral("ui/splitLeft"), paneKindToKey(splitLeftKind_));
    settings.setValue(QStringLiteral("ui/splitRight"), paneKindToKey(splitRightKind_));
}

void ControlDeckWidget::wireKeyboard(TouchKeyboardWidget* kb)
{
    connect(kb, &TouchKeyboardWidget::keyEventsGenerated, this, [this](const QVector<KeyEvent>& events) {
        const LocalKeySink sink = localKeySink_;
        if (sink && sink(events)) {
            return;
        }
        session_->sendKeyEvents(events);
    });
}

void ControlDeckWidget::wireTrackpad(TrackpadWidget* pad)
{
    connect(pad, &TrackpadWidget::relativeMove, session_, &SessionManager::sendPointerDelta);
    connect(pad, &TrackpadWidget::mouseButtonChanged, session_, &SessionManager::sendMouseButton);
    connect(pad, &TrackpadWidget::mouseClick, session_, &SessionManager::sendMouseClick);
    connect(pad, &TrackpadWidget::wheelScroll, session_, &SessionManager::sendWheel);
}

void ControlDeckWidget::bindClipboardControls(
    QPlainTextEdit* edit,
    QPushButton* pullBtn,
    QPushButton* sendBtn,
    QPushButton* sendPasteBtn,
    QPushButton* typeBtn)
{
    connect(pullBtn, &QPushButton::clicked, this, [edit]() {
        if (const QClipboard* cb = QGuiApplication::clipboard()) {
            edit->setPlainText(cb->text());
        }
    });
    connect(sendBtn, &QPushButton::clicked, this, [this, edit]() {
        session_->sendClipboardText(edit->toPlainText(), false);
    });
    connect(sendPasteBtn, &QPushButton::clicked, this, [this, edit]() {
        session_->sendClipboardText(edit->toPlainText(), true);
    });
    connect(typeBtn, &QPushButton::clicked, this, [this, edit]() {
        session_->typeClipboardAsKeys(edit->toPlainText());
    });
}

void ControlDeckWidget::buildUi()
{
    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(QStringLiteral(
        "QWidget { background-color: #141820; color: #e5ebf5; }"
        "QTabWidget::pane { border: 1px solid #2a3140; background: #141820; }"
        "QTabBar { background: #141820; border: none; }"
        "QTabBar::tab { background: #1c222e; color: #b7c3d6; min-height: 40px; padding: 6px 10px; border: 1px solid #2a3140; border-bottom: none; border-top-left-radius: 6px; border-top-right-radius: 6px; margin-right: 2px; font-size: 14px; font-weight: 700; }"
        "QTabBar::tab:selected { background: #263147; color: #ffffff; border-color: #4b6188; }"
        "QPushButton { background-color: #232936; color: #e6ecf5; border: 1px solid #323a4b; border-radius: 6px; padding: 4px 10px; font-weight: 600; font-size: 13px; }"
        "QPushButton:hover { background-color: #2c3445; }"
        "QPushButton:pressed { background-color: #3a465e; }"
        "QPushButton:checked { background-color: #1d6fe8; border-color: #93c5fd; color: #ffffff; }"
        "QPushButton[barBtn=\"true\"] { padding: 4px 10px; font-size: 13px; }"
        "QPushButton[splitBtn=\"true\"] { padding: 2px 3px; font-size: 13px; }"
        "QPushButton[btnRole=\"accent\"] { background-color: #1f4f99; border-color: #4b86db; color: #ffffff; }"
        "QPushButton[btnRole=\"danger\"] { background-color: #5c2329; border-color: #8f3b43; }"
        "QPushButton[btnRole=\"danger\"]:disabled { background-color: #2a1c20; color: #7e686d; border-color: #452930; }"
        "QPushButton[btnRole=\"exit\"] { background-color: #3a2630; border-color: #6b4252; color: #f0d7de; }"
        "QComboBox { background-color: #232936; color: #e6ecf5; border: 1px solid #3c465c; border-radius: 6px; padding: 4px 36px 4px 12px; font-size: 14px; font-weight: 600; }"
        "QComboBox::drop-down { subcontrol-origin: padding; subcontrol-position: top right; width: 32px; border-left: 1px solid #323a4b; }"
        "QComboBox::down-arrow { width: 0px; height: 0px; border-left: 6px solid transparent; border-right: 6px solid transparent; border-top: 7px solid #9bb0cf; }"
        "QComboBox QAbstractItemView { background-color: #1b202b; color: #eef3fb; selection-background-color: #1d6fe8; border: 1px solid #3c465c; }"
        "QComboBox QAbstractItemView::item { min-height: 44px; padding: 8px 12px; font-size: 14px; }"
        "QSplitter::handle { background-color: #262f40; width: 10px; border-radius: 3px; }"
        "QLineEdit, QPlainTextEdit, QListWidget, QTreeWidget { background-color: #1b202b; color: #eef3fb; border: 1px solid #323a4b; border-radius: 5px; padding: 4px 8px; font-size: 14px; }"
        "QCheckBox { font-size: 14px; color: #d7e2f2; spacing: 8px; }"
        "QCheckBox::indicator { width: 22px; height: 22px; }"
        "QListWidget::item, QTreeWidget::item { min-height: 46px; padding: 6px 8px; font-size: 14px; }"
        "QScrollBar:vertical { background: transparent; width: 6px; margin: 2px 1px; }"
        "QScrollBar::handle:vertical { background: #3e4c66; min-height: 28px; border-radius: 3px; }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical, QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { height: 0px; background: transparent; }"
        "QDialog QPushButton { min-height: 44px; min-width: 96px; font-size: 14px; }"));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(6, 4, 6, 6);
    root->setSpacing(4);

    root->addWidget(buildTopBar());

    tabs_ = new QTabWidget(this);
    tabs_->setFocusPolicy(Qt::NoFocus);
    tabs_->tabBar()->setExpanding(true);

    keyboard_ = new TouchKeyboardWidget(this, false);
    wireKeyboard(keyboard_);

    trackpad_ = new TrackpadWidget(this, false);
    wireTrackpad(trackpad_);

    tabs_->addTab(keyboard_, QStringLiteral("Keyboard"));
    tabs_->addTab(trackpad_, QStringLiteral("Trackpad"));
    tabs_->addTab(buildSplitTab(), QStringLiteral("Split"));
    tabs_->addTab(buildClipboardTab(), QStringLiteral("Clipboard"));
    tabs_->addTab(buildServersTab(), QStringLiteral("Servers"));

    if (session_->profiles().isEmpty() || !session_->isLoggedIn()) {
        tabs_->setCurrentIndex(4);
    }

    root->addWidget(tabs_, 1);
}

QWidget* ControlDeckWidget::buildTopBar()
{
    auto* bar = new QWidget(this);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(4);

    statusLabel_ = new QLabel(QStringLiteral("Disconnected"), bar);
    statusLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    statusLabel_->setMinimumWidth(80);
    statusLabel_->setStyleSheet(QStringLiteral("color: #9bb0cf; font-weight: 600; font-size: 13px; padding-left: 4px;"));
    layout->addWidget(statusLabel_, 1);

    fitModeButton_ = makeTopBarButton(QStringLiteral("Fit"), bar, 62);
    connect(fitModeButton_, &QPushButton::clicked, this, &ControlDeckWidget::cycleFitMode);
    layout->addWidget(fitModeButton_);

    auto* zoomOutBtn = makeTopBarButton(QStringLiteral("−"), bar, 44);
    connect(zoomOutBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->zoomBy(0.8);
        }
    });
    layout->addWidget(zoomOutBtn);

    auto* zoomInBtn = makeTopBarButton(QStringLiteral("+"), bar, 44);
    connect(zoomInBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->zoomBy(1.25);
        }
    });
    layout->addWidget(zoomInBtn);

    muteButton_ = makeTopBarButton(QStringLiteral("Mute"), bar, 64, true);
    connect(muteButton_, &QAbstractButton::toggled, session_, &SessionManager::setAudioMuted);
    layout->addWidget(muteButton_);

    auto* swapBtn = makeTopBarButton(QStringLiteral("Swap"), bar, 64);
    connect(swapBtn, &QPushButton::clicked, this, &ControlDeckWidget::swapScreensRequested);
    layout->addWidget(swapBtn);

    disconnectButton_ = makeTopBarButton(QStringLiteral("Disconnect"), bar, 92);
    disconnectButton_->setEnabled(false);
    disconnectButton_->setProperty("btnRole", QStringLiteral("danger"));
    connect(disconnectButton_, &QPushButton::clicked, session_, &SessionManager::disconnectSession);
    layout->addWidget(disconnectButton_);

    auto* exitBtn = makeTopBarButton(QStringLiteral("Exit"), bar, 56);
    exitBtn->setProperty("btnRole", QStringLiteral("exit"));
    connect(exitBtn, &QPushButton::clicked, this, &ControlDeckWidget::quitRequested);
    layout->addWidget(exitBtn);

    return bar;
}

QWidget* ControlDeckWidget::createSplitModule(SplitPaneKind kind, QWidget* parent)
{
    switch (kind) {
    case SplitPaneKind::Keyboard: {
        auto* kb = new TouchKeyboardWidget(parent, true);
        wireKeyboard(kb);
        splitKeyboards_.removeIf([](const QPointer<TouchKeyboardWidget>& p) { return p.isNull(); });
        splitKeyboards_.append(kb);
        return kb;
    }
    case SplitPaneKind::Trackpad: {
        auto* pad = new TrackpadWidget(parent, true);
        wireTrackpad(pad);
        return pad;
    }
    case SplitPaneKind::Macros: {
        auto* padPanel = new QWidget(parent);
        auto* grid = new QGridLayout(padPanel);
        grid->setContentsMargins(2, 2, 2, 2);
        grid->setSpacing(4);

        auto addKey = [&](int r, int c, const QString& label, uint32_t ks) {
            auto* btn = makeBarButton(label, padPanel);
            btn->setProperty("splitBtn", true);
            btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
            btn->setMinimumHeight(46);
            connect(btn, &QPushButton::clicked, this, [this, ks]() {
                session_->sendKeyEvent(true, ks);
                session_->sendKeyEvent(false, ks);
            });
            grid->addWidget(btn, r, c);
        };
        auto addCombo = [&](int r, int c, const QString& label, bool ctrl, bool alt, bool shift, bool super, uint32_t ks, char32_t ch = 0) {
            auto* btn = makeBarButton(label, padPanel);
            btn->setProperty("splitBtn", true);
            btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
            btn->setMinimumHeight(46);
            connect(btn, &QPushButton::clicked, this, [this, ctrl, alt, shift, super, ks, ch]() {
                session_->sendKeyEvents(buildChordEvents(ctrl, alt, shift, super, ks, ch));
            });
            grid->addWidget(btn, r, c);
        };

        addKey(0, 0, QStringLiteral("Esc"), keysym::Escape);
        addKey(0, 1, QStringLiteral("Tab"), keysym::Tab);
        addKey(0, 2, QStringLiteral("Win"), keysym::SuperL);
        addKey(0, 3, QStringLiteral("Del"), keysym::Delete);

        addKey(1, 0, QStringLiteral("Bksp"), keysym::BackSpace);
        addKey(1, 1, QStringLiteral("↑"), keysym::Up);
        addKey(1, 2, QStringLiteral("Enter"), keysym::Return);
        addKey(1, 3, QStringLiteral("PgUp"), keysym::PageUp);

        addKey(2, 0, QStringLiteral("←"), keysym::Left);
        addKey(2, 1, QStringLiteral("↓"), keysym::Down);
        addKey(2, 2, QStringLiteral("→"), keysym::Right);
        addKey(2, 3, QStringLiteral("PgDn"), keysym::PageDown);

        addCombo(3, 0, QStringLiteral("Copy"), true, false, false, false, 0, U'c');
        addCombo(3, 1, QStringLiteral("Paste"), true, false, false, false, 0, U'v');
        addCombo(3, 2, QStringLiteral("Alt+Tab"), false, true, false, false, keysym::Tab);
        addCombo(3, 3, QStringLiteral("C+A+Del"), true, true, false, false, keysym::Delete);
        return padPanel;
    }
    case SplitPaneKind::Clipboard: {
        auto* clipPanel = new QWidget(parent);
        auto* vbox = new QVBoxLayout(clipPanel);
        vbox->setContentsMargins(2, 2, 2, 2);
        vbox->setSpacing(5);

        auto* edit = new QPlainTextEdit(clipPanel);
        edit->setPlaceholderText(QStringLiteral("Clipboard text (UTF-8 / emoji safe)..."));
        enableTouchScroll(edit);
        if (clipboardEdit_ != nullptr && !clipboardEdit_->toPlainText().isEmpty()) {
            edit->setPlainText(clipboardEdit_->toPlainText());
        }
        splitClipboardEdits_.removeIf([](const QPointer<QPlainTextEdit>& p) { return p.isNull(); });
        splitClipboardEdits_.append(edit);
        vbox->addWidget(edit, 1);

        auto* btnGrid = new QGridLayout();
        btnGrid->setSpacing(5);
        auto* pullBtn = makeBarButton(QStringLiteral("Pull OS"), clipPanel);
        pullBtn->setMinimumHeight(44);
        auto* sendBtn = makeBarButton(QStringLiteral("Send"), clipPanel);
        sendBtn->setMinimumHeight(44);
        auto* sendPasteBtn = makeBarButton(QStringLiteral("Send && Paste"), clipPanel);
        sendPasteBtn->setMinimumHeight(44);
        auto* typeBtn = makeBarButton(QStringLiteral("Type Keys"), clipPanel);
        typeBtn->setMinimumHeight(44);

        bindClipboardControls(edit, pullBtn, sendBtn, sendPasteBtn, typeBtn);
        btnGrid->addWidget(pullBtn, 0, 0);
        btnGrid->addWidget(sendBtn, 0, 1);
        btnGrid->addWidget(sendPasteBtn, 1, 0);
        btnGrid->addWidget(typeBtn, 1, 1);
        vbox->addLayout(btnGrid);
        return clipPanel;
    }
    }
    return new QWidget(parent);
}

void ControlDeckWidget::rebuildSplitSide(bool isLeft, SplitPaneKind kind)
{
    QWidget* host = isLeft ? splitLeftHost_ : splitRightHost_;
    if (host == nullptr || host->layout() == nullptr) {
        return;
    }
    QLayout* layout = host->layout();
    while (QLayoutItem* item = layout->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
    layout->addWidget(createSplitModule(kind, host));
}

QWidget* ControlDeckWidget::buildSplitTab()
{
    auto* container = new QWidget(this);
    auto* root = new QVBoxLayout(container);
    root->setContentsMargins(4, 4, 4, 4);
    root->setSpacing(5);

    auto* selectorRow = new QHBoxLayout();
    selectorRow->setContentsMargins(2, 2, 2, 2);
    selectorRow->setSpacing(6);

    auto* leftLbl = new QLabel(QStringLiteral("Left:"), container);
    leftLbl->setStyleSheet(QStringLiteral("font-weight: 600; font-size: 13px; color: #9bb0cf;"));
    selectorRow->addWidget(leftLbl);

    splitLeftCombo_ = new QComboBox(container);
    populateSplitCombo(splitLeftCombo_);
    splitLeftCombo_->setCurrentIndex(paneKindToIndex(splitLeftKind_));
    selectorRow->addWidget(splitLeftCombo_, 1);

    auto* swapSidesBtn = makeBarButton(QStringLiteral("⇄"), container);
    swapSidesBtn->setMinimumWidth(52);
    swapSidesBtn->setMinimumHeight(40);
    swapSidesBtn->setStyleSheet(QStringLiteral("font-size: 16px; font-weight: 700;"));
    connect(swapSidesBtn, &QPushButton::clicked, this, &ControlDeckWidget::swapSplitSides);
    selectorRow->addWidget(swapSidesBtn);

    auto* rightLbl = new QLabel(QStringLiteral("Right:"), container);
    rightLbl->setStyleSheet(QStringLiteral("font-weight: 600; font-size: 13px; color: #9bb0cf;"));
    selectorRow->addWidget(rightLbl);

    splitRightCombo_ = new QComboBox(container);
    populateSplitCombo(splitRightCombo_);
    splitRightCombo_->setCurrentIndex(paneKindToIndex(splitRightKind_));
    selectorRow->addWidget(splitRightCombo_, 1);

    root->addLayout(selectorRow);

    splitSplitter_ = new QSplitter(Qt::Horizontal, container);
    splitSplitter_->setHandleWidth(10);
    splitSplitter_->setChildrenCollapsible(false);

    splitLeftHost_ = new QWidget(splitSplitter_);
    splitLeftHost_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    splitLeftHost_->setMinimumWidth(260);
    auto* leftLayout = new QVBoxLayout(splitLeftHost_);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(0);

    splitRightHost_ = new QWidget(splitSplitter_);
    splitRightHost_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    splitRightHost_->setMinimumWidth(260);
    auto* rightLayout = new QVBoxLayout(splitRightHost_);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(0);

    splitSplitter_->addWidget(splitLeftHost_);
    splitSplitter_->addWidget(splitRightHost_);
    splitSplitter_->setStretchFactor(0, 1);
    splitSplitter_->setStretchFactor(1, 1);
    root->addWidget(splitSplitter_, 1);

    connect(splitLeftCombo_, &QComboBox::currentIndexChanged, this, [this](int index) {
        splitLeftKind_ = indexToPaneKind(index);
        rebuildSplitSide(true, splitLeftKind_);
        applyDefaultSplitSizes();
        saveSplitPreferences();
    });
    connect(splitRightCombo_, &QComboBox::currentIndexChanged, this, [this](int index) {
        splitRightKind_ = indexToPaneKind(index);
        rebuildSplitSide(false, splitRightKind_);
        applyDefaultSplitSizes();
        saveSplitPreferences();
    });

    rebuildSplitSide(true, splitLeftKind_);
    rebuildSplitSide(false, splitRightKind_);
    applyDefaultSplitSizes();
    QTimer::singleShot(0, this, &ControlDeckWidget::applyDefaultSplitSizes);
    return container;
}

QWidget* ControlDeckWidget::buildClipboardTab()
{
    auto* container = new QWidget(this);
    auto* layout = new QHBoxLayout(container);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(8);

    auto* leftCol = new QVBoxLayout();
    clipboardEdit_ = new QPlainTextEdit(container);
    clipboardEdit_->setPlaceholderText(QStringLiteral("Clipboard text (UTF-8 / emoji safe)..."));
    enableTouchScroll(clipboardEdit_);
    leftCol->addWidget(clipboardEdit_, 1);

    auto* clipBtns = new QHBoxLayout();
    clipBtns->setSpacing(5);
    auto* pullBtn = makeBarButton(QStringLiteral("Pull OS"), container);
    pullBtn->setMinimumHeight(46);
    auto* sendBtn = makeBarButton(QStringLiteral("Send"), container);
    sendBtn->setMinimumHeight(46);
    auto* sendPasteBtn = makeBarButton(QStringLiteral("Send && Paste"), container);
    sendPasteBtn->setMinimumHeight(46);
    auto* typeBtn = makeBarButton(QStringLiteral("Type Keys"), container);
    typeBtn->setMinimumHeight(46);

    bindClipboardControls(clipboardEdit_, pullBtn, sendBtn, sendPasteBtn, typeBtn);
    clipBtns->addWidget(pullBtn);
    clipBtns->addWidget(sendBtn);
    clipBtns->addWidget(sendPasteBtn);
    clipBtns->addWidget(typeBtn);
    leftCol->addLayout(clipBtns);
    layout->addLayout(leftCol, 3);

    auto* macroBox = new QWidget(container);
    auto* macroGrid = new QGridLayout(macroBox);
    macroGrid->setContentsMargins(0, 0, 0, 0);
    macroGrid->setSpacing(6);

    auto addMacro = [&](int r, int c, const QString& label, bool ctrl, bool alt, bool shift, bool super, uint32_t ks, char32_t ch = 0) {
        auto* btn = makeBarButton(label, macroBox);
        btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        btn->setMinimumHeight(48);
        connect(btn, &QPushButton::clicked, this, [this, ctrl, alt, shift, super, ks, ch]() {
            session_->sendKeyEvents(buildChordEvents(ctrl, alt, shift, super, ks, ch));
        });
        macroGrid->addWidget(btn, r, c);
    };

    addMacro(0, 0, QStringLiteral("Ctrl+Alt+Del"), true, true, false, false, keysym::Delete);
    addMacro(0, 1, QStringLiteral("Ctrl+Shift+Esc"), true, false, true, false, keysym::Escape);
    addMacro(1, 0, QStringLiteral("Alt+Tab"), false, true, false, false, keysym::Tab);
    addMacro(1, 1, QStringLiteral("Alt+F4"), false, true, false, false, keysym::F1 + 3);
    addMacro(2, 0, QStringLiteral("Win+D"), false, false, false, true, 0, U'd');
    addMacro(2, 1, QStringLiteral("Win"), false, false, false, true, 0);
    addMacro(3, 0, QStringLiteral("Ctrl+C"), true, false, false, false, 0, U'c');
    addMacro(3, 1, QStringLiteral("Ctrl+V"), true, false, false, false, 0, U'v');
    addMacro(4, 0, QStringLiteral("Ctrl+Shift+V"), true, false, true, false, 0, U'v');
    addMacro(4, 1, QStringLiteral("Ctrl+Z"), true, false, false, false, 0, U'z');

    layout->addWidget(macroBox, 2);
    return container;
}

QWidget* ControlDeckWidget::buildServersTab()
{
    auto* container = new QWidget(this);
    auto* root = new QVBoxLayout(container);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(8);

    // Top bar: saved server picker + host:port entry + Connect + Forget
    auto* bar = new QHBoxLayout();
    bar->setSpacing(6);

    savedServersCombo_ = new QComboBox(container);
    savedServersCombo_->setObjectName(QStringLiteral("savedServersCombo"));
    savedServersCombo_->setFocusPolicy(Qt::NoFocus);
    savedServersCombo_->setMinimumHeight(46);
    savedServersCombo_->setMinimumWidth(120);
    savedServersCombo_->setMaximumWidth(185);
    connect(savedServersCombo_, &QComboBox::activated, this, [this](int index) {
        const QString profileId = savedServersCombo_->itemData(index).toString();
        if (profileId.isEmpty()) {
            return;
        }
        for (const ServerProfile& p : session_->profiles()) {
            if (p.id == profileId) {
                serverAddressEdit_->setText(p.baseUrl);
                session_->connectToServer(p, false);
                return;
            }
        }
    });
    bar->addWidget(savedServersCombo_);

    serverAddressEdit_ = new QLineEdit(container);
    serverAddressEdit_->setObjectName(QStringLiteral("serverAddressEdit"));
    serverAddressEdit_->setMinimumHeight(46);
    serverAddressEdit_->setPlaceholderText(QStringLiteral("Server host:port (e.g. 100.64.1.2:8080)"));
    connect(serverAddressEdit_, &QLineEdit::returnPressed, this, &ControlDeckWidget::connectFromAddressBar);
    bar->addWidget(serverAddressEdit_, 1);

    serverConnectBtn_ = makeBarButton(QStringLiteral("Connect"), container);
    serverConnectBtn_->setObjectName(QStringLiteral("serverConnectButton"));
    serverConnectBtn_->setMinimumHeight(46);
    serverConnectBtn_->setMinimumWidth(96);
    serverConnectBtn_->setProperty("btnRole", QStringLiteral("accent"));
    connect(serverConnectBtn_, &QPushButton::clicked, this, &ControlDeckWidget::connectFromAddressBar);
    bar->addWidget(serverConnectBtn_);

    forgetServerBtn_ = makeBarButton(QStringLiteral("Forget"), container);
    forgetServerBtn_->setObjectName(QStringLiteral("forgetServerButton"));
    forgetServerBtn_->setMinimumHeight(46);
    forgetServerBtn_->setMinimumWidth(74);
    forgetServerBtn_->setProperty("btnRole", QStringLiteral("danger"));
    connect(forgetServerBtn_, &QPushButton::clicked, this, &ControlDeckWidget::forgetSelectedServer);
    bar->addWidget(forgetServerBtn_);

    root->addLayout(bar);

    serverNoticeLabel_ = new QLabel(container);
    serverNoticeLabel_->setWordWrap(true);
    serverNoticeLabel_->hide();
    root->addWidget(serverNoticeLabel_);

    serverBodyStack_ = new QStackedWidget(container);
    serverBodyStack_->setObjectName(QStringLiteral("serverBodyStack"));

    devicesPage_ = buildDevicesPage(serverBodyStack_);
    loginPage_ = buildLoginPage(serverBodyStack_);
    extraAuthPage_ = buildExtraAuthPage(serverBodyStack_);
    tlsPage_ = buildTlsPage(serverBodyStack_);

    serverBodyStack_->addWidget(devicesPage_);
    serverBodyStack_->addWidget(loginPage_);
    serverBodyStack_->addWidget(extraAuthPage_);
    serverBodyStack_->addWidget(tlsPage_);
    serverBodyStack_->setCurrentWidget(devicesPage_);

    root->addWidget(serverBodyStack_, 1);
    return container;
}

QWidget* ControlDeckWidget::buildDevicesPage(QWidget* parent)
{
    auto* page = new QWidget(parent);
    auto* layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    auto* actionRow = new QHBoxLayout();
    actionRow->setSpacing(6);

    treeSearchEdit_ = new QLineEdit(page);
    treeSearchEdit_->setMinimumHeight(44);
    treeSearchEdit_->setPlaceholderText(QStringLiteral("Filter devices..."));
    connect(treeSearchEdit_, &QLineEdit::textChanged, this, &ControlDeckWidget::filterConnectionTree);
    actionRow->addWidget(treeSearchEdit_, 1);

    auto* refreshBtn = makeBarButton(QStringLiteral("Refresh"), page);
    refreshBtn->setMinimumHeight(44);
    refreshBtn->setMinimumWidth(88);
    connect(refreshBtn, &QPushButton::clicked, this, [this]() {
        if (session_->isLoggedIn()) {
            setServerNotice(QStringLiteral("Refreshing device list..."), false);
            session_->refreshConnectionTrees();
        } else if (serverAddressEdit_ != nullptr && !serverAddressEdit_->text().trimmed().isEmpty()) {
            connectFromAddressBar();
        } else {
            setServerNotice(QStringLiteral("Enter a server address and tap Connect first."), true);
        }
    });
    actionRow->addWidget(refreshBtn);

    auto* reloginBtn = makeBarButton(QStringLiteral("Sign In"), page);
    reloginBtn->setMinimumHeight(44);
    reloginBtn->setMinimumWidth(86);
    connect(reloginBtn, &QPushButton::clicked, this, &ControlDeckWidget::reloginActiveServer);
    actionRow->addWidget(reloginBtn);

    auto* openDeviceBtn = makeBarButton(QStringLiteral("Open Device"), page);
    openDeviceBtn->setMinimumHeight(44);
    openDeviceBtn->setMinimumWidth(118);
    openDeviceBtn->setProperty("btnRole", QStringLiteral("accent"));
    connect(openDeviceBtn, &QPushButton::clicked, this, &ControlDeckWidget::connectSelectedItem);
    actionRow->addWidget(openDeviceBtn);

    layout->addLayout(actionRow);

    devicesHintLabel_ = new QLabel(
        QStringLiteral("Enter a Guacamole server host:port above and tap Connect to list your devices."),
        page);
    devicesHintLabel_->setWordWrap(true);
    devicesHintLabel_->setStyleSheet(QStringLiteral("color: #90a4c2; font-size: 13px; padding: 4px 2px;"));
    layout->addWidget(devicesHintLabel_);

    connectionTree_ = new QTreeWidget(page);
    connectionTree_->setObjectName(QStringLiteral("connectionTree"));
    connectionTree_->setHeaderLabels({QStringLiteral("Device"), QStringLiteral("Protocol"), QStringLiteral("Active")});
    connectionTree_->header()->setStretchLastSection(false);
    connectionTree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    connectionTree_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    connectionTree_->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    connectionTree_->setSelectionMode(QAbstractItemView::SingleSelection);
    connectionTree_->setExpandsOnDoubleClick(false);
    enableTouchScroll(connectionTree_);
    connect(connectionTree_, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item, int) {
        if (item == nullptr) {
            return;
        }
        const int idx = item->data(0, Qt::UserRole).toInt();
        if (idx < 0) {
            item->setExpanded(!item->isExpanded());
            lastTappedConnIdx_ = -1;
            return;
        }
        if (idx == lastTappedConnIdx_ && lastTapTimer_.isValid() && lastTapTimer_.elapsed() <= 650) {
            lastTappedConnIdx_ = -1;
            connectConnectionItem(item);
            return;
        }
        lastTappedConnIdx_ = idx;
        lastTapTimer_.restart();
        setServerNotice(
            QStringLiteral("Selected %1 — tap again or press Open Device to connect.").arg(item->text(0)),
            false);
    });
    connect(connectionTree_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem* item, int) {
        lastTappedConnIdx_ = -1;
        connectConnectionItem(item);
    });
    layout->addWidget(connectionTree_, 1);

    return page;
}

QWidget* ControlDeckWidget::buildLoginPage(QWidget* parent)
{
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    enableTouchScroll(scroll);

    auto* page = new QWidget(scroll);
    auto* outer = new QVBoxLayout(page);
    outer->setContentsMargins(12, 8, 12, 8);
    outer->setSpacing(10);

    loginTitleLabel_ = new QLabel(QStringLiteral("Sign in to Server"), page);
    loginTitleLabel_->setStyleSheet(QStringLiteral("font-size: 16px; font-weight: 700; color: #ffffff;"));
    loginTitleLabel_->setWordWrap(true);
    outer->addWidget(loginTitleLabel_);

    loginMsgLabel_ = new QLabel(page);
    loginMsgLabel_->setWordWrap(true);
    loginMsgLabel_->setStyleSheet(QStringLiteral("color: #f3b562; font-size: 13px; font-weight: 600;"));
    loginMsgLabel_->hide();
    outer->addWidget(loginMsgLabel_);

    auto* form = new QFormLayout();
    form->setSpacing(10);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);

    loginUserEdit_ = new QLineEdit(page);
    loginUserEdit_->setObjectName(QStringLiteral("loginUserEdit"));
    loginUserEdit_->setMinimumHeight(46);
    loginUserEdit_->setPlaceholderText(QStringLiteral("Username"));
    connect(loginUserEdit_, &QLineEdit::returnPressed, this, [this]() {
        loginPassEdit_->setFocus();
    });
    form->addRow(makeFormFieldLabel(QStringLiteral("Username:"), page), loginUserEdit_);

    auto* passRowWidget = new QWidget(page);
    auto* passRow = new QHBoxLayout(passRowWidget);
    passRow->setContentsMargins(0, 0, 0, 0);
    passRow->setSpacing(6);

    loginPassEdit_ = new QLineEdit(passRowWidget);
    loginPassEdit_->setObjectName(QStringLiteral("loginPassEdit"));
    loginPassEdit_->setMinimumHeight(46);
    loginPassEdit_->setEchoMode(QLineEdit::Password);
    loginPassEdit_->setPlaceholderText(QStringLiteral("Password"));
    connect(loginPassEdit_, &QLineEdit::returnPressed, this, &ControlDeckWidget::submitInlineLogin);
    passRow->addWidget(loginPassEdit_, 1);

    loginShowPassBtn_ = makeBarButton(QStringLiteral("Show"), passRowWidget, true);
    loginShowPassBtn_->setMinimumHeight(46);
    loginShowPassBtn_->setMinimumWidth(72);
    connect(loginShowPassBtn_, &QAbstractButton::toggled, this, [this](bool visible) {
        loginPassEdit_->setEchoMode(visible ? QLineEdit::Normal : QLineEdit::Password);
        loginShowPassBtn_->setText(visible ? QStringLiteral("Hide") : QStringLiteral("Show"));
    });
    passRow->addWidget(loginShowPassBtn_);
    form->addRow(makeFormFieldLabel(QStringLiteral("Password:"), page), passRowWidget);

    outer->addLayout(form);

    loginSaveCredsCheck_ = new QCheckBox(QStringLiteral("Save credentials for this server"), page);
    loginSaveCredsCheck_->setFocusPolicy(Qt::NoFocus);
    loginSaveCredsCheck_->setChecked(true);
    loginSaveCredsCheck_->setMinimumHeight(40);
    outer->addWidget(loginSaveCredsCheck_);

    auto* btnRow = new QHBoxLayout();
    btnRow->setSpacing(8);

    auto* cancelBtn = makeBarButton(QStringLiteral("Cancel"), page);
    cancelBtn->setMinimumHeight(48);
    cancelBtn->setMinimumWidth(110);
    connect(cancelBtn, &QPushButton::clicked, this, [this]() {
        serverBodyStack_->setCurrentWidget(devicesPage_);
    });
    btnRow->addWidget(cancelBtn);

    btnRow->addStretch(1);

    auto* submitBtn = makeBarButton(QStringLiteral("Sign In"), page);
    submitBtn->setObjectName(QStringLiteral("loginSubmitButton"));
    submitBtn->setMinimumHeight(48);
    submitBtn->setMinimumWidth(140);
    submitBtn->setProperty("btnRole", QStringLiteral("accent"));
    connect(submitBtn, &QPushButton::clicked, this, &ControlDeckWidget::submitInlineLogin);
    btnRow->addWidget(submitBtn);

    outer->addLayout(btnRow);
    outer->addStretch(1);

    scroll->setWidget(page);
    return scroll;
}

QWidget* ControlDeckWidget::buildExtraAuthPage(QWidget* parent)
{
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    enableTouchScroll(scroll);

    auto* page = new QWidget(scroll);
    auto* outer = new QVBoxLayout(page);
    outer->setContentsMargins(12, 8, 12, 8);
    outer->setSpacing(10);

    auto* titleLbl = new QLabel(QStringLiteral("Additional Verification Required"), page);
    titleLbl->setStyleSheet(QStringLiteral("font-size: 16px; font-weight: 700; color: #ffffff;"));
    outer->addWidget(titleLbl);

    extraAuthMsgLabel_ = new QLabel(page);
    extraAuthMsgLabel_->setWordWrap(true);
    extraAuthMsgLabel_->setStyleSheet(QStringLiteral("color: #c7d4e8; font-size: 13px;"));
    outer->addWidget(extraAuthMsgLabel_);

    extraAuthForm_ = new QFormLayout();
    extraAuthForm_->setSpacing(10);
    outer->addLayout(extraAuthForm_);

    auto* btnRow = new QHBoxLayout();
    btnRow->setSpacing(8);

    auto* cancelBtn = makeBarButton(QStringLiteral("Cancel"), page);
    cancelBtn->setMinimumHeight(48);
    cancelBtn->setMinimumWidth(110);
    connect(cancelBtn, &QPushButton::clicked, this, [this]() {
        serverBodyStack_->setCurrentWidget(devicesPage_);
    });
    btnRow->addWidget(cancelBtn);

    btnRow->addStretch(1);

    auto* submitBtn = makeBarButton(QStringLiteral("Submit"), page);
    submitBtn->setMinimumHeight(48);
    submitBtn->setMinimumWidth(140);
    submitBtn->setProperty("btnRole", QStringLiteral("accent"));
    connect(submitBtn, &QPushButton::clicked, this, &ControlDeckWidget::submitInlineAdditionalCredentials);
    btnRow->addWidget(submitBtn);

    outer->addLayout(btnRow);
    outer->addStretch(1);

    scroll->setWidget(page);
    return scroll;
}

QWidget* ControlDeckWidget::buildTlsPage(QWidget* parent)
{
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    enableTouchScroll(scroll);

    auto* page = new QWidget(scroll);
    auto* outer = new QVBoxLayout(page);
    outer->setContentsMargins(12, 8, 12, 8);
    outer->setSpacing(10);

    auto* titleLbl = new QLabel(QStringLiteral("TLS Certificate Verification"), page);
    titleLbl->setStyleSheet(QStringLiteral("font-size: 16px; font-weight: 700; color: #ffffff;"));
    outer->addWidget(titleLbl);

    tlsHeadlineLabel_ = new QLabel(page);
    tlsHeadlineLabel_->setWordWrap(true);
    outer->addWidget(tlsHeadlineLabel_);

    auto* fpLabel = makeFormFieldLabel(QStringLiteral("SHA-256 Fingerprint:"), page);
    outer->addWidget(fpLabel);

    tlsFingerprintEdit_ = new QLineEdit(page);
    tlsFingerprintEdit_->setReadOnly(true);
    tlsFingerprintEdit_->setMinimumHeight(46);
    outer->addWidget(tlsFingerprintEdit_);

    auto* btnRow = new QHBoxLayout();
    btnRow->setSpacing(8);

    auto* cancelBtn = makeBarButton(QStringLiteral("Cancel"), page);
    cancelBtn->setMinimumHeight(48);
    cancelBtn->setMinimumWidth(110);
    connect(cancelBtn, &QPushButton::clicked, this, [this]() {
        serverBodyStack_->setCurrentWidget(devicesPage_);
    });
    btnRow->addWidget(cancelBtn);

    btnRow->addStretch(1);

    auto* trustBtn = makeBarButton(QStringLiteral("Trust Certificate"), page);
    trustBtn->setMinimumHeight(48);
    trustBtn->setMinimumWidth(170);
    trustBtn->setProperty("btnRole", QStringLiteral("accent"));
    connect(trustBtn, &QPushButton::clicked, this, [this]() {
        session_->trustCertificate(pendingTlsHostKey_, pendingTlsFingerprint_);
        setServerNotice(QStringLiteral("Certificate trusted — connecting..."), false);
        serverBodyStack_->setCurrentWidget(devicesPage_);
        session_->retryAfterTlsTrust();
    });
    btnRow->addWidget(trustBtn);

    outer->addLayout(btnRow);
    outer->addStretch(1);

    scroll->setWidget(page);
    return scroll;
}

void ControlDeckWidget::setServerNotice(const QString& text, bool isError)
{
    if (serverNoticeLabel_ == nullptr) {
        return;
    }
    if (text.trimmed().isEmpty()) {
        serverNoticeLabel_->clear();
        serverNoticeLabel_->hide();
        return;
    }
    if (isError) {
        serverNoticeLabel_->setStyleSheet(QStringLiteral(
            "background-color: #3a1f24; color: #ffd4d8; border: 1px solid #8f3b43;"
            "border-radius: 6px; padding: 6px 10px; font-size: 13px; font-weight: 600;"));
    } else {
        serverNoticeLabel_->setStyleSheet(QStringLiteral(
            "background-color: #1c2638; color: #b9d2f7; border: 1px solid #354b70;"
            "border-radius: 6px; padding: 6px 10px; font-size: 13px; font-weight: 600;"));
    }
    serverNoticeLabel_->setText(text);
    serverNoticeLabel_->show();
}

void ControlDeckWidget::refreshServerList()
{
    if (savedServersCombo_ == nullptr) {
        return;
    }
    const QSignalBlocker blocker(savedServersCombo_);
    const QString prevSelectedId = savedServersCombo_->currentData().toString();
    savedServersCombo_->clear();

    const QVector<ServerProfile>& profiles = session_->profiles();
    if (profiles.isEmpty()) {
        savedServersCombo_->addItem(QStringLiteral("Saved (0)"), QString());
        if (forgetServerBtn_ != nullptr) {
            forgetServerBtn_->setEnabled(false);
        }
        return;
    }

    if (forgetServerBtn_ != nullptr) {
        forgetServerBtn_->setEnabled(true);
    }

    savedServersCombo_->addItem(
        QStringLiteral("Saved (%1)...").arg(profiles.size()),
        QString());

    int selectIndex = 0;
    const QString targetId = !session_->activeProfileId().isEmpty()
        ? session_->activeProfileId()
        : prevSelectedId;

    for (int i = 0; i < profiles.size(); ++i) {
        const ServerProfile& p = profiles.at(i);
        QString label = p.name.isEmpty() ? p.baseUrl : p.name;
        if (session_->hasSavedCredentials(p.id)) {
            label += QStringLiteral(" ★");
        }
        savedServersCombo_->addItem(label, p.id);
        if (!targetId.isEmpty() && p.id == targetId) {
            selectIndex = i + 1;
        }
    }

    savedServersCombo_->setCurrentIndex(selectIndex);
    if (serverAddressEdit_ != nullptr && serverAddressEdit_->text().trimmed().isEmpty()) {
        const int fallbackIdx = (selectIndex > 0) ? (selectIndex - 1) : 0;
        if (fallbackIdx < profiles.size()) {
            serverAddressEdit_->setText(profiles.at(fallbackIdx).baseUrl);
        }
    }
}

void ControlDeckWidget::connectFromAddressBar()
{
    if (serverAddressEdit_ == nullptr) {
        return;
    }
    const QString raw = serverAddressEdit_->text().trimmed();
    if (raw.isEmpty()) {
        setServerNotice(QStringLiteral("Enter a Guacamole server address (e.g. 100.64.1.2:8080)."), true);
        return;
    }

    const ServerProfile profile = session_->findOrCreateProfileForAddress(raw);
    if (profile.id.isEmpty()) {
        setServerNotice(QStringLiteral("Invalid server address: %1").arg(raw), true);
        return;
    }
    session_->connectToServer(profile, false);
}

void ControlDeckWidget::forgetSelectedServer()
{
    QString profileId = savedServersCombo_ != nullptr
        ? savedServersCombo_->currentData().toString()
        : QString();

    if (profileId.isEmpty() && serverAddressEdit_ != nullptr) {
        const QString addr = serverAddressEdit_->text().trimmed();
        for (const ServerProfile& p : session_->profiles()) {
            if (p.baseUrl.compare(addr, Qt::CaseInsensitive) == 0
                || p.name.compare(addr, Qt::CaseInsensitive) == 0) {
                profileId = p.id;
                break;
            }
        }
    }

    if (profileId.isEmpty()) {
        profileId = session_->activeProfileId();
    }
    if (profileId.isEmpty()) {
        return;
    }

    const bool removingActive = (profileId == session_->activeProfileId());
    session_->removeProfile(profileId);
    if (removingActive && connectionTree_ != nullptr) {
        lastTappedConnIdx_ = -1;
        lastConnectDeviceKey_.clear();
        loadedConnections_.clear();
        connectionTree_->clear();
        if (devicesHintLabel_ != nullptr) {
            devicesHintLabel_->show();
        }
    }
    if (serverAddressEdit_ != nullptr) {
        serverAddressEdit_->clear();
    }
    if (serverBodyStack_ != nullptr && devicesPage_ != nullptr) {
        serverBodyStack_->setCurrentWidget(devicesPage_);
    }
    setServerNotice(QStringLiteral("Removed saved server and credentials."), false);
}

void ControlDeckWidget::reloginActiveServer()
{
    QString raw = serverAddressEdit_ != nullptr ? serverAddressEdit_->text().trimmed() : QString();
    if (!raw.isEmpty()) {
        const ServerProfile profile = session_->findOrCreateProfileForAddress(raw);
        if (!profile.id.isEmpty()) {
            session_->connectToServer(profile, true);
            return;
        }
    }
    const QString activeId = session_->activeProfileId();
    for (const ServerProfile& p : session_->profiles()) {
        if (p.id == activeId) {
            session_->connectToServer(p, true);
            return;
        }
    }
    setServerNotice(QStringLiteral("Enter a server address first."), true);
}

void ControlDeckWidget::populateConnectionTree(const QVector<ConnectionGroupNode>& trees)
{
    lastTappedConnIdx_ = -1;
    lastConnectDeviceKey_.clear();
    loadedConnections_.clear();
    connectionTree_->clear();

    auto addGroup = [&](auto& self, const ConnectionGroupNode& group, QTreeWidgetItem* parentItem) -> void {
        for (const ConnectionNode& conn : group.childConnections) {
            const int idx = static_cast<int>(loadedConnections_.size());
            loadedConnections_.append(conn);
            auto* item = parentItem != nullptr
                ? new QTreeWidgetItem(parentItem)
                : new QTreeWidgetItem(connectionTree_);
            item->setText(0, conn.name);
            item->setText(1, conn.protocol.toUpper());
            item->setText(2, QString::number(conn.activeConnections));
            item->setData(0, Qt::UserRole, idx);
        }
        for (const ConnectionGroupNode& sub : group.childGroups) {
            auto* groupItem = parentItem != nullptr
                ? new QTreeWidgetItem(parentItem)
                : new QTreeWidgetItem(connectionTree_);
            groupItem->setText(0, sub.name);
            groupItem->setText(1, QStringLiteral("FOLDER"));
            groupItem->setData(0, Qt::UserRole, -1);
            self(self, sub, groupItem);
            groupItem->setExpanded(true);
        }
    };

    for (const ConnectionGroupNode& root : trees) {
        if (trees.size() > 1) {
            auto* dsItem = new QTreeWidgetItem(connectionTree_);
            dsItem->setText(0, root.dataSource);
            dsItem->setText(1, QStringLiteral("SOURCE"));
            dsItem->setData(0, Qt::UserRole, -1);
            addGroup(addGroup, root, dsItem);
            dsItem->setExpanded(true);
        } else {
            addGroup(addGroup, root, nullptr);
        }
    }

    if (devicesHintLabel_ != nullptr) {
        devicesHintLabel_->setVisible(loadedConnections_.isEmpty());
    }
    filterConnectionTree(treeSearchEdit_->text());
}

void ControlDeckWidget::filterConnectionTree(const QString& query)
{
    const QString needle = query.trimmed();
    auto filterNode = [&](auto& self, QTreeWidgetItem* item) -> bool {
        const int connIdx = item->data(0, Qt::UserRole).toInt();
        if (connIdx >= 0) {
            const bool match = needle.isEmpty()
                || item->text(0).contains(needle, Qt::CaseInsensitive)
                || item->text(1).contains(needle, Qt::CaseInsensitive);
            item->setHidden(!match);
            return match;
        }
        bool anyChildVisible = false;
        for (int i = 0; i < item->childCount(); ++i) {
            if (self(self, item->child(i))) {
                anyChildVisible = true;
            }
        }
        item->setHidden(!anyChildVisible && !needle.isEmpty());
        return anyChildVisible;
    };

    for (int i = 0; i < connectionTree_->topLevelItemCount(); ++i) {
        filterNode(filterNode, connectionTree_->topLevelItem(i));
    }
}

void ControlDeckWidget::connectConnectionItem(QTreeWidgetItem* item)
{
    if (item == nullptr) {
        return;
    }
    const int idx = item->data(0, Qt::UserRole).toInt();
    if (idx < 0 || idx >= loadedConnections_.size()) {
        return;
    }
    const ConnectionNode node = loadedConnections_.at(idx);
    const QString devKey = node.dataSource + QLatin1Char(':') + node.identifier;
    if (devKey == lastConnectDeviceKey_
        && lastConnectLaunchTimer_.isValid()
        && lastConnectLaunchTimer_.elapsed() < 400) {
        return;
    }
    lastConnectDeviceKey_ = devKey;
    lastConnectLaunchTimer_.restart();

    setServerNotice(QStringLiteral("Connecting to %1...").arg(node.name), false);

    QSize pxSize(1280, 720);
    int dpi = 96;
    if (screenInfoProvider_) {
        const auto info = screenInfoProvider_();
        pxSize = info.first;
        dpi = info.second;
    }
    session_->connectToConnection(node, pxSize, dpi);
}

void ControlDeckWidget::connectSelectedItem()
{
    QTreeWidgetItem* item = connectionTree_->currentItem();
    if (item == nullptr) {
        setServerNotice(QStringLiteral("Tap a device in the list first."), true);
        return;
    }
    const int idx = item->data(0, Qt::UserRole).toInt();
    if (idx < 0 || idx >= loadedConnections_.size()) {
        setServerNotice(QStringLiteral("Select a device (not a folder) first."), true);
        return;
    }
    lastConnectDeviceKey_.clear();
    connectConnectionItem(item);
}

void ControlDeckWidget::showInlineLogin(
    const ServerProfile& profile,
    const QString& resolvedBaseUrl,
    const QString& message)
{
    pendingLoginProfile_ = profile;
    pendingResolvedBaseUrl_ = resolvedBaseUrl;

    const QString displayServer = profile.name.isEmpty() ? resolvedBaseUrl : profile.name;
    loginTitleLabel_->setText(QStringLiteral("Sign in to %1").arg(displayServer));

    if (!message.isEmpty()) {
        loginMsgLabel_->setText(message);
        loginMsgLabel_->show();
    } else {
        loginMsgLabel_->clear();
        loginMsgLabel_->hide();
    }

    QString prefillUser = profile.username;
    if (prefillUser.isEmpty()) {
        if (const auto saved = session_->savedCredentials(profile.id)) {
            prefillUser = saved->username;
        }
    }
    loginUserEdit_->setText(prefillUser);
    loginPassEdit_->clear();
    {
        const QSignalBlocker blocker(loginShowPassBtn_);
        loginShowPassBtn_->setChecked(false);
        loginShowPassBtn_->setText(QStringLiteral("Show"));
        loginPassEdit_->setEchoMode(QLineEdit::Password);
    }
    loginSaveCredsCheck_->setChecked(true);

    setServerNotice(QString(), false);
    if (tabs_ != nullptr) {
        tabs_->setCurrentIndex(4);
    }
    serverBodyStack_->setCurrentWidget(loginPage_);

    if (prefillUser.isEmpty()) {
        loginUserEdit_->setFocus();
    } else {
        loginPassEdit_->setFocus();
    }
}

void ControlDeckWidget::submitInlineLogin()
{
    const QString username = loginUserEdit_->text().trimmed();
    const QString password = loginPassEdit_->text();
    const bool saveCreds = loginSaveCredsCheck_->isChecked();

    pendingLoginProfile_.username = username;
    pendingLoginFields_ = {
        {QStringLiteral("username"), username},
        {QStringLiteral("password"), password},
    };

    setServerNotice(QStringLiteral("Signing in..."), false);
    serverBodyStack_->setCurrentWidget(devicesPage_);
    session_->loginWithCredentials(
        pendingLoginProfile_,
        pendingResolvedBaseUrl_,
        username,
        password,
        saveCreds);
}

void ControlDeckWidget::showInlineAdditionalCredentials(
    const QString& baseUrl,
    const QVector<AuthField>& fields,
    const QString& message)
{
    pendingExtraAuthBaseUrl_ = baseUrl;
    extraAuthInputs_.clear();

    if (pendingLoginFields_.isEmpty()) {
        if (const auto saved = session_->savedCredentials(session_->activeProfileId())) {
            pendingLoginFields_.insert(QStringLiteral("username"), saved->username);
            pendingLoginFields_.insert(QStringLiteral("password"), saved->password);
        }
    }

    while (extraAuthForm_->rowCount() > 0) {
        extraAuthForm_->removeRow(0);
    }

    if (!message.isEmpty()) {
        extraAuthMsgLabel_->setText(message);
        extraAuthMsgLabel_->show();
    } else {
        extraAuthMsgLabel_->clear();
        extraAuthMsgLabel_->hide();
    }

    QLineEdit* firstInput = nullptr;
    for (const AuthField& field : fields) {
        if (field.extra.contains(QStringLiteral("secret"))) {
            const QString secret = field.extra.value(QStringLiteral("secret")).toString();
            auto* secretEdit = new QLineEdit(secret, extraAuthPage_);
            secretEdit->setMinimumHeight(44);
            secretEdit->setReadOnly(true);
            extraAuthForm_->addRow(
                makeFormFieldLabel(QStringLiteral("TOTP Enrolment Secret:"), extraAuthPage_),
                secretEdit);
        }

        auto* edit = new QLineEdit(extraAuthPage_);
        edit->setMinimumHeight(46);
        if (field.type == QLatin1String("PASSWORD")
            || field.name.contains(QLatin1String("password"), Qt::CaseInsensitive)) {
            edit->setEchoMode(QLineEdit::Password);
        }
        if (pendingLoginFields_.contains(field.name) && field.type != QLatin1String("GUAC_TOTP_CODE")) {
            edit->setText(pendingLoginFields_.value(field.name));
        }
        connect(edit, &QLineEdit::returnPressed, this, &ControlDeckWidget::submitInlineAdditionalCredentials);
        extraAuthForm_->addRow(makeFormFieldLabel(field.name + QLatin1Char(':'), extraAuthPage_), edit);
        extraAuthInputs_.insert(field.name, edit);
        if (firstInput == nullptr) {
            firstInput = edit;
        }
    }

    setServerNotice(QString(), false);
    if (tabs_ != nullptr) {
        tabs_->setCurrentIndex(4);
    }
    serverBodyStack_->setCurrentWidget(extraAuthPage_);
    if (firstInput != nullptr) {
        firstInput->setFocus();
    }
}

void ControlDeckWidget::submitInlineAdditionalCredentials()
{
    for (auto it = extraAuthInputs_.cbegin(); it != extraAuthInputs_.cend(); ++it) {
        if (!it.value().isNull()) {
            pendingLoginFields_.insert(it.key(), it.value()->text());
        }
    }
    setServerNotice(QStringLiteral("Verifying credentials..."), false);
    serverBodyStack_->setCurrentWidget(devicesPage_);
    session_->submitExtraAuthFields(pendingExtraAuthBaseUrl_, pendingLoginFields_);
}

void ControlDeckWidget::showInlineTrustCertificate(
    const QString& hostKey,
    const QString& fingerprint,
    const QSslCertificate&,
    bool isMismatch)
{
    pendingTlsHostKey_ = hostKey;
    pendingTlsFingerprint_ = fingerprint;

    const QString headline = isMismatch
        ? QStringLiteral("WARNING: The certificate presented by %1 does NOT match your previously pinned certificate!").arg(hostKey)
        : QStringLiteral("The certificate presented by %1 is not trusted by the system CA store.").arg(hostKey);
    tlsHeadlineLabel_->setText(headline);
    tlsHeadlineLabel_->setStyleSheet(isMismatch
            ? QStringLiteral("color: #ff9aa2; font-size: 14px; font-weight: 700;")
            : QStringLiteral("color: #f3c46b; font-size: 14px; font-weight: 600;"));
    tlsFingerprintEdit_->setText(fingerprint);

    setServerNotice(QString(), false);
    if (tabs_ != nullptr) {
        tabs_->setCurrentIndex(4);
    }
    serverBodyStack_->setCurrentWidget(tlsPage_);
}

void ControlDeckWidget::promptRequiredParameters(const QStringList& names)
{
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Device Passcode Required"));
    dlg.setMinimumWidth(460);
    auto* form = new QFormLayout(&dlg);
    QMap<QString, QLineEdit*> edits;

    for (const QString& name : names) {
        auto* edit = new QLineEdit(&dlg);
        edit->setMinimumHeight(42);
        if (name.contains(QLatin1String("password"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("passphrase"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("pin"), Qt::CaseInsensitive)
            || name.contains(QLatin1String("secret"), Qt::CaseInsensitive)) {
            edit->setEchoMode(QLineEdit::Password);
        }
        form->addRow(name + QLatin1Char(':'), edit);
        edits.insert(name, edit);
    }

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(buttons);

    if (dlg.exec() != QDialog::Accepted) {
        session_->disconnectSession();
        return;
    }

    QMap<QString, QString> values;
    for (auto it = edits.cbegin(); it != edits.cend(); ++it) {
        values.insert(it.key(), it.value()->text());
    }
    session_->sendRequiredParameters(values);
}

} // namespace duoguac
