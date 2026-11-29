#pragma once

#include <QMap>
#include <QObject>
#include <QPointer>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <functional>
#include <memory>

class QFileSystemWatcher;
class QLineEdit;
class QScreen;
class QSplitter;
class QStackedWidget;
class QWidget;

namespace duoguac {

class ControlDeckWidget;
class RemoteDisplayWidget;
class SessionManager;

/**
 * Coordinates dual-screen KDE Plasma windows for DuoLinux (Retroid Duo Lite):
 * - Top screen: fullscreen RemoteDisplayWidget (plus temporary overlays:
 *   per-device immediate passcode prompt, or relocated controls while the
 *   bottom screen overlay keyboard is active)
 * - Bottom screen: maximized ControlDeckWidget (keeping Plasma taskbar visible
 *   so Duo's built-in overlay keyboard can open)
 * - Fallback: vertical QSplitter single window when only 1 screen is present
 */
class DualScreenManager : public QObject {
    Q_OBJECT

public:
    struct ScreenAssignment {
        int topIndex = 0;
        int bottomIndex = -1;

        [[nodiscard]] bool isDualScreen() const noexcept
        {
            return topIndex >= 0 && bottomIndex >= 0 && topIndex != bottomIndex;
        }

        bool operator==(const ScreenAssignment& other) const = default;
    };

    struct Options {
        bool forceSingleScreen = false;
        bool swapScreens = false;
        bool windowed = false;
        QString topScreenName;
        QString bottomScreenName;
        QString initialTab;
        QString splitLeft;
        QString splitRight;
    };

    DualScreenManager(SessionManager* session, const Options& options, QObject* parent = nullptr);
    ~DualScreenManager() override;

    void show();
    void swapScreens();

    [[nodiscard]] QSize targetRemotePixelSize() const;
    [[nodiscard]] int targetRemoteDpi() const;

    /** Pure helper selecting top/bottom display indices from screen geometries. */
    [[nodiscard]] static ScreenAssignment assignScreens(
        const QVector<QRect>& geometries,
        bool swapped = false);

    /**
     * Pure helper deciding whether bottom controls should relocate to the top
     * screen while an overlay on-screen keyboard occupies the bottom screen.
     */
    [[nodiscard]] static bool shouldRelocateControlsForOsk(
        bool oskStateFileExists,
        bool qtInputMethodVisible,
        int bottomWindowHeight,
        int bottomScreenHeight,
        bool bottomSeenNormalHeight,
        bool currentlyRelocated) noexcept;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void applyLayout();
    void tearDownWindows();
    void requestQuit();
    QScreen* screenAtIndex(int index) const;
    int findScreenIndexByName(const QString& name) const;

    void setupOskMonitoring();
    void updateOskRelocationState();
    void setControlsRelocatedToTop(bool relocate);
    static QString oskStateDirectory();
    static QString oskStateFilePath();
    static void dismissOverlayKeyboard();
    static void runKWinScript(const QString& scriptName, const QString& scriptBody);
    static void routeWindowsViaKWin(
        const QString& topScreenName,
        const QString& bottomScreenName,
        bool topFullscreen);
    static void activateTopWindowViaKWin();
    static void activateBottomWindowViaKWin();

    void showDevicePasscodePrompt(const QStringList& names);
    void submitDevicePasscodePrompt();
    void cancelDevicePasscodePrompt();
    void hideDevicePasscodePrompt();

    SessionManager* session_ = nullptr;
    Options options_;
    bool swapped_ = false;
    bool shuttingDown_ = false;

    RemoteDisplayWidget* displayWidget_ = nullptr;
    ControlDeckWidget* controlDeck_ = nullptr;

    std::unique_ptr<QWidget> topWindow_;
    std::unique_ptr<QWidget> bottomWindow_;
    std::unique_ptr<QWidget> singleWindow_;

    QStackedWidget* topStack_ = nullptr;
    QWidget* topPromptHost_ = nullptr;
    QWidget* topControlHost_ = nullptr;

    QStackedWidget* bottomStack_ = nullptr;
    QWidget* bottomControlHost_ = nullptr;
    QWidget* oskPlaceholder_ = nullptr;

    QFileSystemWatcher* oskWatcher_ = nullptr;
    QTimer oskPollTimer_;
    int activeTopScreenIdx_ = 0;
    int activeBottomScreenIdx_ = -1;
    bool bottomSeenNormalHeight_ = false;
    bool controlsRelocatedToTop_ = false;

    bool hasActiveTopPrompt_ = false;
    QVector<QPointer<QLineEdit>> promptEdits_;
    QMap<QString, QPointer<QLineEdit>> promptNamedEdits_;
    QPointer<QLineEdit> activePromptEdit_;
    QPointer<QWidget> lastDeckTextFocus_;
};

} // namespace duoguac
