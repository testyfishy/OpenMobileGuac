#pragma once

#include "core/GuacModels.h"
#include "ui/SessionManager.h"
#include "ui/TouchKeyboardWidget.h"

#include <QMap>
#include <QPlainTextEdit>
#include <QPointer>
#include <QSize>
#include <QVector>
#include <QWidget>

#include <functional>
#include <optional>
#include <utility>

class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QSplitter;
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
 * relative trackpad, split mode, clipboard/macro editor, and server/connection tree.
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

    ControlDeckWidget(
        SessionManager* session,
        RemoteDisplayWidget* display,
        QWidget* parent = nullptr);
    ~ControlDeckWidget() override;

    void setScreenInfoProvider(ScreenInfoProvider provider);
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
    void populateConnectionTree(const QVector<ConnectionGroupNode>& trees);
    void filterConnectionTree(const QString& query);
    void connectSelectedItem();

    void promptAddOrEditServer(const ServerProfile* existing);
    void promptLoginForSelectedServer();
    void promptAdditionalCredentials(
        const QString& baseUrl,
        const QVector<AuthField>& fields,
        const QString& message);
    void promptTrustCertificate(
        const QString& hostKey,
        const QString& fingerprint,
        const QSslCertificate& certificate,
        bool isMismatch);
    void promptRequiredParameters(const QStringList& names);

    SessionManager* session_ = nullptr;
    RemoteDisplayWidget* display_ = nullptr;
    ScreenInfoProvider screenInfoProvider_;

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

    QListWidget* serverList_ = nullptr;
    QLineEdit* treeSearchEdit_ = nullptr;
    QTreeWidget* connectionTree_ = nullptr;
    QVector<ConnectionNode> loadedConnections_;

    QString lastLoginProfileId_;
    QString lastLoginPassword_;
    QMap<QString, QString> pendingLoginFields_;
};

} // namespace duoguac
