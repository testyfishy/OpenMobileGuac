#include "core/AppLogger.h"
#include "ui/DualScreenManager.h"
#include "ui/SessionManager.h"

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("DuoGuac"));
    QApplication::setApplicationVersion(QStringLiteral("0.3.0"));
    QApplication::setDesktopFileName(QStringLiteral("duoguac"));
    duoguac::AppLogger::install();

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Dual-screen Apache Guacamole client for DuoLinux (Retroid Duo Lite / KDE Plasma)"));
    parser.addHelpOption();
    parser.addVersionOption();

    const QCommandLineOption singleOpt(
        QStringLiteral("single-screen"),
        QStringLiteral("Force single-window vertical split layout."));
    const QCommandLineOption swapOpt(
        QStringLiteral("swap-screens"),
        QStringLiteral("Swap top and bottom display assignments."));
    const QCommandLineOption windowedOpt(
        QStringLiteral("windowed"),
        QStringLiteral("Show dual windows with normal window borders instead of fullscreen."));
    const QCommandLineOption topOpt(
        QStringLiteral("top-screen"),
        QStringLiteral("Override top display by Qt screen name (e.g. DSI-1)."),
        QStringLiteral("name"));
    const QCommandLineOption bottomOpt(
        QStringLiteral("bottom-screen"),
        QStringLiteral("Override bottom display by Qt screen name (e.g. DP-1)."),
        QStringLiteral("name"));
    const QCommandLineOption tabOpt(
        QStringLiteral("tab"),
        QStringLiteral("Initial bottom-screen tab (keyboard, trackpad, split, clipboard, devices, settings[:server|trackpad|keyboard|voice])."),
        QStringLiteral("name"));
    const QCommandLineOption splitLeftOpt(
        QStringLiteral("split-left"),
        QStringLiteral("Initial left pane in Split mode (keyboard, trackpad, macros, clipboard)."),
        QStringLiteral("kind"));
    const QCommandLineOption splitRightOpt(
        QStringLiteral("split-right"),
        QStringLiteral("Initial right pane in Split mode (keyboard, trackpad, macros, clipboard)."),
        QStringLiteral("kind"));

    parser.addOption(singleOpt);
    parser.addOption(swapOpt);
    parser.addOption(windowedOpt);
    parser.addOption(topOpt);
    parser.addOption(bottomOpt);
    parser.addOption(tabOpt);
    parser.addOption(splitLeftOpt);
    parser.addOption(splitRightOpt);
    parser.process(app);

    duoguac::DualScreenManager::Options opts;
    opts.forceSingleScreen = parser.isSet(singleOpt);
    opts.swapScreens = parser.isSet(swapOpt);
    opts.windowed = parser.isSet(windowedOpt);
    opts.topScreenName = parser.value(topOpt);
    opts.bottomScreenName = parser.value(bottomOpt);
    opts.initialTab = parser.value(tabOpt);
    opts.splitLeft = parser.value(splitLeftOpt);
    opts.splitRight = parser.value(splitRightOpt);

    duoguac::SessionManager session;
    duoguac::DualScreenManager manager(&session, opts);
    manager.show();

    return app.exec();
}
