#pragma once

#include "core/GuacModels.h"
#include "ui/SessionManager.h"
#include "ui/TouchKeyboardWidget.h"
#include "ui/TrackpadWidget.h"
#include "ui/VoiceDictator.h"

#include <QElapsedTimer>
#include <QMap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QSize>
#include <QVector>
#include <QWidget>

#include <functional>
#include <optional>
#include <utility>

class QCheckBox;
class QComboBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSlider;
class QSplitter;
class QStackedWidget;
class QTabWidget;
class QTreeWidget;
class QTreeWidgetItem;

namespace duoguac {

class RemoteDisplayWidget;
class VisualToggleCard;

/**
 * Persistent bottom-screen cockpit for DuoLinux / KDE Plasma.
 *
 * Hosts top quick-view controls, persistent touchscreen QWERTY keyboard,
 * decluttered relative trackpad, customizable split mode (with Macros + local
 * C++ voice dictation), clipboard editor, clean Devices tab, and a dedicated
 * Settings pane with visual gesture/feature toggles.
 */
class ControlDeckWidget : public QWidget {
    Q_OBJECT

public:
    enum class SplitPaneKind {
        Keyboard,
        Trackpad,
        Macros,
        Clipboard,
    };

    enum class SettingsSection {
        Server = 0,
        Trackpad = 1,
        Keyboard = 2,
        Voice = 3,
    };

    using ScreenInfoProvider = std::function<std::pair<QSize, int>()>;
    using LocalKeySink = std::function<bool(const QVector<KeyEvent>&)>;

    ControlDeckWidget(
        SessionManager* session,
        RemoteDisplayWidget* display,
        QWidget* parent = nullptr);
    ~ControlDeckWidget() override;

    void setScreenInfoProvider(ScreenInfoProvider provider);
    void setLocalKeySink(LocalKeySink sink);
    void setExternalRequiredPromptHandled(bool handled);
    void selectTabByName(const QString& tabName);
    void openSettings(SettingsSection section = SettingsSection::Server);
    void closeSettings();
    [[nodiscard]] bool isSettingsOpen() const noexcept;
    void showExitConfirmation();
    void hideExitConfirmation();
    [[nodiscard]] bool isExitConfirmationOpen() const noexcept;
    void setSplitPanes(SplitPaneKind left, SplitPaneKind right);

    [[nodiscard]] TrackpadSettings trackpadSettings() const noexcept { return trackpadSettings_; }
    void setTrackpadSettings(const TrackpadSettings& settings);
    [[nodiscard]] VoiceDictator* voiceDictator() const noexcept { return voiceDictator_; }

    [[nodiscard]] SplitPaneKind leftSplitPane() const noexcept { return splitLeftKind_; }
    [[nodiscard]] SplitPaneKind rightSplitPane() const noexcept { return splitRightKind_; }
    [[nodiscard]] static std::optional<SplitPaneKind> parseSplitPaneKind(const QString& name);

signals:
    void swapScreensRequested();
    void quitRequested();

protected:
    void resizeEvent(QResizeEvent* event) override;

private:
    struct VoiceUiBinding {
        QPointer<QPushButton> button;
        QPointer<QProgressBar> levelBar;
        QPointer<QLabel> previewLabel;
        QPointer<QLabel> statusLabel;
    };

    void buildUi();
    QWidget* buildTopBar();
    QWidget* buildSplitTab();
    QWidget* buildClipboardTab();
    QWidget* buildDevicesTab();
    QWidget* buildDevicesPage(QWidget* parent);
    QWidget* buildLoginPage(QWidget* parent);
    QWidget* buildExtraAuthPage(QWidget* parent);
    QWidget* buildTlsPage(QWidget* parent);

    QWidget* buildSettingsPane();
    QWidget* buildServerSettingsPage(QWidget* parent);
    QWidget* buildTrackpadSettingsPage(QWidget* parent);
    QWidget* buildKeyboardSettingsPage(QWidget* parent);
    QWidget* buildVoiceSettingsPage(QWidget* parent);
    QWidget* buildVoiceDictationBar(QWidget* parent, bool compact);
    void buildExitConfirmOverlay();

    QWidget* createSplitModule(SplitPaneKind kind, QWidget* parent);
    void rebuildSplitSide(bool isLeft, SplitPaneKind kind);
    void applyDefaultSplitSizes();
    void swapSplitSides();
    void cycleFitMode();

    void loadPreferences();
    void saveSplitPreferences() const;
    void saveTrackpadSettings() const;
    void saveKeyboardSettings() const;
    void saveVoiceSettings() const;
    void applyTrackpadSettingsToAll();
    void applyKeyboardSettingsToAll();
    void applySmartFeatureSettings();
    void syncTrackpadSettingsControls();
    void setLoupeEnabled(bool enabled);
    void updateLinkQualityBadge(SyncGovernor::LinkQuality quality);
    void showIbeamTypePill();

    void wireKeyboard(TouchKeyboardWidget* kb);
    void wireTrackpad(TrackpadWidget* pad);
    void bindClipboardControls(
        QPlainTextEdit* edit,
        QPushButton* pullBtn,
        QPushButton* sendBtn,
        QPushButton* sendPasteBtn,
        QPushButton* typeBtn);

    void updateVoiceUi(VoiceDictator::State state, const QString& statusText);
    void updateVoiceLevels(float level);
    void handleVoicePartialDraft(const QString& draftText);
    void handleVoiceTranscript(const QString& text);
    void handleVoiceError(const QString& message);
    void refreshVoiceModelsUi();

    void refreshServerList();
    void updateActiveServerBanner();
    void connectFromAddressBar();
    void forgetSelectedServer();
    void reloginActiveServer();
    void setServerNotice(const QString& text, bool isError = false);

    void populateConnectionTree(const QVector<ConnectionGroupNode>& trees);
    void filterConnectionTree(const QString& query);
    void connectConnectionItem(QTreeWidgetItem* item);
    void connectSelectedItem();

    void showInlineLogin(
        const ServerProfile& profile,
        const QString& resolvedBaseUrl,
        const QString& message);
    void submitInlineLogin();
    void showInlineAdditionalCredentials(
        const QString& baseUrl,
        const QVector<AuthField>& fields,
        const QString& message);
    void submitInlineAdditionalCredentials();
    void showInlineTrustCertificate(
        const QString& hostKey,
        const QString& fingerprint,
        const QSslCertificate& certificate,
        bool isMismatch);
    void promptRequiredParameters(const QStringList& names);

    SessionManager* session_ = nullptr;
    RemoteDisplayWidget* display_ = nullptr;
    VoiceDictator* voiceDictator_ = nullptr;
    ScreenInfoProvider screenInfoProvider_;
    LocalKeySink localKeySink_;
    bool externalRequiredPromptHandled_ = false;

    TrackpadSettings trackpadSettings_;
    bool kbHapticsEnabled_ = true;
    bool kbPreviewEnabled_ = true;
    bool kbSpaceSlideEnabled_ = true;
    bool smartFollowEnabled_ = true;
    bool predictiveEchoEnabled_ = true;
    bool precisionLoupeEnabled_ = false;
    bool voicePasteViaClipboard_ = false;
    bool voiceTrailingSpace_ = true;
    bool voiceLiveDraftEnabled_ = true;
    bool voiceTwoPassPolishEnabled_ = false;
    int voiceMaxRecordSeconds_ = VoiceDictator::kDefaultMaxRecordSeconds;
    QString voiceSelectedModel_;

    QLabel* statusLabel_ = nullptr;
    QLabel* linkStatusLabel_ = nullptr;
    QPushButton* typeHintButton_ = nullptr;
    QTimer* typeHintHideTimer_ = nullptr;
    QPushButton* fitModeButton_ = nullptr;
    int fitModeIndex_ = 0;
    QPushButton* muteButton_ = nullptr;
    QPushButton* settingsButton_ = nullptr;
    QPushButton* disconnectButton_ = nullptr;

    QStackedWidget* deckStack_ = nullptr;
    QTabWidget* tabs_ = nullptr;
    QWidget* settingsPane_ = nullptr;
    QStackedWidget* settingsStack_ = nullptr;
    QVector<QPushButton*> settingsNavButtons_;
    QWidget* exitConfirmOverlay_ = nullptr;
    QLabel* exitConfirmMessageLabel_ = nullptr;

    TouchKeyboardWidget* keyboard_ = nullptr;
    TrackpadWidget* trackpad_ = nullptr;
    QPlainTextEdit* clipboardEdit_ = nullptr;

    QComboBox* splitLeftCombo_ = nullptr;
    QComboBox* splitRightCombo_ = nullptr;
    QSplitter* splitSplitter_ = nullptr;
    QWidget* splitLeftHost_ = nullptr;
    QWidget* splitRightHost_ = nullptr;
    SplitPaneKind splitLeftKind_ = SplitPaneKind::Keyboard;
    SplitPaneKind splitRightKind_ = SplitPaneKind::Trackpad;
    QVector<QPointer<TouchKeyboardWidget>> splitKeyboards_;
    QVector<QPointer<TrackpadWidget>> splitTrackpads_;
    QVector<QPointer<QPlainTextEdit>> splitClipboardEdits_;
    QVector<VoiceUiBinding> voiceUiBindings_;

    // Settings -> Trackpad controls
    QSlider* settingsSpeedSlider_ = nullptr;
    QLabel* settingsSpeedValueLabel_ = nullptr;
    VisualToggleCard* toggleTapLeft_ = nullptr;
    VisualToggleCard* toggleTwoFingerRight_ = nullptr;
    VisualToggleCard* toggleTwoFingerScroll_ = nullptr;
    VisualToggleCard* toggleNaturalScroll_ = nullptr;
    VisualToggleCard* togglePointerAccel_ = nullptr;
    VisualToggleCard* toggleMagneticPrecision_ = nullptr;
    VisualToggleCard* togglePrecisionLoupe_ = nullptr;
    VisualToggleCard* toggleShowSpeedBar_ = nullptr;
    VisualToggleCard* toggleShowScrollButtons_ = nullptr;

    // Settings -> Keyboard controls
    VisualToggleCard* toggleKbHaptics_ = nullptr;
    VisualToggleCard* toggleKbPreview_ = nullptr;
    VisualToggleCard* toggleKbSpaceSlide_ = nullptr;
    VisualToggleCard* toggleSmartFollow_ = nullptr;
    VisualToggleCard* togglePredictiveEcho_ = nullptr;

    // Settings -> Voice controls
    QLabel* voiceEngineStatusLabel_ = nullptr;
    QComboBox* voiceModelCombo_ = nullptr;
    QComboBox* voiceMaxLenCombo_ = nullptr;
    VisualToggleCard* toggleVoiceLiveDraft_ = nullptr;
    VisualToggleCard* toggleVoiceTwoPass_ = nullptr;
    VisualToggleCard* toggleVoicePaste_ = nullptr;
    VisualToggleCard* toggleVoiceTrailingSpace_ = nullptr;

    // Server settings + Devices tab widgets
    QComboBox* savedServersCombo_ = nullptr;
    QLineEdit* serverAddressEdit_ = nullptr;
    QPushButton* serverConnectBtn_ = nullptr;
    QPushButton* forgetServerBtn_ = nullptr;
    QLabel* serverNoticeLabel_ = nullptr;
    QLabel* settingsServerNoticeLabel_ = nullptr;
    QLabel* activeServerBannerLabel_ = nullptr;
    QStackedWidget* serverBodyStack_ = nullptr;

    QWidget* devicesPage_ = nullptr;
    QLineEdit* treeSearchEdit_ = nullptr;
    QLabel* devicesHintLabel_ = nullptr;
    QTreeWidget* connectionTree_ = nullptr;
    QVector<ConnectionNode> loadedConnections_;
    int lastTappedConnIdx_ = -1;
    QString lastConnectDeviceKey_;
    QElapsedTimer lastTapTimer_;
    QElapsedTimer lastConnectLaunchTimer_;

    QWidget* loginPage_ = nullptr;
    QLabel* loginTitleLabel_ = nullptr;
    QLabel* loginMsgLabel_ = nullptr;
    QLineEdit* loginUserEdit_ = nullptr;
    QLineEdit* loginPassEdit_ = nullptr;
    QPushButton* loginShowPassBtn_ = nullptr;
    QCheckBox* loginSaveCredsCheck_ = nullptr;
    ServerProfile pendingLoginProfile_;
    QString pendingResolvedBaseUrl_;

    QWidget* extraAuthPage_ = nullptr;
    QLabel* extraAuthMsgLabel_ = nullptr;
    QFormLayout* extraAuthForm_ = nullptr;
    QMap<QString, QPointer<QLineEdit>> extraAuthInputs_;
    QString pendingExtraAuthBaseUrl_;
    QMap<QString, QString> pendingLoginFields_;

    QWidget* tlsPage_ = nullptr;
    QLabel* tlsHeadlineLabel_ = nullptr;
    QLineEdit* tlsFingerprintEdit_ = nullptr;
    QString pendingTlsHostKey_;
    QString pendingTlsFingerprint_;
};

} // namespace duoguac
