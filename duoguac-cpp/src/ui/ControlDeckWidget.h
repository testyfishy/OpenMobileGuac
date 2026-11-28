#pragma once

#include "core/GuacModels.h"
#include "ui/SessionManager.h"

#include <QMap>
#include <QSize>
#include <QVector>
#include <QWidget>

#include <functional>
#include <utility>

class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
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
    using ScreenInfoProvider = std::function<std::pair<QSize, int>()>;

    ControlDeckWidget(
        SessionManager* session,
        RemoteDisplayWidget* display,
        QWidget* parent = nullptr);

    void setScreenInfoProvider(ScreenInfoProvider provider);
    void selectTabByName(const QString& tabName);

signals:
    void swapScreensRequested();
    void quitRequested();

private:
    void buildUi();
    QWidget* buildTopBar();
    QWidget* buildSplitTab();
    QWidget* buildClipboardTab();
    QWidget* buildServersTab();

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
    QPushButton* muteButton_ = nullptr;
    QPushButton* disconnectButton_ = nullptr;
    QTabWidget* tabs_ = nullptr;

    TouchKeyboardWidget* keyboard_ = nullptr;
    TrackpadWidget* trackpad_ = nullptr;
    TrackpadWidget* splitTrackpad_ = nullptr;
    QPlainTextEdit* clipboardEdit_ = nullptr;

    QListWidget* serverList_ = nullptr;
    QLineEdit* treeSearchEdit_ = nullptr;
    QTreeWidget* connectionTree_ = nullptr;
    QVector<ConnectionNode> loadedConnections_;

    QString lastLoginProfileId_;
    QString lastLoginPassword_;
    QMap<QString, QString> pendingLoginFields_;
};

} // namespace duoguac
