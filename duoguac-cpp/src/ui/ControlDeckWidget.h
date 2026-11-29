#pragma once

#include "core/GuacModels.h"
#include "ui/SessionManager.h"
#include "ui/TouchKeyboardWidget.h"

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
class QPushButton;
class QSplitter;
class QStackedWidget;
class QTabWidget;
class QTreeWidget;
class QTreeWidgetItem;

namespace duoguac {

class RemoteDisplayWidget;
class TouchKeyboardWidget;
class TrackpadWidget;

/**
 * Persistent bottom-screen cockpit for DuoLinux / KDE Plasma.
 *
 * Hosts top quick-view controls, persistent touchscreen QWERTY keyboard,
 * relative trackpad, split mode, clipboard/macro editor, and a streamlined
 * Servers tab with inline login, 2FA, TLS verification, and device list.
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
    void setSplitPanes(SplitPaneKind left, SplitPaneKind right);

    [[nodiscard]] SplitPaneKind leftSplitPane() const noexcept { return splitLeftKind_; }
    [[nodiscard]] SplitPaneKind rightSplitPane() const noexcept { return splitRightKind_; }
    [[nodiscard]] static std::optional<SplitPaneKind> parseSplitPaneKind(const QString& name);

signals:
    void swapScreensRequested();
    void quitRequested();

private:
    void buildUi();
    QWidget* buildTopBar();
    QWidget* buildSplitTab();
    QWidget* buildClipboardTab();
    QWidget* buildServersTab();
    QWidget* buildDevicesPage(QWidget* parent);
    QWidget* buildLoginPage(QWidget* parent);
    QWidget* buildExtraAuthPage(QWidget* parent);
    QWidget* buildTlsPage(QWidget* parent);

    QWidget* createSplitModule(SplitPaneKind kind, QWidget* parent);
    void rebuildSplitSide(bool isLeft, SplitPaneKind kind);
    void applyDefaultSplitSizes();
    void swapSplitSides();
    void cycleFitMode();
    void loadSplitPreferences();
    void saveSplitPreferences() const;
    void wireKeyboard(TouchKeyboardWidget* kb);
    void wireTrackpad(TrackpadWidget* pad);
    void bindClipboardControls(
        QPlainTextEdit* edit,
        QPushButton* pullBtn,
        QPushButton* sendBtn,
        QPushButton* sendPasteBtn,
        QPushButton* typeBtn);

    void refreshServerList();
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
    ScreenInfoProvider screenInfoProvider_;
    LocalKeySink localKeySink_;
    bool externalRequiredPromptHandled_ = false;

    QLabel* statusLabel_ = nullptr;
    QPushButton* fitModeButton_ = nullptr;
    int fitModeIndex_ = 0;
    QPushButton* muteButton_ = nullptr;
    QPushButton* disconnectButton_ = nullptr;
    QTabWidget* tabs_ = nullptr;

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
    QVector<QPointer<QPlainTextEdit>> splitClipboardEdits_;

    QComboBox* savedServersCombo_ = nullptr;
    QLineEdit* serverAddressEdit_ = nullptr;
    QPushButton* serverConnectBtn_ = nullptr;
    QPushButton* forgetServerBtn_ = nullptr;
    QLabel* serverNoticeLabel_ = nullptr;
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
