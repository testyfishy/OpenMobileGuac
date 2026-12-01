#include "ui/ControlDeckWidget.h"

#include "core/GuacKeysyms.h"
#include "ui/HapticFeedback.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/TouchKeyboardWidget.h"
#include "ui/TrackpadWidget.h"
#include "ui/ViewportModel.h"
#include "ui/VisualToggleCard.h"
#include "ui/VoiceDictator.h"

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractScrollArea>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScroller>
#include <QScrollerProperties>
#include <QSettings>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSlider>
#include <QSplitter>
#include <QStackedWidget>
#include <QStyle>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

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

QLabel* makeSectionHeader(const QString& text, QWidget* parent)
{
    auto* lbl = new QLabel(text, parent);
    lbl->setStyleSheet(QStringLiteral(
        "color: #8fb4eb; font-size: 13px; font-weight: 700; letter-spacing: 0.5px; padding: 4px 2px 2px 2px;"));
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

QWidget* makeSettingsCard(QWidget* parent)
{
    auto* card = new QFrame(parent);
    card->setStyleSheet(QStringLiteral(
        "QFrame { background-color: #1a202b; border: 1px solid #2c3545; border-radius: 10px; }"
        "QLabel { background: transparent; border: none; }"));
    return card;
}

class BackdropOverlay final : public QWidget {
public:
    BackdropOverlay(QWidget* parent, std::function<void()> onBackdropTap)
        : QWidget(parent)
        , onBackdropTap_(std::move(onBackdropTap))
    {
        setAttribute(Qt::WA_StyledBackground, true);
        setStyleSheet(QStringLiteral("background-color: rgba(10, 13, 19, 205);"));
    }

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (childAt(event->position().toPoint()) == nullptr && onBackdropTap_) {
            onBackdropTap_();
        }
        event->accept();
    }

private:
    std::function<void()> onBackdropTap_;
};

} // namespace

ControlDeckWidget::ControlDeckWidget(
    SessionManager* session,
    RemoteDisplayWidget* display,
    QWidget* parent)
    : QWidget(parent)
    , session_(session)
    , display_(display)
    , voiceDictator_(new VoiceDictator(this))
{
    loadPreferences();
    voiceDictator_->setMaxRecordingSeconds(voiceMaxRecordSeconds_);
    voiceDictator_->setLiveDraftEnabled(voiceLiveDraftEnabled_);
    voiceDictator_->setTwoPassPolishEnabled(voiceTwoPassPolishEnabled_);
    if (!voiceSelectedModel_.isEmpty()) {
        voiceDictator_->setModelPathOverride(voiceSelectedModel_);
    }

    buildUi();
    applyTrackpadSettingsToAll();
    applyKeyboardSettingsToAll();
    applySmartFeatureSettings();
    refreshServerList();
    updateActiveServerBanner();
    refreshVoiceModelsUi();

    connect(voiceDictator_, &VoiceDictator::stateChanged, this, &ControlDeckWidget::updateVoiceUi);
    connect(voiceDictator_, &VoiceDictator::inputLevelChanged, this, &ControlDeckWidget::updateVoiceLevels);
    connect(voiceDictator_, &VoiceDictator::partialTranscriptionReady, this, &ControlDeckWidget::handleVoicePartialDraft);
    connect(voiceDictator_, &VoiceDictator::transcriptionReady, this, &ControlDeckWidget::handleVoiceTranscript);
    connect(voiceDictator_, &VoiceDictator::errorOccurred, this, &ControlDeckWidget::handleVoiceError);

    connect(session_, &SessionManager::profilesChanged, this, [this]() {
        refreshServerList();
        updateActiveServerBanner();
    });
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
        updateActiveServerBanner();
        if (serverBodyStack_ != nullptr && devicesPage_ != nullptr) {
            serverBodyStack_->setCurrentWidget(devicesPage_);
        }
    });
    connect(session_, &SessionManager::authFailed, this, [this](const QString& msg) {
        statusLabel_->setText(msg);
        setServerNotice(msg, true);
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
            updateActiveServerBanner();
            if (serverBodyStack_ != nullptr && devicesPage_ != nullptr) {
                serverBodyStack_->setCurrentWidget(devicesPage_);
            }
            if (isSettingsOpen()
                && settingsStack_ != nullptr
                && settingsStack_->currentIndex() == static_cast<int>(SettingsSection::Server)) {
                closeSettings();
                if (tabs_ != nullptr) {
                    tabs_->setCurrentIndex(4);
                }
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
                updateLinkQualityBadge({});
                if (typeHintButton_ != nullptr) {
                    typeHintButton_->hide();
                }
                keyboard_->releaseLockedModifiers();
                for (const QPointer<TouchKeyboardWidget>& kb : splitKeyboards_) {
                    if (!kb.isNull()) {
                        kb->releaseLockedModifiers();
                    }
                }
            } else if (state == SessionManager::ConnectionState::Connected && !isSettingsOpen() && tabs_->currentIndex() == 4) {
                tabs_->setCurrentIndex(0);
            }
        });

    connect(session_, &SessionManager::linkQualityChanged, this, &ControlDeckWidget::updateLinkQualityBadge);
    connect(session_, &SessionManager::cursorClassChanged, this, [this](CursorClassifier::CursorClass cls) {
        if (trackpad_ != nullptr) {
            trackpad_->setCursorClass(cls);
        }
        splitTrackpads_.removeIf([](const QPointer<TrackpadWidget>& p) { return p.isNull(); });
        for (const QPointer<TrackpadWidget>& pad : splitTrackpads_) {
            if (!pad.isNull()) {
                pad->setCursorClass(cls);
            }
        }
    });
    connect(session_, &SessionManager::ibeamClicked, this, &ControlDeckWidget::showIbeamTypePill);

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

ControlDeckWidget::~ControlDeckWidget()
{
    if (voiceDictator_ != nullptr) {
        voiceDictator_->disconnect(this);
        voiceDictator_->cancel();
    }
}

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

void ControlDeckWidget::openSettings(SettingsSection section)
{
    if (deckStack_ == nullptr || settingsPane_ == nullptr) {
        return;
    }
    const int idx = std::clamp(static_cast<int>(section), 0, static_cast<int>(settingsNavButtons_.size()) - 1);
    if (settingsStack_ != nullptr) {
        settingsStack_->setCurrentIndex(idx);
    }
    for (int i = 0; i < settingsNavButtons_.size(); ++i) {
        const QSignalBlocker blocker(settingsNavButtons_[i]);
        settingsNavButtons_[i]->setChecked(i == idx);
    }
    deckStack_->setCurrentWidget(settingsPane_);
    if (settingsButton_ != nullptr) {
        const QSignalBlocker blocker(settingsButton_);
        settingsButton_->setChecked(true);
    }
    if (section == SettingsSection::Keyboard && toggleKbHaptics_ != nullptr) {
        const QSignalBlocker blocker(toggleKbHaptics_);
        toggleKbHaptics_->setChecked(HapticFeedback::instance().isEnabled());
    } else if (section == SettingsSection::Voice) {
        refreshVoiceModelsUi();
    }
}

void ControlDeckWidget::closeSettings()
{
    if (deckStack_ == nullptr || tabs_ == nullptr) {
        return;
    }
    deckStack_->setCurrentWidget(tabs_);
    if (settingsButton_ != nullptr) {
        const QSignalBlocker blocker(settingsButton_);
        settingsButton_->setChecked(false);
    }
}

bool ControlDeckWidget::isSettingsOpen() const noexcept
{
    return deckStack_ != nullptr && settingsPane_ != nullptr && deckStack_->currentWidget() == settingsPane_;
}

void ControlDeckWidget::showExitConfirmation()
{
    if (exitConfirmOverlay_ == nullptr) {
        return;
    }
    if (exitConfirmMessageLabel_ != nullptr) {
        const bool active = session_ != nullptr
            && session_->connectionState() != SessionManager::ConnectionState::Disconnected;
        exitConfirmMessageLabel_->setText(active
                ? QStringLiteral("You have an active remote session. Exiting will disconnect it and close DuoGuac.")
                : QStringLiteral("Are you sure you want to exit DuoGuac?"));
    }
    exitConfirmOverlay_->setGeometry(rect());
    exitConfirmOverlay_->show();
    exitConfirmOverlay_->raise();
}

void ControlDeckWidget::hideExitConfirmation()
{
    if (exitConfirmOverlay_ != nullptr) {
        exitConfirmOverlay_->hide();
    }
}

bool ControlDeckWidget::isExitConfirmationOpen() const noexcept
{
    return exitConfirmOverlay_ != nullptr && !exitConfirmOverlay_->isHidden();
}

void ControlDeckWidget::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    if (exitConfirmOverlay_ != nullptr && !exitConfirmOverlay_->isHidden()) {
        exitConfirmOverlay_->setGeometry(rect());
        exitConfirmOverlay_->raise();
    }
}

void ControlDeckWidget::selectTabByName(const QString& tabName)
{
    if (tabs_ == nullptr) {
        return;
    }
    const QString key = tabName.trimmed().toLower();
    if (key == QLatin1String("settings") || key == QLatin1String("settings:server")) {
        openSettings(SettingsSection::Server);
        return;
    }
    if (key == QLatin1String("settings:trackpad")) {
        openSettings(SettingsSection::Trackpad);
        return;
    }
    if (key == QLatin1String("settings:keyboard")) {
        openSettings(SettingsSection::Keyboard);
        return;
    }
    if (key == QLatin1String("settings:voice")) {
        openSettings(SettingsSection::Voice);
        return;
    }

    if (key == QLatin1String("keyboard")) {
        closeSettings();
        tabs_->setCurrentIndex(0);
    } else if (key == QLatin1String("trackpad")) {
        closeSettings();
        tabs_->setCurrentIndex(1);
    } else if (key == QLatin1String("split")) {
        closeSettings();
        tabs_->setCurrentIndex(2);
    } else if (key == QLatin1String("clipboard") || key == QLatin1String("macros")) {
        closeSettings();
        tabs_->setCurrentIndex(3);
    } else if (key == QLatin1String("devices") || key == QLatin1String("servers")) {
        closeSettings();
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
    if (key == QLatin1String("macros") || key == QLatin1String("macro") || key == QLatin1String("voice")) {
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

void ControlDeckWidget::setTrackpadSettings(const TrackpadSettings& settings)
{
    trackpadSettings_ = settings;
    trackpadSettings_.sensitivity = std::clamp(trackpadSettings_.sensitivity, 0.5, 3.0);
    applyTrackpadSettingsToAll();
    syncTrackpadSettingsControls();
    saveTrackpadSettings();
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

void ControlDeckWidget::loadPreferences()
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    const QString leftKey = settings.value(QStringLiteral("ui/splitLeft"), QStringLiteral("keyboard")).toString();
    const QString rightKey = settings.value(QStringLiteral("ui/splitRight"), QStringLiteral("trackpad")).toString();
    splitLeftKind_ = parseSplitPaneKind(leftKey).value_or(SplitPaneKind::Keyboard);
    splitRightKind_ = parseSplitPaneKind(rightKey).value_or(SplitPaneKind::Trackpad);

    trackpadSettings_.sensitivity = std::clamp(
        settings.value(QStringLiteral("trackpad/sensitivity"), 1.4).toReal(),
        0.5,
        3.0);
    trackpadSettings_.pointerAcceleration = settings.value(QStringLiteral("trackpad/acceleration"), true).toBool();
    trackpadSettings_.magneticPrecision = settings.value(QStringLiteral("trackpad/magneticPrecision"), true).toBool();
    trackpadSettings_.tapToLeftClick = settings.value(QStringLiteral("trackpad/tapLeft"), true).toBool();
    trackpadSettings_.twoFingerRightClick = settings.value(QStringLiteral("trackpad/twoFingerRight"), true).toBool();
    trackpadSettings_.twoFingerScroll = settings.value(QStringLiteral("trackpad/twoFingerScroll"), true).toBool();
    trackpadSettings_.naturalScroll = settings.value(QStringLiteral("trackpad/naturalScroll"), false).toBool();
    trackpadSettings_.showSpeedBar = settings.value(QStringLiteral("trackpad/showSpeedBar"), false).toBool();
    trackpadSettings_.showScrollButtons = settings.value(QStringLiteral("trackpad/showScrollButtons"), false).toBool();

    kbHapticsEnabled_ = settings.value(QStringLiteral("keyboard/haptics"), true).toBool();
    kbPreviewEnabled_ = settings.value(QStringLiteral("keyboard/keyPreview"), true).toBool();
    kbSpaceSlideEnabled_ = settings.value(QStringLiteral("keyboard/spacebarSlide"), true).toBool();
    smartFollowEnabled_ = settings.value(QStringLiteral("display/smartFollow"), true).toBool();
    predictiveEchoEnabled_ = settings.value(QStringLiteral("keyboard/predictiveEcho"), true).toBool();
    precisionLoupeEnabled_ = settings.value(QStringLiteral("display/precisionLoupe"), false).toBool();
    HapticFeedback::instance().setEnabled(kbHapticsEnabled_);

    voicePasteViaClipboard_ = settings.value(QStringLiteral("voice/pasteViaClipboard"), false).toBool();
    voiceTrailingSpace_ = settings.value(QStringLiteral("voice/trailingSpace"), true).toBool();
    voiceLiveDraftEnabled_ = settings.value(QStringLiteral("voice/liveDraft"), true).toBool();
    voiceTwoPassPolishEnabled_ = settings.value(QStringLiteral("voice/twoPassPolish"), false).toBool();
    voiceMaxRecordSeconds_ = std::clamp(
        settings.value(QStringLiteral("voice/maxRecordSeconds"), VoiceDictator::kDefaultMaxRecordSeconds).toInt(),
        VoiceDictator::kMinMaxRecordSeconds,
        VoiceDictator::kMaxMaxRecordSeconds);
    voiceSelectedModel_ = settings.value(QStringLiteral("voice/modelPath"), QString()).toString();
}

void ControlDeckWidget::saveSplitPreferences() const
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    settings.setValue(QStringLiteral("ui/splitLeft"), paneKindToKey(splitLeftKind_));
    settings.setValue(QStringLiteral("ui/splitRight"), paneKindToKey(splitRightKind_));
}

void ControlDeckWidget::saveTrackpadSettings() const
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    settings.setValue(QStringLiteral("trackpad/sensitivity"), trackpadSettings_.sensitivity);
    settings.setValue(QStringLiteral("trackpad/acceleration"), trackpadSettings_.pointerAcceleration);
    settings.setValue(QStringLiteral("trackpad/magneticPrecision"), trackpadSettings_.magneticPrecision);
    settings.setValue(QStringLiteral("trackpad/tapLeft"), trackpadSettings_.tapToLeftClick);
    settings.setValue(QStringLiteral("trackpad/twoFingerRight"), trackpadSettings_.twoFingerRightClick);
    settings.setValue(QStringLiteral("trackpad/twoFingerScroll"), trackpadSettings_.twoFingerScroll);
    settings.setValue(QStringLiteral("trackpad/naturalScroll"), trackpadSettings_.naturalScroll);
    settings.setValue(QStringLiteral("trackpad/showSpeedBar"), trackpadSettings_.showSpeedBar);
    settings.setValue(QStringLiteral("trackpad/showScrollButtons"), trackpadSettings_.showScrollButtons);
    settings.setValue(QStringLiteral("display/precisionLoupe"), precisionLoupeEnabled_);
}

void ControlDeckWidget::saveKeyboardSettings() const
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    settings.setValue(QStringLiteral("keyboard/haptics"), kbHapticsEnabled_);
    settings.setValue(QStringLiteral("keyboard/keyPreview"), kbPreviewEnabled_);
    settings.setValue(QStringLiteral("keyboard/spacebarSlide"), kbSpaceSlideEnabled_);
    settings.setValue(QStringLiteral("display/smartFollow"), smartFollowEnabled_);
    settings.setValue(QStringLiteral("keyboard/predictiveEcho"), predictiveEchoEnabled_);
}

void ControlDeckWidget::saveVoiceSettings() const
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    settings.setValue(QStringLiteral("voice/pasteViaClipboard"), voicePasteViaClipboard_);
    settings.setValue(QStringLiteral("voice/trailingSpace"), voiceTrailingSpace_);
    settings.setValue(QStringLiteral("voice/liveDraft"), voiceLiveDraftEnabled_);
    settings.setValue(QStringLiteral("voice/twoPassPolish"), voiceTwoPassPolishEnabled_);
    settings.setValue(QStringLiteral("voice/maxRecordSeconds"), voiceMaxRecordSeconds_);
    settings.setValue(QStringLiteral("voice/modelPath"), voiceSelectedModel_);
}

void ControlDeckWidget::applyTrackpadSettingsToAll()
{
    if (trackpad_ != nullptr) {
        trackpad_->applySettings(trackpadSettings_);
    }
    splitTrackpads_.removeIf([](const QPointer<TrackpadWidget>& p) { return p.isNull(); });
    for (const QPointer<TrackpadWidget>& pad : splitTrackpads_) {
        if (!pad.isNull()) {
            pad->applySettings(trackpadSettings_);
        }
    }
}

void ControlDeckWidget::applyKeyboardSettingsToAll()
{
    HapticFeedback::instance().setEnabled(kbHapticsEnabled_);
    auto applyOne = [this](TouchKeyboardWidget* kb) {
        if (kb == nullptr) {
            return;
        }
        kb->setKeyPreviewEnabled(kbPreviewEnabled_);
        kb->setSpacebarSlideEnabled(kbSpaceSlideEnabled_);
        kb->syncHapticsIndicator();
    };
    applyOne(keyboard_);
    splitKeyboards_.removeIf([](const QPointer<TouchKeyboardWidget>& p) { return p.isNull(); });
    for (const QPointer<TouchKeyboardWidget>& kb : splitKeyboards_) {
        applyOne(kb.data());
    }
}

void ControlDeckWidget::applySmartFeatureSettings()
{
    if (session_ != nullptr) {
        session_->setSmartFollowEnabled(smartFollowEnabled_);
        session_->setPredictiveEchoEnabled(predictiveEchoEnabled_);
    }
    if (display_ != nullptr) {
        display_->setSmartFollowEnabled(smartFollowEnabled_);
        display_->setLoupeEnabled(precisionLoupeEnabled_);
    }
    if (trackpad_ != nullptr) {
        trackpad_->setLoupeActive(precisionLoupeEnabled_);
    }
    splitTrackpads_.removeIf([](const QPointer<TrackpadWidget>& p) { return p.isNull(); });
    for (const QPointer<TrackpadWidget>& pad : splitTrackpads_) {
        if (!pad.isNull()) {
            pad->setLoupeActive(precisionLoupeEnabled_);
        }
    }
}

void ControlDeckWidget::setLoupeEnabled(bool enabled)
{
    if (precisionLoupeEnabled_ == enabled) {
        return;
    }
    precisionLoupeEnabled_ = enabled;
    applySmartFeatureSettings();
    if (togglePrecisionLoupe_ != nullptr) {
        const QSignalBlocker blocker(togglePrecisionLoupe_);
        togglePrecisionLoupe_->setChecked(enabled);
    }
    saveTrackpadSettings();
}

void ControlDeckWidget::updateLinkQualityBadge(SyncGovernor::LinkQuality quality)
{
    if (linkStatusLabel_ == nullptr) {
        return;
    }
    if (quality.sampleCount <= 0 || quality.health == SyncGovernor::LinkHealth::Unknown) {
        linkStatusLabel_->hide();
        linkStatusLabel_->clear();
        return;
    }

    QString color = QStringLiteral("#7ee2a8");
    QString tier = QStringLiteral("Good");
    if (quality.health == SyncGovernor::LinkHealth::Fair) {
        color = QStringLiteral("#f5b953");
        tier = QStringLiteral("Fair");
    } else if (quality.health == SyncGovernor::LinkHealth::Poor) {
        color = QStringLiteral("#ff8a93");
        tier = QStringLiteral("Poor");
    }

    linkStatusLabel_->setText(
        QStringLiteral("%1ms ±%2 %3")
            .arg(static_cast<int>(std::round(quality.srttMs)))
            .arg(static_cast<int>(std::round(quality.jitterMs)))
            .arg(tier));
    linkStatusLabel_->setStyleSheet(QStringLiteral(
        "color: %1; background-color: #1b2230; border: 1px solid #2f3b52; border-radius: 5px;"
        "padding: 2px 6px; font-size: 11px; font-weight: 700;").arg(color));
    linkStatusLabel_->show();
}

void ControlDeckWidget::showIbeamTypePill()
{
    if (typeHintButton_ == nullptr || tabs_ == nullptr) {
        return;
    }
    // Non-intrusive 1-tap Type pill (only when not already on Keyboard tab; never auto-pops keyboard).
    if (!isSettingsOpen() && tabs_->currentIndex() == 0) {
        return;
    }
    typeHintButton_->show();
    if (typeHintHideTimer_ != nullptr) {
        typeHintHideTimer_->start(6000);
    }
}

void ControlDeckWidget::syncTrackpadSettingsControls()
{
    if (settingsSpeedSlider_ != nullptr) {
        const QSignalBlocker blocker(settingsSpeedSlider_);
        settingsSpeedSlider_->setValue(static_cast<int>(std::round(trackpadSettings_.sensitivity * 10.0)));
    }
    if (settingsSpeedValueLabel_ != nullptr) {
        settingsSpeedValueLabel_->setText(QString::number(trackpadSettings_.sensitivity, 'f', 1) + QLatin1Char('x'));
    }
    auto syncCard = [](VisualToggleCard* card, bool val) {
        if (card != nullptr) {
            const QSignalBlocker blocker(card);
            card->setChecked(val);
        }
    };
    syncCard(toggleTapLeft_, trackpadSettings_.tapToLeftClick);
    syncCard(toggleTwoFingerRight_, trackpadSettings_.twoFingerRightClick);
    syncCard(toggleTwoFingerScroll_, trackpadSettings_.twoFingerScroll);
    syncCard(toggleNaturalScroll_, trackpadSettings_.naturalScroll);
    syncCard(togglePointerAccel_, trackpadSettings_.pointerAcceleration);
    syncCard(toggleMagneticPrecision_, trackpadSettings_.magneticPrecision);
    syncCard(togglePrecisionLoupe_, precisionLoupeEnabled_);
    syncCard(toggleShowSpeedBar_, trackpadSettings_.showSpeedBar);
    syncCard(toggleShowScrollButtons_, trackpadSettings_.showScrollButtons);
}

void ControlDeckWidget::wireKeyboard(TouchKeyboardWidget* kb)
{
    kb->setKeyPreviewEnabled(kbPreviewEnabled_);
    kb->setSpacebarSlideEnabled(kbSpaceSlideEnabled_);
    kb->syncHapticsIndicator();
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
    pad->applySettings(trackpadSettings_);
    pad->setCursorClass(session_->cursorClass());
    pad->setLoupeActive(precisionLoupeEnabled_);
    connect(pad, &TrackpadWidget::relativeMove, session_, &SessionManager::sendPointerDelta);
    connect(pad, &TrackpadWidget::mouseButtonChanged, session_, &SessionManager::sendMouseButton);
    connect(pad, &TrackpadWidget::mouseClick, session_, &SessionManager::sendMouseClick);
    connect(pad, &TrackpadWidget::wheelScroll, session_, &SessionManager::sendWheel);
    connect(pad, &TrackpadWidget::loupeToggled, this, &ControlDeckWidget::setLoupeEnabled);
    connect(pad, &TrackpadWidget::sensitivityChanged, this, [this](qreal nextSens) {
        trackpadSettings_.sensitivity = std::clamp(nextSens, 0.5, 3.0);
        applyTrackpadSettingsToAll();
        syncTrackpadSettingsControls();
        saveTrackpadSettings();
    });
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
        "QPushButton[barBtn=\"true\"] { padding: 4px 8px; font-size: 13px; }"
        "QPushButton[splitBtn=\"true\"] { padding: 2px 3px; font-size: 13px; }"
        "QPushButton[btnRole=\"accent\"] { background-color: #1f4f99; border-color: #4b86db; color: #ffffff; }"
        "QPushButton[btnRole=\"danger\"] { background-color: #5c2329; border-color: #8f3b43; }"
        "QPushButton[btnRole=\"danger\"]:disabled { background-color: #2a1c20; color: #7e686d; border-color: #452930; }"
        "QPushButton[btnRole=\"exit\"] { background-color: #3a2630; border-color: #6b4252; color: #f0d7de; }"
        "QPushButton[voiceState=\"idle\"] { background-color: #1d3c6e; border: 1.5px solid #4b86db; color: #ffffff; font-size: 14px; font-weight: 700; border-radius: 8px; }"
        "QPushButton[voiceState=\"recording\"] { background-color: #a3202d; border: 1.5px solid #ff7b88; color: #ffffff; font-size: 14px; font-weight: 700; border-radius: 8px; }"
        "QPushButton[voiceState=\"transcribing\"] { background-color: #7c5216; border: 1.5px solid #f5b953; color: #ffffff; font-size: 14px; font-weight: 700; border-radius: 8px; }"
        "QProgressBar { background-color: #1d2431; border: none; border-radius: 3px; }"
        "QProgressBar::chunk { background-color: #3b82f6; border-radius: 3px; }"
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
        "QSlider::groove:horizontal { height: 8px; background: #2a3345; border-radius: 4px; }"
        "QSlider::handle:horizontal { background: #3b82f6; border: 2px solid #93c5fd; width: 26px; height: 26px; margin: -9px 0; border-radius: 13px; }"
        "QDialog QPushButton { min-height: 44px; min-width: 96px; font-size: 14px; }"));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(6, 4, 6, 6);
    root->setSpacing(4);

    root->addWidget(buildTopBar());

    deckStack_ = new QStackedWidget(this);
    deckStack_->setObjectName(QStringLiteral("deckStack"));

    tabs_ = new QTabWidget(deckStack_);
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
    tabs_->addTab(buildDevicesTab(), QStringLiteral("Devices"));

    settingsPane_ = buildSettingsPane();

    deckStack_->addWidget(tabs_);
    deckStack_->addWidget(settingsPane_);
    deckStack_->setCurrentWidget(tabs_);

    if (session_->profiles().isEmpty() || !session_->isLoggedIn()) {
        tabs_->setCurrentIndex(4);
    }

    root->addWidget(deckStack_, 1);
    buildExitConfirmOverlay();
}

void ControlDeckWidget::buildExitConfirmOverlay()
{
    exitConfirmOverlay_ = new BackdropOverlay(this, [this]() {
        HapticFeedback::instance().trigger(HapticStrength::Light);
        hideExitConfirmation();
    });
    exitConfirmOverlay_->setObjectName(QStringLiteral("exitConfirmOverlay"));
    exitConfirmOverlay_->hide();

    auto* outer = new QVBoxLayout(exitConfirmOverlay_);
    outer->setContentsMargins(24, 24, 24, 24);
    outer->addStretch(1);

    auto* row = new QHBoxLayout();
    row->addStretch(1);

    auto* card = new QFrame(exitConfirmOverlay_);
    card->setMinimumWidth(340);
    card->setMaximumWidth(460);
    card->setStyleSheet(QStringLiteral(
        "QFrame { background-color: #1b212d; border: 1.5px solid #404d66; border-radius: 14px; }"
        "QLabel { background: transparent; border: none; }"));
    auto* cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(22, 20, 22, 20);
    cardLayout->setSpacing(14);

    auto* titleLbl = new QLabel(QStringLiteral("Exit DuoGuac?"), card);
    titleLbl->setAlignment(Qt::AlignCenter);
    titleLbl->setStyleSheet(QStringLiteral("color: #ffffff; font-size: 18px; font-weight: 700;"));
    cardLayout->addWidget(titleLbl);

    exitConfirmMessageLabel_ = new QLabel(
        QStringLiteral("Are you sure you want to exit DuoGuac?"),
        card);
    exitConfirmMessageLabel_->setAlignment(Qt::AlignCenter);
    exitConfirmMessageLabel_->setWordWrap(true);
    exitConfirmMessageLabel_->setStyleSheet(QStringLiteral("color: #b7c6de; font-size: 14px;"));
    cardLayout->addWidget(exitConfirmMessageLabel_);

    auto* btnRow = new QHBoxLayout();
    btnRow->setSpacing(12);

    auto* noBtn = makeBarButton(QStringLiteral("No"), card);
    noBtn->setObjectName(QStringLiteral("exitConfirmNoButton"));
    noBtn->setMinimumHeight(52);
    noBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    noBtn->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 700;"));
    connect(noBtn, &QPushButton::clicked, this, [this]() {
        HapticFeedback::instance().trigger(HapticStrength::Light);
        hideExitConfirmation();
    });
    btnRow->addWidget(noBtn, 1);

    auto* yesBtn = makeBarButton(QStringLiteral("Yes, Exit"), card);
    yesBtn->setObjectName(QStringLiteral("exitConfirmYesButton"));
    yesBtn->setMinimumHeight(52);
    yesBtn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    yesBtn->setProperty("btnRole", QStringLiteral("danger"));
    yesBtn->setStyleSheet(QStringLiteral(
        "background-color: #8f2630; border: 1.5px solid #d95b66; color: #ffffff; font-size: 15px; font-weight: 700; border-radius: 8px;"));
    connect(yesBtn, &QPushButton::clicked, this, [this]() {
        HapticFeedback::instance().trigger(HapticStrength::Medium);
        hideExitConfirmation();
        emit quitRequested();
    });
    btnRow->addWidget(yesBtn, 1);

    cardLayout->addLayout(btnRow);
    row->addWidget(card);
    row->addStretch(1);
    outer->addLayout(row);
    outer->addStretch(1);
}

QWidget* ControlDeckWidget::buildTopBar()
{
    auto* bar = new QWidget(this);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(4);

    statusLabel_ = new QLabel(QStringLiteral("Disconnected"), bar);
    statusLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    statusLabel_->setMinimumWidth(72);
    statusLabel_->setStyleSheet(QStringLiteral("color: #9bb0cf; font-weight: 600; font-size: 13px; padding-left: 4px;"));
    layout->addWidget(statusLabel_, 1);

    linkStatusLabel_ = new QLabel(bar);
    linkStatusLabel_->setObjectName(QStringLiteral("linkStatusLabel"));
    linkStatusLabel_->hide();
    layout->addWidget(linkStatusLabel_);

    typeHintButton_ = makeTopBarButton(QStringLiteral("⌨ Type"), bar, 64);
    typeHintButton_->setObjectName(QStringLiteral("ibeamTypePillButton"));
    typeHintButton_->setProperty("btnRole", QStringLiteral("accent"));
    typeHintButton_->hide();
    typeHintHideTimer_ = new QTimer(this);
    typeHintHideTimer_->setSingleShot(true);
    connect(typeHintHideTimer_, &QTimer::timeout, this, [this]() {
        if (typeHintButton_ != nullptr) {
            typeHintButton_->hide();
        }
    });
    connect(typeHintButton_, &QPushButton::clicked, this, [this]() {
        HapticFeedback::instance().trigger(HapticStrength::Light);
        typeHintHideTimer_->stop();
        typeHintButton_->hide();
        closeSettings();
        if (tabs_ != nullptr) {
            tabs_->setCurrentIndex(0);
        }
    });
    layout->addWidget(typeHintButton_);

    fitModeButton_ = makeTopBarButton(QStringLiteral("Fit"), bar, 54);
    connect(fitModeButton_, &QPushButton::clicked, this, &ControlDeckWidget::cycleFitMode);
    layout->addWidget(fitModeButton_);

    auto* zoomOutBtn = makeTopBarButton(QStringLiteral("−"), bar, 40);
    connect(zoomOutBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->zoomBy(0.8);
        }
    });
    layout->addWidget(zoomOutBtn);

    auto* zoomInBtn = makeTopBarButton(QStringLiteral("+"), bar, 40);
    connect(zoomInBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->zoomBy(1.25);
        }
    });
    layout->addWidget(zoomInBtn);

    muteButton_ = makeTopBarButton(QStringLiteral("Mute"), bar, 56, true);
    connect(muteButton_, &QAbstractButton::toggled, session_, &SessionManager::setAudioMuted);
    layout->addWidget(muteButton_);

    auto* swapBtn = makeTopBarButton(QStringLiteral("Swap"), bar, 56);
    connect(swapBtn, &QPushButton::clicked, this, &ControlDeckWidget::swapScreensRequested);
    layout->addWidget(swapBtn);

    settingsButton_ = makeTopBarButton(QStringLiteral("⚙ Settings"), bar, 88, true);
    settingsButton_->setObjectName(QStringLiteral("settingsButton"));
    connect(settingsButton_, &QPushButton::clicked, this, [this](bool checked) {
        HapticFeedback::instance().trigger(HapticStrength::Light);
        if (checked) {
            openSettings(SettingsSection::Server);
        } else {
            closeSettings();
        }
    });
    layout->addWidget(settingsButton_);

    disconnectButton_ = makeTopBarButton(QStringLiteral("Disconnect"), bar, 86);
    disconnectButton_->setEnabled(false);
    disconnectButton_->setProperty("btnRole", QStringLiteral("danger"));
    connect(disconnectButton_, &QPushButton::clicked, session_, &SessionManager::disconnectSession);
    layout->addWidget(disconnectButton_);

    auto* exitBtn = makeTopBarButton(QStringLiteral("Exit"), bar, 50);
    exitBtn->setObjectName(QStringLiteral("exitButton"));
    exitBtn->setProperty("btnRole", QStringLiteral("exit"));
    connect(exitBtn, &QPushButton::clicked, this, [this]() {
        HapticFeedback::instance().trigger(HapticStrength::Light);
        showExitConfirmation();
    });
    layout->addWidget(exitBtn);

    return bar;
}

QWidget* ControlDeckWidget::buildVoiceDictationBar(QWidget* parent, bool compact)
{
    auto* box = new QFrame(parent);
    box->setStyleSheet(QStringLiteral(
        "QFrame { background-color: #19202d; border: 1px solid #2d3950; border-radius: 8px; }"
        "QLabel { background: transparent; border: none; }"));
    auto* vbox = new QVBoxLayout(box);
    vbox->setContentsMargins(6, 6, 6, 6);
    vbox->setSpacing(4);

    auto* previewLbl = new QLabel(
        QStringLiteral("Live draft appears here as you speak..."),
        box);
    previewLbl->setObjectName(QStringLiteral("voicePreviewLabel"));
    previewLbl->setWordWrap(true);
    previewLbl->setMinimumHeight(compact ? 36 : 42);
    previewLbl->setMaximumHeight(compact ? 58 : 68);
    previewLbl->setStyleSheet(QStringLiteral(
        "background-color: #121722; border: 1px solid #253044; border-radius: 6px;"
        "padding: 4px 7px; color: #7f93b2; font-size: 12px; font-style: italic;"));
    vbox->addWidget(previewLbl);

    auto* micBtn = new QPushButton(QStringLiteral("🎤 Dictate to Remote"), box);
    micBtn->setObjectName(QStringLiteral("voiceDictateButton"));
    micBtn->setFocusPolicy(Qt::NoFocus);
    micBtn->setMinimumHeight(compact ? 44 : 48);
    micBtn->setProperty("voiceState", QStringLiteral("idle"));
    connect(micBtn, &QPushButton::clicked, this, [this]() {
        HapticFeedback::instance().trigger(HapticStrength::Medium);
        voiceDictator_->toggleRecording();
    });
    vbox->addWidget(micBtn);

    auto* levelBar = new QProgressBar(box);
    levelBar->setRange(0, 100);
    levelBar->setValue(0);
    levelBar->setTextVisible(false);
    levelBar->setFixedHeight(5);
    vbox->addWidget(levelBar);

    auto* statusLbl = new QLabel(voiceDictator_->isReady()
            ? QStringLiteral("Offline C++ STT ready • Live draft + full-context polish")
            : voiceDictator_->statusSummary(),
        box);
    statusLbl->setObjectName(QStringLiteral("voiceStatusLabel"));
    statusLbl->setStyleSheet(QStringLiteral("color: #9bb0cf; font-size: 11px; font-weight: 600;"));
    statusLbl->setWordWrap(true);
    vbox->addWidget(statusLbl);

    voiceUiBindings_.removeIf([](const VoiceUiBinding& b) { return b.button.isNull(); });
    voiceUiBindings_.append({micBtn, levelBar, previewLbl, statusLbl});
    return box;
}

void ControlDeckWidget::updateVoiceUi(VoiceDictator::State state, const QString& statusText)
{
    QString stateProp = QStringLiteral("idle");
    QString btnText = QStringLiteral("🎤 Dictate to Remote");
    if (state == VoiceDictator::State::Recording) {
        stateProp = QStringLiteral("recording");
        btnText = QStringLiteral("⏹ Stop & Polish");
    } else if (state == VoiceDictator::State::Transcribing) {
        stateProp = QStringLiteral("transcribing");
        btnText = QStringLiteral("✨ Refining...");
    }

    const QString draft = voiceDictator_->currentDraftText();
    voiceUiBindings_.removeIf([](const VoiceUiBinding& b) { return b.button.isNull(); });
    for (const VoiceUiBinding& b : voiceUiBindings_) {
        if (!b.button.isNull()) {
            b.button->setText(btnText);
            b.button->setProperty("voiceState", stateProp);
            b.button->style()->unpolish(b.button);
            b.button->style()->polish(b.button);
            b.button->update();
        }
        if (!b.previewLabel.isNull()) {
            if (state == VoiceDictator::State::Recording && draft.isEmpty()) {
                b.previewLabel->setStyleSheet(QStringLiteral(
                    "background-color: #141c2b; border: 1px solid #35598a; border-radius: 6px;"
                    "padding: 4px 7px; color: #8ec5ff; font-size: 12px; font-style: italic;"));
                b.previewLabel->setText(QStringLiteral("● Listening... live draft updating as you speak"));
            } else if (state == VoiceDictator::State::Transcribing) {
                b.previewLabel->setStyleSheet(QStringLiteral(
                    "background-color: #211c12; border: 1px solid #9c7426; border-radius: 6px;"
                    "padding: 4px 7px; color: #f6ce7a; font-size: 12px; font-weight: 600;"));
                b.previewLabel->setText(draft.isEmpty()
                        ? QStringLiteral("✨ Processing full-context transcription...")
                        : QStringLiteral("✨ Polishing: \"%1\"").arg(draft));
            }
        }
        if (!b.statusLabel.isNull()) {
            b.statusLabel->setStyleSheet(QStringLiteral("color: #b7ccf0; font-size: 11px; font-weight: 600;"));
            b.statusLabel->setText(statusText);
        }
        if (!b.levelBar.isNull() && state != VoiceDictator::State::Recording) {
            b.levelBar->setValue(0);
        }
    }
}

void ControlDeckWidget::handleVoicePartialDraft(const QString& draftText)
{
    voiceUiBindings_.removeIf([](const VoiceUiBinding& b) { return b.button.isNull(); });
    for (const VoiceUiBinding& b : voiceUiBindings_) {
        if (!b.previewLabel.isNull()) {
            b.previewLabel->setStyleSheet(QStringLiteral(
                "background-color: #142033; border: 1px solid #3d79c7; border-radius: 6px;"
                "padding: 4px 7px; color: #9ad2ff; font-size: 12px; font-style: italic; font-weight: 600;"));
            b.previewLabel->setText(QStringLiteral("● Live: \"%1\"").arg(draftText));
        }
    }
}

void ControlDeckWidget::updateVoiceLevels(float level)
{
    const int pct = std::clamp(static_cast<int>(std::round(level * 100.0f)), 0, 100);
    voiceUiBindings_.removeIf([](const VoiceUiBinding& b) { return b.button.isNull(); });
    for (const VoiceUiBinding& b : voiceUiBindings_) {
        if (!b.levelBar.isNull()) {
            b.levelBar->setValue(pct);
        }
    }
}

void ControlDeckWidget::handleVoiceTranscript(const QString& text)
{
    const QString payload = voiceTrailingSpace_ ? (text + QLatin1Char(' ')) : text;
    if (voicePasteViaClipboard_) {
        session_->sendClipboardText(payload, true);
    } else {
        session_->typeClipboardAsKeys(payload);
    }
    HapticFeedback::instance().trigger(HapticStrength::Light);

    const double sec = static_cast<double>(voiceDictator_->lastTranscriptionMs()) / 1000.0;
    const double rtf = voiceDictator_->lastRealtimeFactor();
    const QString timing = (sec > 0.0 && rtf > 0.0)
        ? QStringLiteral(" (%1s • %2× RT)").arg(sec, 0, 'f', 1).arg(rtf, 0, 'f', 1)
        : QString();
    voiceUiBindings_.removeIf([](const VoiceUiBinding& b) { return b.button.isNull(); });
    for (const VoiceUiBinding& b : voiceUiBindings_) {
        if (!b.previewLabel.isNull()) {
            b.previewLabel->setStyleSheet(QStringLiteral(
                "background-color: #12241b; border: 1px solid #2e7a52; border-radius: 6px;"
                "padding: 4px 7px; color: #8af0b6; font-size: 12px; font-weight: 600;"));
            b.previewLabel->setText(QStringLiteral("✓ \"%1\"").arg(text));
        }
        if (!b.statusLabel.isNull()) {
            b.statusLabel->setStyleSheet(QStringLiteral("color: #7ee2a8; font-size: 11px; font-weight: 600;"));
            b.statusLabel->setText(QStringLiteral("Sent polished transcript%1").arg(timing));
        }
    }
}

void ControlDeckWidget::handleVoiceError(const QString& message)
{
    voiceUiBindings_.removeIf([](const VoiceUiBinding& b) { return b.button.isNull(); });
    for (const VoiceUiBinding& b : voiceUiBindings_) {
        if (!b.statusLabel.isNull()) {
            b.statusLabel->setStyleSheet(QStringLiteral("color: #ff9aa2; font-size: 11px; font-weight: 600;"));
            b.statusLabel->setText(message);
        }
    }
}

void ControlDeckWidget::refreshVoiceModelsUi()
{
    if (voiceEngineStatusLabel_ != nullptr) {
        voiceEngineStatusLabel_->setText(voiceDictator_->statusSummary());
        voiceEngineStatusLabel_->setStyleSheet(voiceDictator_->isReady()
                ? QStringLiteral("color: #7ee2a8; font-size: 13px; font-weight: 700;")
                : QStringLiteral("color: #f3b562; font-size: 13px; font-weight: 600;"));
    }
    if (voiceModelCombo_ == nullptr) {
        return;
    }
    const QSignalBlocker blocker(voiceModelCombo_);
    voiceModelCombo_->clear();
    voiceModelCombo_->addItem(QStringLiteral("Auto — Recommended (tiny.en-q8_0 • 4.3× RT)"), QString());
    const QStringList models = VoiceDictator::findAvailableModels();
    int selectIdx = 0;
    for (int i = 0; i < models.size(); ++i) {
        const QString& path = models.at(i);
        const QString fname = QFileInfo(path).fileName();
        QString label = fname;
        if (fname.contains(QLatin1String("tiny.en-q8"), Qt::CaseInsensitive)) {
            label = fname + QStringLiteral("  (Recommended • 4.3× RT, 96 MB)");
        } else if (fname.contains(QLatin1String("tiny.en-q5"), Qt::CaseInsensitive)) {
            label = fname + QStringLiteral("  (Ultra-Light • 4.2× RT, 85 MB)");
        } else if (fname.contains(QLatin1String("base.en-q8"), Qt::CaseInsensitive)) {
            label = fname + QStringLiteral("  (Prose Polish • 2.8× RT, 154 MB)");
        } else if (fname.contains(QLatin1String("base.en-q5"), Qt::CaseInsensitive)) {
            label = fname + QStringLiteral("  (Base Compact • 2.3× RT, 131 MB)");
        } else if (fname.contains(QLatin1String("small.en"), Qt::CaseInsensitive)) {
            label = fname + QStringLiteral("  (Max Accuracy • 0.7× RT, Slow)");
        }
        voiceModelCombo_->addItem(label, path);
        if (!voiceSelectedModel_.isEmpty() && path == voiceSelectedModel_) {
            selectIdx = i + 1;
        }
    }
    voiceModelCombo_->setCurrentIndex(selectIdx);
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
        splitTrackpads_.removeIf([](const QPointer<TrackpadWidget>& p) { return p.isNull(); });
        splitTrackpads_.append(pad);
        return pad;
    }
    case SplitPaneKind::Macros: {
        auto* padPanel = new QWidget(parent);
        auto* vbox = new QVBoxLayout(padPanel);
        vbox->setContentsMargins(2, 2, 2, 2);
        vbox->setSpacing(6);

        auto* grid = new QGridLayout();
        grid->setContentsMargins(0, 0, 0, 0);
        grid->setSpacing(4);

        auto addKey = [&](int r, int c, const QString& label, uint32_t ks) {
            auto* btn = makeBarButton(label, padPanel);
            btn->setProperty("splitBtn", true);
            btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
            btn->setMinimumHeight(38);
            connect(btn, &QPushButton::clicked, this, [this, ks]() {
                HapticFeedback::instance().trigger(HapticStrength::Light);
                session_->sendKeyEvent(true, ks);
                session_->sendKeyEvent(false, ks);
            });
            grid->addWidget(btn, r, c);
        };
        auto addCombo = [&](int r, int c, const QString& label, bool ctrl, bool alt, bool shift, bool super, uint32_t ks, char32_t ch = 0) {
            auto* btn = makeBarButton(label, padPanel);
            btn->setProperty("splitBtn", true);
            btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
            btn->setMinimumHeight(38);
            connect(btn, &QPushButton::clicked, this, [this, ctrl, alt, shift, super, ks, ch]() {
                HapticFeedback::instance().trigger(HapticStrength::Light);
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

        vbox->addLayout(grid, 1);
        vbox->addWidget(buildVoiceDictationBar(padPanel, true));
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

    auto* rightCol = new QVBoxLayout();
    rightCol->setSpacing(6);

    auto* macroBox = new QWidget(container);
    auto* macroGrid = new QGridLayout(macroBox);
    macroGrid->setContentsMargins(0, 0, 0, 0);
    macroGrid->setSpacing(5);

    auto addMacro = [&](int r, int c, const QString& label, bool ctrl, bool alt, bool shift, bool super, uint32_t ks, char32_t ch = 0) {
        auto* btn = makeBarButton(label, macroBox);
        btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        btn->setMinimumHeight(42);
        connect(btn, &QPushButton::clicked, this, [this, ctrl, alt, shift, super, ks, ch]() {
            HapticFeedback::instance().trigger(HapticStrength::Light);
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

    rightCol->addWidget(macroBox, 1);
    rightCol->addWidget(buildVoiceDictationBar(container, false));
    layout->addLayout(rightCol, 2);
    return container;
}

QWidget* ControlDeckWidget::buildDevicesTab()
{
    auto* container = new QWidget(this);
    auto* root = new QVBoxLayout(container);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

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

    auto* bannerRow = new QHBoxLayout();
    bannerRow->setSpacing(6);

    activeServerBannerLabel_ = new QLabel(QStringLiteral("No server connected"), page);
    activeServerBannerLabel_->setObjectName(QStringLiteral("activeServerBannerLabel"));
    activeServerBannerLabel_->setStyleSheet(QStringLiteral(
        "color: #a9bede; font-size: 13px; font-weight: 600; padding: 2px 4px;"));
    bannerRow->addWidget(activeServerBannerLabel_, 1);

    auto* manageServerBtn = makeBarButton(QStringLiteral("⚙ Server Settings"), page);
    manageServerBtn->setObjectName(QStringLiteral("manageServerButton"));
    manageServerBtn->setMinimumHeight(40);
    manageServerBtn->setMinimumWidth(136);
    connect(manageServerBtn, &QPushButton::clicked, this, [this]() {
        openSettings(SettingsSection::Server);
    });
    bannerRow->addWidget(manageServerBtn);
    layout->addLayout(bannerRow);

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
            openSettings(SettingsSection::Server);
            setServerNotice(QStringLiteral("Enter a server address and tap Connect."), false);
        }
    });
    actionRow->addWidget(refreshBtn);

    auto* openDeviceBtn = makeBarButton(QStringLiteral("Open Device"), page);
    openDeviceBtn->setMinimumHeight(44);
    openDeviceBtn->setMinimumWidth(118);
    openDeviceBtn->setProperty("btnRole", QStringLiteral("accent"));
    connect(openDeviceBtn, &QPushButton::clicked, this, &ControlDeckWidget::connectSelectedItem);
    actionRow->addWidget(openDeviceBtn);

    layout->addLayout(actionRow);

    devicesHintLabel_ = new QLabel(
        QStringLiteral("Open Server Settings above to connect to a Guacamole server and load your devices."),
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

QWidget* ControlDeckWidget::buildSettingsPane()
{
    auto* container = new QWidget(this);
    container->setObjectName(QStringLiteral("settingsPane"));
    auto* root = new QVBoxLayout(container);
    root->setContentsMargins(6, 4, 6, 6);
    root->setSpacing(6);

    auto* navRow = new QHBoxLayout();
    navRow->setSpacing(6);

    auto* backBtn = makeBarButton(QStringLiteral("← Back"), container);
    backBtn->setObjectName(QStringLiteral("settingsBackButton"));
    backBtn->setMinimumHeight(44);
    backBtn->setMinimumWidth(94);
    connect(backBtn, &QPushButton::clicked, this, [this]() {
        HapticFeedback::instance().trigger(HapticStrength::Light);
        closeSettings();
    });
    navRow->addWidget(backBtn);

    settingsNavButtons_.clear();
    const QList<QPair<QString, SettingsSection>> sections = {
        {QStringLiteral("Server"), SettingsSection::Server},
        {QStringLiteral("Trackpad"), SettingsSection::Trackpad},
        {QStringLiteral("Keyboard"), SettingsSection::Keyboard},
        {QStringLiteral("Voice STT"), SettingsSection::Voice},
    };
    for (const auto& entry : sections) {
        auto* btn = makeBarButton(entry.first, container, true);
        btn->setMinimumHeight(44);
        btn->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        const SettingsSection sec = entry.second;
        connect(btn, &QPushButton::clicked, this, [this, sec]() {
            HapticFeedback::instance().trigger(HapticStrength::Light);
            openSettings(sec);
        });
        navRow->addWidget(btn, 1);
        settingsNavButtons_.append(btn);
    }
    root->addLayout(navRow);

    settingsStack_ = new QStackedWidget(container);
    settingsStack_->setObjectName(QStringLiteral("settingsStack"));
    settingsStack_->addWidget(buildServerSettingsPage(settingsStack_));
    settingsStack_->addWidget(buildTrackpadSettingsPage(settingsStack_));
    settingsStack_->addWidget(buildKeyboardSettingsPage(settingsStack_));
    settingsStack_->addWidget(buildVoiceSettingsPage(settingsStack_));
    root->addWidget(settingsStack_, 1);

    return container;
}

QWidget* ControlDeckWidget::buildServerSettingsPage(QWidget* parent)
{
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    enableTouchScroll(scroll);

    auto* page = new QWidget(scroll);
    auto* vbox = new QVBoxLayout(page);
    vbox->setContentsMargins(6, 4, 6, 10);
    vbox->setSpacing(10);

    vbox->addWidget(makeSectionHeader(QStringLiteral("GUACAMOLE SERVER CONNECTION"), page));

    auto* connectCard = makeSettingsCard(page);
    auto* cardLayout = new QVBoxLayout(connectCard);
    cardLayout->setContentsMargins(12, 12, 12, 12);
    cardLayout->setSpacing(8);

    auto* descLbl = new QLabel(
        QStringLiteral("Enter a host:port (HTTP or HTTPS is detected automatically) or pick a saved server."),
        connectCard);
    descLbl->setWordWrap(true);
    descLbl->setStyleSheet(QStringLiteral("color: #9bb0cf; font-size: 13px;"));
    cardLayout->addWidget(descLbl);

    auto* row1 = new QHBoxLayout();
    row1->setSpacing(6);

    savedServersCombo_ = new QComboBox(connectCard);
    savedServersCombo_->setObjectName(QStringLiteral("savedServersCombo"));
    savedServersCombo_->setFocusPolicy(Qt::NoFocus);
    savedServersCombo_->setMinimumHeight(46);
    savedServersCombo_->setMinimumWidth(140);
    savedServersCombo_->setMaximumWidth(210);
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
    row1->addWidget(savedServersCombo_);

    serverAddressEdit_ = new QLineEdit(connectCard);
    serverAddressEdit_->setObjectName(QStringLiteral("serverAddressEdit"));
    serverAddressEdit_->setMinimumHeight(46);
    serverAddressEdit_->setPlaceholderText(QStringLiteral("Server host:port (e.g. 100.64.1.2:8080)"));
    connect(serverAddressEdit_, &QLineEdit::returnPressed, this, &ControlDeckWidget::connectFromAddressBar);
    row1->addWidget(serverAddressEdit_, 1);
    cardLayout->addLayout(row1);

    auto* row2 = new QHBoxLayout();
    row2->setSpacing(8);

    serverConnectBtn_ = makeBarButton(QStringLiteral("Connect"), connectCard);
    serverConnectBtn_->setObjectName(QStringLiteral("serverConnectButton"));
    serverConnectBtn_->setMinimumHeight(46);
    serverConnectBtn_->setMinimumWidth(120);
    serverConnectBtn_->setProperty("btnRole", QStringLiteral("accent"));
    connect(serverConnectBtn_, &QPushButton::clicked, this, &ControlDeckWidget::connectFromAddressBar);
    row2->addWidget(serverConnectBtn_);

    auto* reloginBtn = makeBarButton(QStringLiteral("Sign In / Switch User"), connectCard);
    reloginBtn->setMinimumHeight(46);
    connect(reloginBtn, &QPushButton::clicked, this, &ControlDeckWidget::reloginActiveServer);
    row2->addWidget(reloginBtn);

    row2->addStretch(1);
    cardLayout->addLayout(row2);

    settingsServerNoticeLabel_ = new QLabel(connectCard);
    settingsServerNoticeLabel_->setWordWrap(true);
    settingsServerNoticeLabel_->hide();
    cardLayout->addWidget(settingsServerNoticeLabel_);

    vbox->addWidget(connectCard);

    vbox->addWidget(makeSectionHeader(QStringLiteral("SAVED SERVER MANAGEMENT"), page));

    auto* dangerCard = makeSettingsCard(page);
    auto* dangerLayout = new QHBoxLayout(dangerCard);
    dangerLayout->setContentsMargins(12, 12, 12, 12);
    dangerLayout->setSpacing(10);

    auto* forgetDesc = new QLabel(
        QStringLiteral("Forget the selected server and clear its stored credentials from this Duo."),
        dangerCard);
    forgetDesc->setWordWrap(true);
    forgetDesc->setStyleSheet(QStringLiteral("color: #c7b0b4; font-size: 13px;"));
    dangerLayout->addWidget(forgetDesc, 1);

    forgetServerBtn_ = makeBarButton(QStringLiteral("Forget Server"), dangerCard);
    forgetServerBtn_->setObjectName(QStringLiteral("forgetServerButton"));
    forgetServerBtn_->setMinimumHeight(46);
    forgetServerBtn_->setMinimumWidth(130);
    forgetServerBtn_->setProperty("btnRole", QStringLiteral("danger"));
    connect(forgetServerBtn_, &QPushButton::clicked, this, &ControlDeckWidget::forgetSelectedServer);
    dangerLayout->addWidget(forgetServerBtn_);

    vbox->addWidget(dangerCard);
    vbox->addStretch(1);

    scroll->setWidget(page);
    return scroll;
}

QWidget* ControlDeckWidget::buildTrackpadSettingsPage(QWidget* parent)
{
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    enableTouchScroll(scroll);

    auto* page = new QWidget(scroll);
    auto* vbox = new QVBoxLayout(page);
    vbox->setContentsMargins(6, 4, 6, 10);
    vbox->setSpacing(8);

    vbox->addWidget(makeSectionHeader(QStringLiteral("GESTURES"), page));

    toggleTapLeft_ = new VisualToggleCard(
        VisualToggleCard::IconKind::TapOneFinger,
        QStringLiteral("1-Finger Tap to Left-Click"),
        QStringLiteral("Tap once anywhere on the trackpad surface to click."),
        trackpadSettings_.tapToLeftClick,
        page);
    toggleTapLeft_->setObjectName(QStringLiteral("toggleTapLeft"));
    connect(toggleTapLeft_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.tapToLeftClick = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(toggleTapLeft_);

    toggleTwoFingerRight_ = new VisualToggleCard(
        VisualToggleCard::IconKind::TapTwoFingers,
        QStringLiteral("2-Finger Tap to Right-Click"),
        QStringLiteral("Tap with two fingers simultaneously to open context menus."),
        trackpadSettings_.twoFingerRightClick,
        page);
    toggleTwoFingerRight_->setObjectName(QStringLiteral("toggleTwoFingerRight"));
    connect(toggleTwoFingerRight_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.twoFingerRightClick = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(toggleTwoFingerRight_);

    toggleTwoFingerScroll_ = new VisualToggleCard(
        VisualToggleCard::IconKind::TwoFingerScroll,
        QStringLiteral("2-Finger Drag to Scroll"),
        QStringLiteral("Slide two fingers vertically to scroll pages and terminals."),
        trackpadSettings_.twoFingerScroll,
        page);
    toggleTwoFingerScroll_->setObjectName(QStringLiteral("toggleTwoFingerScroll"));
    connect(toggleTwoFingerScroll_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.twoFingerScroll = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(toggleTwoFingerScroll_);

    toggleNaturalScroll_ = new VisualToggleCard(
        VisualToggleCard::IconKind::NaturalScroll,
        QStringLiteral("Natural Scroll Direction"),
        QStringLiteral("Content follows your fingers like a phone touchscreen."),
        trackpadSettings_.naturalScroll,
        page);
    toggleNaturalScroll_->setObjectName(QStringLiteral("toggleNaturalScroll"));
    connect(toggleNaturalScroll_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.naturalScroll = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(toggleNaturalScroll_);

    vbox->addWidget(makeSectionHeader(QStringLiteral("POINTER SPEED & ACCELERATION"), page));

    togglePointerAccel_ = new VisualToggleCard(
        VisualToggleCard::IconKind::PointerAccel,
        QStringLiteral("Pointer Acceleration"),
        QStringLiteral("Boost cursor travel on quick swipes while keeping slow drags precise."),
        trackpadSettings_.pointerAcceleration,
        page);
    togglePointerAccel_->setObjectName(QStringLiteral("togglePointerAccel"));
    connect(togglePointerAccel_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.pointerAcceleration = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(togglePointerAccel_);

    toggleMagneticPrecision_ = new VisualToggleCard(
        VisualToggleCard::IconKind::MagneticPrecision,
        QStringLiteral("Magnetic Micro-Precision"),
        QStringLiteral("Automatically halves sub-4px pointer speed over resize handles and links."),
        trackpadSettings_.magneticPrecision,
        page);
    toggleMagneticPrecision_->setObjectName(QStringLiteral("toggleMagneticPrecision"));
    connect(toggleMagneticPrecision_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.magneticPrecision = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(toggleMagneticPrecision_);

    togglePrecisionLoupe_ = new VisualToggleCard(
        VisualToggleCard::IconKind::PrecisionLoupe,
        QStringLiteral("3x Precision Optical Loupe"),
        QStringLiteral("Show an edge-clamped 3x magnifier around the cursor (zero extra bandwidth)."),
        precisionLoupeEnabled_,
        page);
    togglePrecisionLoupe_->setObjectName(QStringLiteral("togglePrecisionLoupe"));
    connect(togglePrecisionLoupe_, &VisualToggleCard::toggled, this, [this](bool on) {
        setLoupeEnabled(on);
    });
    vbox->addWidget(togglePrecisionLoupe_);

    // Dedicated Pointer Speed slider card
    auto* speedCard = makeSettingsCard(page);
    auto* speedLayout = new QVBoxLayout(speedCard);
    speedLayout->setContentsMargins(14, 10, 14, 12);
    speedLayout->setSpacing(6);

    auto* speedTopRow = new QHBoxLayout();
    auto* speedTitle = new QLabel(QStringLiteral("Pointer Speed"), speedCard);
    speedTitle->setStyleSheet(QStringLiteral("color: #f1f3f4; font-size: 15px; font-weight: 700;"));
    speedTopRow->addWidget(speedTitle);
    speedTopRow->addStretch(1);

    settingsSpeedValueLabel_ = new QLabel(
        QString::number(trackpadSettings_.sensitivity, 'f', 1) + QLatin1Char('x'),
        speedCard);
    settingsSpeedValueLabel_->setStyleSheet(QStringLiteral(
        "color: #6cb0ff; font-size: 15px; font-weight: 700;"));
    speedTopRow->addWidget(settingsSpeedValueLabel_);
    speedLayout->addLayout(speedTopRow);

    settingsSpeedSlider_ = new QSlider(Qt::Horizontal, speedCard);
    settingsSpeedSlider_->setObjectName(QStringLiteral("settingsSpeedSlider"));
    settingsSpeedSlider_->setFocusPolicy(Qt::NoFocus);
    settingsSpeedSlider_->setMinimumHeight(40);
    settingsSpeedSlider_->setRange(5, 30);
    settingsSpeedSlider_->setValue(static_cast<int>(std::round(trackpadSettings_.sensitivity * 10.0)));
    connect(settingsSpeedSlider_, &QSlider::valueChanged, this, [this](int val) {
        trackpadSettings_.sensitivity = std::clamp(static_cast<qreal>(val) / 10.0, 0.5, 3.0);
        if (settingsSpeedValueLabel_ != nullptr) {
            settingsSpeedValueLabel_->setText(QString::number(trackpadSettings_.sensitivity, 'f', 1) + QLatin1Char('x'));
        }
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    speedLayout->addWidget(settingsSpeedSlider_);
    vbox->addWidget(speedCard);

    vbox->addWidget(makeSectionHeader(QStringLiteral("ON-SCREEN TRACKPAD LAYOUT"), page));

    toggleShowSpeedBar_ = new VisualToggleCard(
        VisualToggleCard::IconKind::SpeedBar,
        QStringLiteral("Show Speed Bar on Trackpad"),
        QStringLiteral("Pin the pointer speed slider directly beneath the Trackpad surface."),
        trackpadSettings_.showSpeedBar,
        page);
    toggleShowSpeedBar_->setObjectName(QStringLiteral("toggleShowSpeedBar"));
    connect(toggleShowSpeedBar_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.showSpeedBar = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(toggleShowSpeedBar_);

    toggleShowScrollButtons_ = new VisualToggleCard(
        VisualToggleCard::IconKind::ScrollButtons,
        QStringLiteral("Show Scroll Buttons on Trackpad"),
        QStringLiteral("Display dedicated Scr ↑ / Scr ↓ buttons alongside 2-finger scroll."),
        trackpadSettings_.showScrollButtons,
        page);
    toggleShowScrollButtons_->setObjectName(QStringLiteral("toggleShowScrollButtons"));
    connect(toggleShowScrollButtons_, &VisualToggleCard::toggled, this, [this](bool on) {
        trackpadSettings_.showScrollButtons = on;
        applyTrackpadSettingsToAll();
        saveTrackpadSettings();
    });
    vbox->addWidget(toggleShowScrollButtons_);

    vbox->addStretch(1);
    scroll->setWidget(page);
    return scroll;
}

QWidget* ControlDeckWidget::buildKeyboardSettingsPage(QWidget* parent)
{
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    enableTouchScroll(scroll);

    auto* page = new QWidget(scroll);
    auto* vbox = new QVBoxLayout(page);
    vbox->setContentsMargins(6, 4, 6, 10);
    vbox->setSpacing(8);

    vbox->addWidget(makeSectionHeader(QStringLiteral("TOUCH KEYBOARD FEEDBACK & GESTURES"), page));

    toggleKbHaptics_ = new VisualToggleCard(
        VisualToggleCard::IconKind::Haptics,
        QStringLiteral("Hardware LRA Haptics"),
        QStringLiteral("Crisp vibration tick on key taps, long-presses, and trackpad clicks."),
        kbHapticsEnabled_,
        page);
    toggleKbHaptics_->setObjectName(QStringLiteral("toggleKbHaptics"));
    connect(toggleKbHaptics_, &VisualToggleCard::toggled, this, [this](bool on) {
        kbHapticsEnabled_ = on;
        applyKeyboardSettingsToAll();
        saveKeyboardSettings();
        if (on) {
            HapticFeedback::instance().trigger(HapticStrength::Medium);
        }
    });
    vbox->addWidget(toggleKbHaptics_);

    toggleKbPreview_ = new VisualToggleCard(
        VisualToggleCard::IconKind::KeyPreview,
        QStringLiteral("Floating Key Preview Bubble"),
        QStringLiteral("Show an enlarged character popup above your thumb while typing."),
        kbPreviewEnabled_,
        page);
    toggleKbPreview_->setObjectName(QStringLiteral("toggleKbPreview"));
    connect(toggleKbPreview_, &VisualToggleCard::toggled, this, [this](bool on) {
        kbPreviewEnabled_ = on;
        applyKeyboardSettingsToAll();
        saveKeyboardSettings();
    });
    vbox->addWidget(toggleKbPreview_);

    toggleKbSpaceSlide_ = new VisualToggleCard(
        VisualToggleCard::IconKind::SpaceSlide,
        QStringLiteral("Spacebar Cursor Slide"),
        QStringLiteral("Slide your finger left or right across Space to move the text cursor."),
        kbSpaceSlideEnabled_,
        page);
    toggleKbSpaceSlide_->setObjectName(QStringLiteral("toggleKbSpaceSlide"));
    connect(toggleKbSpaceSlide_, &VisualToggleCard::toggled, this, [this](bool on) {
        kbSpaceSlideEnabled_ = on;
        applyKeyboardSettingsToAll();
        saveKeyboardSettings();
    });
    vbox->addWidget(toggleKbSpaceSlide_);

    vbox->addWidget(makeSectionHeader(QStringLiteral("SMART TYPING & HIGH-LATENCY ASSIST"), page));

    toggleSmartFollow_ = new VisualToggleCard(
        VisualToggleCard::IconKind::SmartFollow,
        QStringLiteral("Damage-Guided Smart Follow"),
        QStringLiteral("Follow localized typing updates while zoomed in; cancels instantly on pan."),
        smartFollowEnabled_,
        page);
    toggleSmartFollow_->setObjectName(QStringLiteral("toggleSmartFollow"));
    connect(toggleSmartFollow_, &VisualToggleCard::toggled, this, [this](bool on) {
        smartFollowEnabled_ = on;
        applySmartFeatureSettings();
        saveKeyboardSettings();
    });
    vbox->addWidget(toggleSmartFollow_);

    togglePredictiveEcho_ = new VisualToggleCard(
        VisualToggleCard::IconKind::PredictiveEcho,
        QStringLiteral("High-RTT Speculative Local Echo"),
        QStringLiteral("Preview typed characters when RTT > 60 ms; hard-suppressed on passwords & shortcuts."),
        predictiveEchoEnabled_,
        page);
    togglePredictiveEcho_->setObjectName(QStringLiteral("togglePredictiveEcho"));
    connect(togglePredictiveEcho_, &VisualToggleCard::toggled, this, [this](bool on) {
        predictiveEchoEnabled_ = on;
        applySmartFeatureSettings();
        saveKeyboardSettings();
    });
    vbox->addWidget(togglePredictiveEcho_);

    vbox->addStretch(1);
    scroll->setWidget(page);
    return scroll;
}

QWidget* ControlDeckWidget::buildVoiceSettingsPage(QWidget* parent)
{
    auto* scroll = new QScrollArea(parent);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    enableTouchScroll(scroll);

    auto* page = new QWidget(scroll);
    auto* vbox = new QVBoxLayout(page);
    vbox->setContentsMargins(6, 4, 6, 10);
    vbox->setSpacing(8);

    vbox->addWidget(makeSectionHeader(QStringLiteral("LOCAL C++ SPEECH-TO-TEXT ENGINE (WHISPER.CPP)"), page));

    auto* engineCard = makeSettingsCard(page);
    auto* engineLayout = new QVBoxLayout(engineCard);
    engineLayout->setContentsMargins(12, 12, 12, 12);
    engineLayout->setSpacing(8);

    voiceEngineStatusLabel_ = new QLabel(voiceDictator_->statusSummary(), engineCard);
    voiceEngineStatusLabel_->setWordWrap(true);
    engineLayout->addWidget(voiceEngineStatusLabel_);

    auto* modelRow = new QHBoxLayout();
    modelRow->setSpacing(6);

    voiceModelCombo_ = new QComboBox(engineCard);
    voiceModelCombo_->setFocusPolicy(Qt::NoFocus);
    voiceModelCombo_->setMinimumHeight(44);
    connect(voiceModelCombo_, &QComboBox::activated, this, [this](int idx) {
        voiceSelectedModel_ = voiceModelCombo_->itemData(idx).toString();
        voiceDictator_->setModelPathOverride(voiceSelectedModel_);
        saveVoiceSettings();
        refreshVoiceModelsUi();
    });
    modelRow->addWidget(voiceModelCombo_, 1);

    auto* refreshModelsBtn = makeBarButton(QStringLiteral("Scan"), engineCard);
    refreshModelsBtn->setMinimumHeight(44);
    refreshModelsBtn->setMinimumWidth(84);
    connect(refreshModelsBtn, &QPushButton::clicked, this, &ControlDeckWidget::refreshVoiceModelsUi);
    modelRow->addWidget(refreshModelsBtn);
    engineLayout->addLayout(modelRow);

    auto* limitRow = new QHBoxLayout();
    limitRow->setSpacing(8);
    auto* limitLbl = new QLabel(QStringLiteral("Max clip limit (pacing cap):"), engineCard);
    limitLbl->setStyleSheet(QStringLiteral("color: #c7d4e8; font-size: 13px; font-weight: 600;"));
    limitRow->addWidget(limitLbl);

    voiceMaxLenCombo_ = new QComboBox(engineCard);
    voiceMaxLenCombo_->setObjectName(QStringLiteral("voiceMaxLenCombo"));
    voiceMaxLenCombo_->setFocusPolicy(Qt::NoFocus);
    voiceMaxLenCombo_->setMinimumHeight(42);
    const int presets[] = {10, 15, 20, 30};
    int selectedLimitIdx = 1; // 15s default
    for (int i = 0; i < 4; ++i) {
        const int s = presets[i];
        voiceMaxLenCombo_->addItem(
            s == 15 ? QStringLiteral("%1 seconds (Recommended)").arg(s) : QStringLiteral("%1 seconds").arg(s),
            s);
        if (s == voiceMaxRecordSeconds_) {
            selectedLimitIdx = i;
        }
    }
    voiceMaxLenCombo_->setCurrentIndex(selectedLimitIdx);
    connect(voiceMaxLenCombo_, &QComboBox::activated, this, [this](int idx) {
        voiceMaxRecordSeconds_ = voiceMaxLenCombo_->itemData(idx).toInt();
        voiceDictator_->setMaxRecordingSeconds(voiceMaxRecordSeconds_);
        saveVoiceSettings();
        refreshVoiceModelsUi();
    });
    limitRow->addWidget(voiceMaxLenCombo_, 1);
    engineLayout->addLayout(limitRow);

    auto* tipLbl = new QLabel(
        QStringLiteral("Runs at reduced CPU priority (nice +10, max 4 threads) with dynamic audio-ctx so transcription stays 2×–5.9× faster than real-time without stuttering remote video."),
        engineCard);
    tipLbl->setWordWrap(true);
    tipLbl->setStyleSheet(QStringLiteral("color: #90a4c2; font-size: 12px;"));
    engineLayout->addWidget(tipLbl);

    vbox->addWidget(engineCard);

    vbox->addWidget(makeSectionHeader(QStringLiteral("LIVE DRAFT & FULL-CONTEXT CLEANUP"), page));

    toggleVoiceLiveDraft_ = new VisualToggleCard(
        VisualToggleCard::IconKind::VoiceLiveDraft,
        QStringLiteral("Live Draft Preview while Speaking"),
        QStringLiteral("Shows a fast live guesstimate on-screen as you talk (2 threads, nice +12)."),
        voiceLiveDraftEnabled_,
        page);
    toggleVoiceLiveDraft_->setObjectName(QStringLiteral("toggleVoiceLiveDraft"));
    connect(toggleVoiceLiveDraft_, &VisualToggleCard::toggled, this, [this](bool on) {
        voiceLiveDraftEnabled_ = on;
        voiceDictator_->setLiveDraftEnabled(on);
        saveVoiceSettings();
        refreshVoiceModelsUi();
    });
    vbox->addWidget(toggleVoiceLiveDraft_);

    toggleVoiceTwoPass_ = new VisualToggleCard(
        VisualToggleCard::IconKind::VoiceTwoPass,
        QStringLiteral("Upgrade Final Pass to Base Model (Prose Polish)"),
        QStringLiteral("OFF = Fast full-context cleanup with tiny-q8 (4.3× RT). ON = Final cleanup with base-q8 (2.8× RT)."),
        voiceTwoPassPolishEnabled_,
        page);
    toggleVoiceTwoPass_->setObjectName(QStringLiteral("toggleVoiceTwoPass"));
    connect(toggleVoiceTwoPass_, &VisualToggleCard::toggled, this, [this](bool on) {
        voiceTwoPassPolishEnabled_ = on;
        voiceDictator_->setTwoPassPolishEnabled(on);
        saveVoiceSettings();
        refreshVoiceModelsUi();
    });
    vbox->addWidget(toggleVoiceTwoPass_);

    vbox->addWidget(makeSectionHeader(QStringLiteral("REMOTE DELIVERY"), page));

    toggleVoicePaste_ = new VisualToggleCard(
        VisualToggleCard::IconKind::VoiceTypeKeys,
        QStringLiteral("Paste via Remote Clipboard"),
        QStringLiteral("OFF = Type as keystrokes (best for terminals/RDP). ON = Send & Ctrl+V."),
        voicePasteViaClipboard_,
        page);
    toggleVoicePaste_->setObjectName(QStringLiteral("toggleVoicePaste"));
    connect(toggleVoicePaste_, &VisualToggleCard::toggled, this, [this](bool on) {
        voicePasteViaClipboard_ = on;
        saveVoiceSettings();
    });
    vbox->addWidget(toggleVoicePaste_);

    toggleVoiceTrailingSpace_ = new VisualToggleCard(
        VisualToggleCard::IconKind::VoiceTrailingSpace,
        QStringLiteral("Append Trailing Space"),
        QStringLiteral("Add a space after each dictated phrase so multiple phrases flow cleanly."),
        voiceTrailingSpace_,
        page);
    toggleVoiceTrailingSpace_->setObjectName(QStringLiteral("toggleVoiceTrailingSpace"));
    connect(toggleVoiceTrailingSpace_, &VisualToggleCard::toggled, this, [this](bool on) {
        voiceTrailingSpace_ = on;
        saveVoiceSettings();
    });
    vbox->addWidget(toggleVoiceTrailingSpace_);

    vbox->addStretch(1);
    scroll->setWidget(page);
    return scroll;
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
    auto apply = [&](QLabel* lbl) {
        if (lbl == nullptr) {
            return;
        }
        if (text.trimmed().isEmpty()) {
            lbl->clear();
            lbl->hide();
            return;
        }
        if (isError) {
            lbl->setStyleSheet(QStringLiteral(
                "background-color: #3a1f24; color: #ffd4d8; border: 1px solid #8f3b43;"
                "border-radius: 6px; padding: 6px 10px; font-size: 13px; font-weight: 600;"));
        } else {
            lbl->setStyleSheet(QStringLiteral(
                "background-color: #1c2638; color: #b9d2f7; border: 1px solid #354b70;"
                "border-radius: 6px; padding: 6px 10px; font-size: 13px; font-weight: 600;"));
        }
        lbl->setText(text);
        lbl->show();
    };
    apply(serverNoticeLabel_);
    apply(settingsServerNoticeLabel_);
}

void ControlDeckWidget::updateActiveServerBanner()
{
    if (activeServerBannerLabel_ == nullptr) {
        return;
    }
    const QString activeId = session_->activeProfileId();
    QString serverLabel;
    for (const ServerProfile& p : session_->profiles()) {
        if (p.id == activeId) {
            serverLabel = p.name.isEmpty() ? p.baseUrl : p.name;
            break;
        }
    }
    if (serverLabel.isEmpty()) {
        activeServerBannerLabel_->setText(QStringLiteral("No server selected"));
        return;
    }
    if (session_->isLoggedIn()) {
        const QString user = session_->currentSession().username;
        activeServerBannerLabel_->setText(user.isEmpty()
                ? QStringLiteral("Server: %1").arg(serverLabel)
                : QStringLiteral("Server: %1  •  %2").arg(serverLabel, user));
    } else {
        activeServerBannerLabel_->setText(QStringLiteral("Server: %1 (not signed in)").arg(serverLabel));
    }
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
    updateActiveServerBanner();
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
    closeSettings();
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
    closeSettings();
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
    closeSettings();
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
