#pragma once

#include <QObject>
#include <QRect>
#include <QSize>
#include <QString>
#include <QVector>

#include <memory>

class QScreen;
class QSplitter;
class QWidget;

namespace duoguac {

class ControlDeckWidget;
class RemoteDisplayWidget;
class SessionManager;

/**
 * Coordinates dual-screen KDE Plasma windows for DuoLinux (Retroid Duo Lite):
 * - Top screen: fullscreen, zero-chrome RemoteDisplayWidget only
 * - Bottom screen: persistent ControlDeckWidget (keyboard, trackpad, clipboard, servers)
 * - Fallback: vertical QSplitter single window when only 1 screen is present or --single-screen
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

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void applyLayout();
    void tearDownWindows();
    void requestQuit();
    QScreen* screenAtIndex(int index) const;
    int findScreenIndexByName(const QString& name) const;

    SessionManager* session_ = nullptr;
    Options options_;
    bool swapped_ = false;
    bool shuttingDown_ = false;

    RemoteDisplayWidget* displayWidget_ = nullptr;
    ControlDeckWidget* controlDeck_ = nullptr;

    std::unique_ptr<QWidget> topWindow_;
    std::unique_ptr<QWidget> bottomWindow_;
    std::unique_ptr<QWidget> singleWindow_;
    int activeTopScreenIdx_ = 0;
};

} // namespace duoguac
