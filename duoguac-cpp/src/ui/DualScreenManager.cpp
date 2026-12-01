#include "ui/DualScreenManager.h"

#include "core/GuacKeysyms.h"
#include "ui/ControlDeckWidget.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/SessionManager.h"

#include <QAbstractButton>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QFormLayout>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QInputMethod>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QScreen>
#include <QSplitter>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

#include <algorithm>
#include <cmath>

namespace duoguac {

namespace {

constexpr auto kDuoOskBinary = "/usr/local/bin/duo-osk";

bool isSensitiveParamName(const QString& name)
{
    return name.contains(QLatin1String("password"), Qt::CaseInsensitive)
        || name.contains(QLatin1String("passphrase"), Qt::CaseInsensitive)
        || name.contains(QLatin1String("passcode"), Qt::CaseInsensitive)
        || name.contains(QLatin1String("pin"), Qt::CaseInsensitive)
        || name.contains(QLatin1String("secret"), Qt::CaseInsensitive)
        || name.contains(QLatin1String("token"), Qt::CaseInsensitive);
}

void clearWidgetLayout(QWidget* container)
{
    if (container == nullptr || container->layout() == nullptr) {
        return;
    }
    QLayout* layout = container->layout();
    while (QLayoutItem* item = layout->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
}

void moveWidgetToHost(QWidget* widget, QWidget* host)
{
    if (widget == nullptr || host == nullptr || host->layout() == nullptr) {
        return;
    }
    if (widget->parentWidget() == host) {
        widget->show();
        return;
    }
    if (QWidget* oldParent = widget->parentWidget()) {
        if (QLayout* oldLayout = oldParent->layout()) {
            oldLayout->removeWidget(widget);
        }
    }
    host->layout()->addWidget(widget);
    widget->show();
}

} // namespace

DualScreenManager::ScreenAssignment DualScreenManager::assignScreens(
    const QVector<QRect>& geometries,
    bool swapped)
{
    if (geometries.isEmpty()) {
        return {-1, -1};
    }
    if (geometries.size() == 1) {
        return {0, -1};
    }

    int topIdx = 0;
    for (int i = 1; i < geometries.size(); ++i) {
        const QRect& cur = geometries.at(i);
        const QRect& best = geometries.at(topIdx);
        if (cur.y() < best.y() || (cur.y() == best.y() && cur.x() < best.x())) {
            topIdx = i;
        }
    }

    int bottomIdx = -1;
    for (int i = 0; i < geometries.size(); ++i) {
        if (i == topIdx) {
            continue;
        }
        if (bottomIdx < 0 || geometries.at(i).y() > geometries.at(bottomIdx).y()) {
            bottomIdx = i;
        }
    }

    if (swapped && bottomIdx >= 0) {
        std::swap(topIdx, bottomIdx);
    }
    return {topIdx, bottomIdx};
}

bool DualScreenManager::shouldRelocateControlsForOsk(
    bool oskStateFileExists,
    bool qtInputMethodVisible,
    int bottomWindowHeight,
    int bottomScreenHeight,
    bool bottomSeenNormalHeight,
    bool currentlyRelocated) noexcept
{
    if (oskStateFileExists || qtInputMethodVisible) {
        return true;
    }
    if (bottomSeenNormalHeight && bottomScreenHeight > 0 && bottomWindowHeight > 0) {
        const int enterThreshold = (bottomScreenHeight * 55) / 100;
        const int exitThreshold = (bottomScreenHeight * 65) / 100;
        return currentlyRelocated
            ? (bottomWindowHeight < exitThreshold)
            : (bottomWindowHeight < enterThreshold);
    }
    return false;
}

DualScreenManager::DualScreenManager(
    SessionManager* session,
    const Options& options,
    QObject* parent)
    : QObject(parent)
    , session_(session)
    , options_(options)
    , swapped_(options.swapScreens)
{
    displayWidget_ = new RemoteDisplayWidget();
    displayWidget_->setDisplay(session_->display());

    controlDeck_ = new ControlDeckWidget(session_, displayWidget_);
    controlDeck_->setExternalRequiredPromptHandled(true);
    controlDeck_->setScreenInfoProvider([this]() {
        return std::pair<QSize, int>{targetRemotePixelSize(), targetRemoteDpi()};
    });

    connect(displayWidget_, &RemoteDisplayWidget::mouseInput, session_, &SessionManager::sendPointerAbsolute);
    connect(displayWidget_, &RemoteDisplayWidget::keyInput, session_, &SessionManager::sendKeyEvent);
    connect(displayWidget_, &RemoteDisplayWidget::framePresented, session_, &SessionManager::notifyFramePresented);
    connect(displayWidget_, &RemoteDisplayWidget::gestureActiveChanged, session_, &SessionManager::setGestureActive);
    connect(displayWidget_, &RemoteDisplayWidget::userPanned, session_, &SessionManager::notifyUserPan);
    connect(session_, &SessionManager::smartFollowTarget, displayWidget_, &RemoteDisplayWidget::followDamagePoint);
    connect(session_, &SessionManager::predictiveEchoChanged, displayWidget_, &RemoteDisplayWidget::setPredictiveEchoText);
    session_->client().setPresentationGatedSync(true);
    connect(controlDeck_, &ControlDeckWidget::swapScreensRequested, this, &DualScreenManager::swapScreens);
    connect(controlDeck_, &ControlDeckWidget::quitRequested, this, &DualScreenManager::requestQuit);

    if (!options_.initialTab.isEmpty()) {
        controlDeck_->selectTabByName(options_.initialTab);
    }
    if (!options_.splitLeft.isEmpty() || !options_.splitRight.isEmpty()) {
        const auto left = ControlDeckWidget::parseSplitPaneKind(options_.splitLeft)
                              .value_or(controlDeck_->leftSplitPane());
        const auto right = ControlDeckWidget::parseSplitPaneKind(options_.splitRight)
                               .value_or(controlDeck_->rightSplitPane());
        controlDeck_->setSplitPanes(left, right);
    }

    connect(
        session_,
        &SessionManager::connectionParametersRequired,
        this,
        &DualScreenManager::showDevicePasscodePrompt);

    connect(
        session_,
        &SessionManager::connectionStateChanged,
        this,
        [this](SessionManager::ConnectionState state, const QString& text) {
            if (shuttingDown_ || displayWidget_ == nullptr) {
                return;
            }
            const bool isReconnecting = (state == SessionManager::ConnectionState::Reconnecting);
            const bool showOverlay = (state != SessionManager::ConnectionState::Connected) && !isReconnecting;
            const QString msg = text.isEmpty()
                ? QStringLiteral("Ready — connect to a server on the bottom screen")
                : text;
            displayWidget_->setReconnectBanner(msg, isReconnecting);
            displayWidget_->setStatusOverlay(msg, showOverlay);

            if (hasActiveTopPrompt_
                && (state == SessionManager::ConnectionState::Connecting
                    || state == SessionManager::ConnectionState::Connected
                    || state == SessionManager::ConnectionState::Disconnected
                    || state == SessionManager::ConnectionState::Error)) {
                hideDevicePasscodePrompt();
            }
        });
    displayWidget_->setStatusOverlay(
        QStringLiteral("Ready — connect to a server on the bottom screen"),
        true);

    if (qApp != nullptr) {
        connect(qApp, &QApplication::focusChanged, this, [this](QWidget*, QWidget* now) {
            if (shuttingDown_ || controlDeck_ == nullptr || now == nullptr) {
                return;
            }
            if (!controlDeck_->isAncestorOf(now)) {
                return;
            }
            if (qobject_cast<QLineEdit*>(now) != nullptr || qobject_cast<QPlainTextEdit*>(now) != nullptr) {
                lastDeckTextFocus_ = now;
            }
        });
    }

    setupOskMonitoring();
}

DualScreenManager::~DualScreenManager()
{
    shuttingDown_ = true;
    oskPollTimer_.stop();
    tearDownWindows();
    delete controlDeck_;
    controlDeck_ = nullptr;
    delete displayWidget_;
    displayWidget_ = nullptr;
}

void DualScreenManager::show()
{
    applyLayout();
}

void DualScreenManager::swapScreens()
{
    swapped_ = !swapped_;
    applyLayout();
    if (session_ != nullptr && session_->connectionState() == SessionManager::ConnectionState::Connected) {
        session_->resizeRemoteDisplay(targetRemotePixelSize());
    }
}

int DualScreenManager::findScreenIndexByName(const QString& name) const
{
    if (name.isEmpty()) {
        return -1;
    }
    const QList<QScreen*> screens = QGuiApplication::screens();
    for (int i = 0; i < screens.size(); ++i) {
        if (screens.at(i)->name().compare(name, Qt::CaseInsensitive) == 0) {
            return i;
        }
    }
    return -1;
}

QScreen* DualScreenManager::screenAtIndex(int index) const
{
    const QList<QScreen*> screens = QGuiApplication::screens();
    if (index < 0 || index >= screens.size()) {
        return nullptr;
    }
    return screens.at(index);
}

QSize DualScreenManager::targetRemotePixelSize() const
{
    if (QScreen* s = screenAtIndex(activeTopScreenIdx_)) {
        const qreal dpr = std::max<qreal>(1.0, s->devicePixelRatio());
        return QSize(
            static_cast<int>(std::floor(s->size().width() * dpr)),
            static_cast<int>(std::floor(s->size().height() * dpr)));
    }
    if (displayWidget_ != nullptr && !displayWidget_->size().isEmpty()) {
        return displayWidget_->size();
    }
    return {1280, 720};
}

int DualScreenManager::targetRemoteDpi() const
{
    if (QScreen* s = screenAtIndex(activeTopScreenIdx_)) {
        return std::max(72, static_cast<int>(std::round(s->logicalDotsPerInch())));
    }
    return 96;
}

QString DualScreenManager::oskStateDirectory()
{
    const QString runtimeDir = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!runtimeDir.isEmpty()) {
        return runtimeDir;
    }
#ifdef Q_OS_UNIX
    return QStringLiteral("/run/user/%1").arg(::getuid());
#else
    return {};
#endif
}

QString DualScreenManager::oskStateFilePath()
{
    const QString dir = oskStateDirectory();
    if (dir.isEmpty()) {
        return {};
    }
    return QDir(dir).filePath(QStringLiteral("duo-osk.on"));
}

void DualScreenManager::dismissOverlayKeyboard()
{
    if (QFileInfo::exists(QLatin1String(kDuoOskBinary))) {
        if (QProcess::startDetached(QLatin1String(kDuoOskBinary), {QStringLiteral("hide")})) {
            return;
        }
    }
    if (QInputMethod* im = QGuiApplication::inputMethod()) {
        im->hide();
    }
}

void DualScreenManager::runKWinScript(const QString& scriptName, const QString& scriptBody)
{
    const QString platform = QGuiApplication::platformName().toLower();
    if (platform.contains(QLatin1String("offscreen")) || platform.contains(QLatin1String("minimal"))) {
        return;
    }

    QString qdbusBin = QStandardPaths::findExecutable(QStringLiteral("qdbus6"));
    if (qdbusBin.isEmpty()) {
        qdbusBin = QStandardPaths::findExecutable(QStringLiteral("qdbus"));
    }
    if (qdbusBin.isEmpty()) {
        return;
    }

    const QString tempDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    if (tempDir.isEmpty()) {
        return;
    }
    const QString scriptPath = QDir(tempDir).filePath(
        QStringLiteral("%1-%2.js").arg(scriptName).arg(QCoreApplication::applicationPid()));

    QFile f(scriptPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return;
    }
    f.write(scriptBody.toUtf8());
    f.close();

    const QString runner = QStringLiteral(
        "QDBUS=\"$1\"; SCRIPT=\"$2\"; NAME=\"$3\"; "
        "\"$QDBUS\" org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript \"$NAME\" >/dev/null 2>&1 || true; "
        "\"$QDBUS\" org.kde.KWin /Scripting org.kde.kwin.Scripting.loadScript \"$SCRIPT\" \"$NAME\" >/dev/null 2>&1 || true; "
        "\"$QDBUS\" org.kde.KWin /Scripting org.kde.kwin.Scripting.start >/dev/null 2>&1 || true; "
        "\"$QDBUS\" org.kde.KWin /Scripting org.kde.kwin.Scripting.unloadScript \"$NAME\" >/dev/null 2>&1 || true; "
        "rm -f \"$SCRIPT\"");

    QProcess::startDetached(
        QStringLiteral("/bin/sh"),
        {QStringLiteral("-c"), runner, QStringLiteral("_"), qdbusBin, scriptPath, scriptName});
}

void DualScreenManager::routeWindowsViaKWin(
    const QString& topScreenName,
    const QString& bottomScreenName,
    bool topFullscreen)
{
    auto escapeJs = [](QString s) {
        s.replace(QLatin1Char('\\'), QStringLiteral("\\\\"));
        s.replace(QLatin1Char('"'), QStringLiteral("\\\""));
        return s;
    };

    const QString script = QStringLiteral(
        "(function() {"
        "  var topHint = \"%1\";"
        "  var botHint = \"%2\";"
        "  var topFs = %3;"
        "  var screens = workspace.screens;"
        "  if (!screens || screens.length < 2) return;"
        "  var topScr = screens[0];"
        "  var botScr = screens[1];"
        "  for (var i = 0; i < screens.length; i++) {"
        "    if (topHint && screens[i].name === topHint) topScr = screens[i];"
        "    if (botHint && screens[i].name === botHint) botScr = screens[i];"
        "  }"
        "  if (topScr === botScr) {"
        "    for (var j = 0; j < screens.length; j++) {"
        "      if (screens[j] !== topScr) { botScr = screens[j]; break; }"
        "    }"
        "  }"
        "  var wins = workspace.windowList();"
        "  for (var i = 0; i < wins.length; i++) {"
        "    var w = wins[i];"
        "    if (w.resourceClass !== \"duoguac\") continue;"
        "    if (w.caption.indexOf(\"DuoGuac Display\") !== -1) {"
        "      w.fullScreen = false;"
        "      workspace.sendClientToScreen(w, topScr);"
        "      w.fullScreen = topFs;"
        "    } else if (w.caption.indexOf(\"DuoGuac Controls\") !== -1) {"
        "      w.fullScreen = false;"
        "      workspace.sendClientToScreen(w, botScr);"
        "      w.setMaximize(true, true);"
        "      workspace.activeWindow = w;"
        "    }"
        "  }"
        "})();\n")
        .arg(escapeJs(topScreenName), escapeJs(bottomScreenName), topFullscreen ? QStringLiteral("true") : QStringLiteral("false"));

    runKWinScript(QStringLiteral("duoguac_route"), script);
}

void DualScreenManager::activateTopWindowViaKWin()
{
    const QString script = QStringLiteral(
        "(function() {"
        "  var wins = workspace.windowList();"
        "  for (var i = 0; i < wins.length; i++) {"
        "    var w = wins[i];"
        "    if (w.resourceClass === \"duoguac\" && w.caption.indexOf(\"DuoGuac Display\") !== -1) {"
        "      workspace.activeWindow = w;"
        "      break;"
        "    }"
        "  }"
        "})();\n");

    runKWinScript(QStringLiteral("duoguac_activate_top"), script);
}

void DualScreenManager::activateBottomWindowViaKWin()
{
    const QString script = QStringLiteral(
        "(function() {"
        "  var wins = workspace.windowList();"
        "  for (var i = 0; i < wins.length; i++) {"
        "    var w = wins[i];"
        "    if (w.resourceClass === \"duoguac\" && w.caption.indexOf(\"DuoGuac Controls\") !== -1) {"
        "      workspace.activeWindow = w;"
        "      break;"
        "    }"
        "  }"
        "})();\n");

    runKWinScript(QStringLiteral("duoguac_activate_bottom"), script);
}

void DualScreenManager::setupOskMonitoring()
{
    oskWatcher_ = new QFileSystemWatcher(this);
    const QString dir = oskStateDirectory();
    if (!dir.isEmpty() && QFileInfo::exists(dir)) {
        oskWatcher_->addPath(dir);
    }
    const QString stateFile = oskStateFilePath();
    if (!stateFile.isEmpty() && QFileInfo::exists(stateFile)) {
        oskWatcher_->addPath(stateFile);
    }

    connect(oskWatcher_, &QFileSystemWatcher::directoryChanged, this, [this]() {
        const QString file = oskStateFilePath();
        if (!file.isEmpty() && QFileInfo::exists(file) && !oskWatcher_->files().contains(file)) {
            oskWatcher_->addPath(file);
        }
        updateOskRelocationState();
    });
    connect(oskWatcher_, &QFileSystemWatcher::fileChanged, this, &DualScreenManager::updateOskRelocationState);

    if (QInputMethod* im = QGuiApplication::inputMethod()) {
        connect(im, &QInputMethod::visibleChanged, this, &DualScreenManager::updateOskRelocationState);
    }

    oskPollTimer_.setInterval(300);
    connect(&oskPollTimer_, &QTimer::timeout, this, &DualScreenManager::updateOskRelocationState);
}

void DualScreenManager::updateOskRelocationState()
{
    if (shuttingDown_ || !topWindow_ || !bottomWindow_) {
        return;
    }

    const QString stateFile = oskStateFilePath();
    const bool oskFileActive = !stateFile.isEmpty() && QFileInfo::exists(stateFile);
    const QInputMethod* im = QGuiApplication::inputMethod();
    const bool imVisible = (im != nullptr && im->isVisible());

    QScreen* bottomScreen = screenAtIndex(activeBottomScreenIdx_);
    const int bottomScreenH = bottomScreen != nullptr ? bottomScreen->size().height() : 0;
    const int bottomWinH = bottomWindow_->height();

    if (bottomWindow_->isVisible() && bottomScreenH > 0 && bottomWinH >= (bottomScreenH * 65) / 100) {
        bottomSeenNormalHeight_ = true;
    }

    const bool shouldRelocate = shouldRelocateControlsForOsk(
        oskFileActive,
        imVisible,
        bottomWinH,
        bottomScreenH,
        bottomSeenNormalHeight_,
        controlsRelocatedToTop_);

    if (shouldRelocate != controlsRelocatedToTop_) {
        qInfo("Overlay keyboard relocation state -> %s", shouldRelocate ? "top" : "bottom");
        setControlsRelocatedToTop(shouldRelocate);
    }
}

void DualScreenManager::setControlsRelocatedToTop(bool relocate)
{
    if (!topWindow_ || !bottomWindow_ || topStack_ == nullptr || bottomStack_ == nullptr
        || topControlHost_ == nullptr || bottomControlHost_ == nullptr || oskPlaceholder_ == nullptr) {
        controlsRelocatedToTop_ = false;
        return;
    }

    controlsRelocatedToTop_ = relocate;

    if (relocate) {
        QPointer<QWidget> prevFocus = QApplication::focusWidget();
        bool focusWasInDeck = !prevFocus.isNull()
            && (prevFocus == controlDeck_ || controlDeck_->isAncestorOf(prevFocus));
        if (!focusWasInDeck && !lastDeckTextFocus_.isNull()
            && controlDeck_->isAncestorOf(lastDeckTextFocus_)
            && lastDeckTextFocus_->isVisibleTo(controlDeck_)) {
            prevFocus = lastDeckTextFocus_;
            focusWasInDeck = true;
        }

        bottomStack_->setCurrentWidget(oskPlaceholder_);

        if (hasActiveTopPrompt_) {
            topStack_->setCurrentWidget(topPromptHost_);
            topWindow_->raise();
            topWindow_->activateWindow();
            activateTopWindowViaKWin();
            if (!activePromptEdit_.isNull()) {
                activePromptEdit_->setFocus(Qt::OtherFocusReason);
            }
            return;
        }

        moveWidgetToHost(controlDeck_, topControlHost_);
        topStack_->setCurrentWidget(topControlHost_);
        topWindow_->raise();
        topWindow_->activateWindow();
        activateTopWindowViaKWin();
        if (focusWasInDeck && !prevFocus.isNull()) {
            prevFocus->setFocus(Qt::OtherFocusReason);
            QTimer::singleShot(0, this, [this, prevFocus]() {
                if (!shuttingDown_ && controlsRelocatedToTop_ && topWindow_ && !prevFocus.isNull()) {
                    topWindow_->raise();
                    topWindow_->activateWindow();
                    activateTopWindowViaKWin();
                    prevFocus->setFocus(Qt::OtherFocusReason);
                }
            });
        }
        return;
    }

    moveWidgetToHost(controlDeck_, bottomControlHost_);
    bottomStack_->setCurrentWidget(bottomControlHost_);
    if (hasActiveTopPrompt_ && topPromptHost_ != nullptr) {
        topStack_->setCurrentWidget(topPromptHost_);
    } else {
        bottomWindow_->raise();
        bottomWindow_->activateWindow();
        activateBottomWindowViaKWin();
        if (displayWidget_ != nullptr) {
            topStack_->setCurrentWidget(displayWidget_);
        }
        if (!lastDeckTextFocus_.isNull()
            && controlDeck_->isAncestorOf(lastDeckTextFocus_)
            && lastDeckTextFocus_->isVisibleTo(controlDeck_)) {
            lastDeckTextFocus_->setFocus(Qt::OtherFocusReason);
        }
    }
}

void DualScreenManager::tearDownWindows()
{
    oskPollTimer_.stop();
    hideDevicePasscodePrompt();

    if (displayWidget_ != nullptr) {
        displayWidget_->setParent(nullptr);
    }
    if (controlDeck_ != nullptr) {
        controlDeck_->setParent(nullptr);
    }
    if (topWindow_) {
        topWindow_->removeEventFilter(this);
        topWindow_.reset();
    }
    if (bottomWindow_) {
        bottomWindow_->removeEventFilter(this);
        bottomWindow_.reset();
    }
    if (singleWindow_) {
        singleWindow_->removeEventFilter(this);
        singleWindow_.reset();
    }

    topStack_ = nullptr;
    topPromptHost_ = nullptr;
    topControlHost_ = nullptr;
    bottomStack_ = nullptr;
    bottomControlHost_ = nullptr;
    oskPlaceholder_ = nullptr;
    bottomSeenNormalHeight_ = false;
    controlsRelocatedToTop_ = false;
}

void DualScreenManager::applyLayout()
{
    tearDownWindows();

    const QList<QScreen*> screens = QGuiApplication::screens();
    QVector<QRect> geometries;
    geometries.reserve(screens.size());
    for (const QScreen* s : screens) {
        geometries.append(s->geometry());
    }

    ScreenAssignment assignment = assignScreens(geometries, swapped_);
    const int overrideTop = findScreenIndexByName(options_.topScreenName);
    const int overrideBottom = findScreenIndexByName(options_.bottomScreenName);
    if (overrideTop >= 0) {
        assignment.topIndex = overrideTop;
    }
    if (overrideBottom >= 0 && overrideBottom != assignment.topIndex) {
        assignment.bottomIndex = overrideBottom;
    }

    activeTopScreenIdx_ = std::max(0, assignment.topIndex);
    activeBottomScreenIdx_ = assignment.bottomIndex;
    qInfo("DualScreenManager layout: screens=%lld top=%d bottom=%d forceSingle=%d",
        static_cast<long long>(screens.size()),
        assignment.topIndex,
        assignment.bottomIndex,
        options_.forceSingleScreen ? 1 : 0);

    if (!options_.forceSingleScreen && assignment.isDualScreen()) {
        QScreen* topScreen = screenAtIndex(assignment.topIndex);
        QScreen* bottomScreen = screenAtIndex(assignment.bottomIndex);

        topWindow_ = std::make_unique<QWidget>();
        topWindow_->setWindowTitle(QStringLiteral("DuoGuac Display"));
        topWindow_->setAttribute(Qt::WA_StyledBackground, true);
        topWindow_->setStyleSheet(QStringLiteral("background-color: #000000;"));
        topWindow_->installEventFilter(this);

        auto* topLayout = new QVBoxLayout(topWindow_.get());
        topLayout->setContentsMargins(0, 0, 0, 0);
        topLayout->setSpacing(0);

        topStack_ = new QStackedWidget(topWindow_.get());
        topLayout->addWidget(topStack_);

        topStack_->addWidget(displayWidget_);

        topPromptHost_ = new QWidget(topStack_);
        topPromptHost_->setAttribute(Qt::WA_StyledBackground, true);
        topPromptHost_->setStyleSheet(QStringLiteral("background-color: #0c1017;"));
        auto* promptHostLayout = new QVBoxLayout(topPromptHost_);
        promptHostLayout->setContentsMargins(24, 24, 24, 24);
        topStack_->addWidget(topPromptHost_);

        topControlHost_ = new QWidget(topStack_);
        topControlHost_->setAttribute(Qt::WA_StyledBackground, true);
        topControlHost_->setStyleSheet(QStringLiteral("background-color: #141820;"));
        auto* topCtrlLayout = new QVBoxLayout(topControlHost_);
        topCtrlLayout->setContentsMargins(0, 0, 0, 0);
        topCtrlLayout->setSpacing(0);
        topStack_->addWidget(topControlHost_);
        topStack_->setCurrentWidget(displayWidget_);

        bottomWindow_ = std::make_unique<QWidget>();
        bottomWindow_->setWindowTitle(QStringLiteral("DuoGuac Controls"));
        bottomWindow_->setMinimumSize(1, 1);
        bottomWindow_->setAttribute(Qt::WA_StyledBackground, true);
        bottomWindow_->setStyleSheet(QStringLiteral("background-color: #141820;"));
        bottomWindow_->installEventFilter(this);

        auto* bottomLayout = new QVBoxLayout(bottomWindow_.get());
        bottomLayout->setContentsMargins(0, 0, 0, 0);
        bottomLayout->setSpacing(0);

        bottomStack_ = new QStackedWidget(bottomWindow_.get());
        bottomStack_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
        bottomLayout->addWidget(bottomStack_);

        bottomControlHost_ = new QWidget(bottomStack_);
        bottomControlHost_->setAttribute(Qt::WA_StyledBackground, true);
        bottomControlHost_->setStyleSheet(QStringLiteral("background-color: #141820;"));
        auto* bottomCtrlLayout = new QVBoxLayout(bottomControlHost_);
        bottomCtrlLayout->setContentsMargins(0, 0, 0, 0);
        bottomCtrlLayout->setSpacing(0);
        bottomCtrlLayout->addWidget(controlDeck_);
        controlDeck_->show();
        bottomStack_->addWidget(bottomControlHost_);

        oskPlaceholder_ = new QWidget(bottomStack_);
        oskPlaceholder_->setFocusPolicy(Qt::NoFocus);
        oskPlaceholder_->setMinimumHeight(36);
        oskPlaceholder_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
        oskPlaceholder_->setAttribute(Qt::WA_StyledBackground, true);
        oskPlaceholder_->setStyleSheet(QStringLiteral("background-color: #10141c; color: #c7d4e8;"));
        auto* placeholderLayout = new QHBoxLayout(oskPlaceholder_);
        placeholderLayout->setContentsMargins(16, 8, 16, 8);
        placeholderLayout->setSpacing(12);
        auto* bannerLbl = new QLabel(
            QStringLiteral("Overlay keyboard active — controls moved to top screen"),
            oskPlaceholder_);
        bannerLbl->setStyleSheet(QStringLiteral("font-size: 14px; font-weight: 600; color: #b7c8e0;"));
        bannerLbl->setWordWrap(true);
        placeholderLayout->addWidget(bannerLbl, 1);

        auto* hideKbdBtn = new QPushButton(QStringLiteral("Hide Keyboard"), oskPlaceholder_);
        hideKbdBtn->setFocusPolicy(Qt::NoFocus);
        hideKbdBtn->setMinimumHeight(44);
        hideKbdBtn->setMinimumWidth(140);
        hideKbdBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background-color: #1f4f99; border: 1px solid #4b86db;"
            " color: #ffffff; border-radius: 6px; padding: 6px 14px; font-size: 14px; font-weight: 700; }"));
        connect(hideKbdBtn, &QPushButton::clicked, this, []() {
            DualScreenManager::dismissOverlayKeyboard();
        });
        placeholderLayout->addWidget(hideKbdBtn);
        bottomStack_->addWidget(oskPlaceholder_);
        bottomStack_->setCurrentWidget(bottomControlHost_);

        if (topScreen != nullptr) {
            if (!options_.windowed) {
                topWindow_->setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
            }
            topWindow_->setGeometry(topScreen->geometry());
            topWindow_->winId();
            if (QWindow* handle = topWindow_->windowHandle()) {
                handle->setScreen(topScreen);
            }
        }
        if (options_.windowed) {
            topWindow_->show();
        } else {
            topWindow_->showFullScreen();
        }

        if (bottomScreen != nullptr) {
            bottomWindow_->setGeometry(bottomScreen->availableGeometry());
            bottomWindow_->winId();
            if (QWindow* handle = bottomWindow_->windowHandle()) {
                handle->setScreen(bottomScreen);
            }
        }
        if (options_.windowed) {
            bottomWindow_->show();
        } else {
            // Keep bottom window maximized (not fullscreen) so Plasma's bottom
            // taskbar stays visible and Duo's overlay keyboard can populate.
            bottomWindow_->showMaximized();
        }

        oskPollTimer_.start();
        QTimer::singleShot(50, this, &DualScreenManager::updateOskRelocationState);

        const QString topName = topScreen != nullptr ? topScreen->name() : QString();
        const QString botName = bottomScreen != nullptr ? bottomScreen->name() : QString();
        const bool topFs = !options_.windowed;
        for (int delayMs : {150, 600}) {
            QTimer::singleShot(delayMs, this, [this, topName, botName, topFs]() {
                if (!shuttingDown_ && topWindow_ && bottomWindow_) {
                    routeWindowsViaKWin(topName, botName, topFs);
                }
            });
        }
        return;
    }

    singleWindow_ = std::make_unique<QWidget>();
    singleWindow_->setWindowTitle(QStringLiteral("DuoGuac"));
    singleWindow_->setAttribute(Qt::WA_StyledBackground, true);
    singleWindow_->setStyleSheet(QStringLiteral("background-color: #141820;"));
    singleWindow_->installEventFilter(this);
    auto* root = new QVBoxLayout(singleWindow_.get());
    root->setContentsMargins(0, 0, 0, 0);

    auto* splitter = new QSplitter(Qt::Vertical, singleWindow_.get());

    topStack_ = new QStackedWidget(splitter);
    topStack_->addWidget(displayWidget_);
    topPromptHost_ = new QWidget(topStack_);
    topPromptHost_->setAttribute(Qt::WA_StyledBackground, true);
    topPromptHost_->setStyleSheet(QStringLiteral("background-color: #0c1017;"));
    auto* promptHostLayout = new QVBoxLayout(topPromptHost_);
    promptHostLayout->setContentsMargins(20, 20, 20, 20);
    topStack_->addWidget(topPromptHost_);
    topStack_->setCurrentWidget(displayWidget_);

    splitter->addWidget(topStack_);
    splitter->addWidget(controlDeck_);
    controlDeck_->show();
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    root->addWidget(splitter);

    singleWindow_->resize(1024, 900);
    singleWindow_->show();
}

void DualScreenManager::showDevicePasscodePrompt(const QStringList& names)
{
    if (topStack_ == nullptr || topPromptHost_ == nullptr) {
        return;
    }

    hideDevicePasscodePrompt();
    hasActiveTopPrompt_ = true;

    auto* wrapper = new QWidget(topPromptHost_);
    auto* wrapperLayout = new QVBoxLayout(wrapper);
    wrapperLayout->setContentsMargins(0, 0, 0, 0);
    wrapperLayout->addStretch(1);

    auto* hCenter = new QHBoxLayout();
    hCenter->addStretch(1);

    auto* card = new QFrame(wrapper);
    card->setMaximumWidth(620);
    card->setMinimumWidth(420);
    card->setStyleSheet(QStringLiteral(
        "QFrame { background-color: #161c26; border: 1px solid #354663; border-radius: 12px; }"
        "QLabel { border: none; background: transparent; color: #e5ebf5; }"
        "QLineEdit { background-color: #10151e; color: #eef3fb; border: 1px solid #3c4d6b; border-radius: 6px; padding: 6px 10px; font-size: 16px; }"
        "QPushButton { background-color: #232936; color: #e6ecf5; border: 1px solid #3a4559; border-radius: 6px; padding: 6px 16px; font-size: 15px; font-weight: 700; }"
        "QPushButton[btnRole=\"accent\"] { background-color: #1f4f99; border-color: #4b86db; color: #ffffff; }"
        "QPushButton:checked { background-color: #1d6fe8; border-color: #93c5fd; color: #ffffff; }"));

    auto* cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(24, 20, 24, 20);
    cardLayout->setSpacing(12);

    auto* titleLbl = new QLabel(QStringLiteral("Device Passcode Required"), card);
    titleLbl->setStyleSheet(QStringLiteral("font-size: 20px; font-weight: 700; color: #ffffff;"));
    cardLayout->addWidget(titleLbl);

    const ConnectionNode conn = session_->activeConnection();
    if (!conn.name.isEmpty()) {
        const QString proto = conn.protocol.trimmed().toUpper();
        const QString subtitle = proto.isEmpty()
            ? conn.name
            : QStringLiteral("%1 (%2)").arg(conn.name, proto);
        auto* devLbl = new QLabel(subtitle, card);
        devLbl->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 600; color: #8fb4e8;"));
        cardLayout->addWidget(devLbl);
    }

    auto* hintLbl = new QLabel(
        QStringLiteral("Enter the immediate passcode for this device (not saved)."),
        card);
    hintLbl->setWordWrap(true);
    hintLbl->setStyleSheet(QStringLiteral("font-size: 13px; color: #a7b8d0;"));
    cardLayout->addWidget(hintLbl);

    auto* form = new QFormLayout();
    form->setSpacing(10);

    promptEdits_.clear();
    promptNamedEdits_.clear();
    activePromptEdit_.clear();

    for (const QString& name : names) {
        auto* lbl = new QLabel(name + QLatin1Char(':'), card);
        lbl->setStyleSheet(QStringLiteral("font-size: 15px; font-weight: 600; color: #d5e0f0;"));

        auto* rowWidget = new QWidget(card);
        auto* rowLayout = new QHBoxLayout(rowWidget);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(6);

        auto* edit = new QLineEdit(rowWidget);
        edit->setMinimumHeight(50);
        edit->installEventFilter(this);

        const bool sensitive = isSensitiveParamName(name);
        if (sensitive) {
            edit->setEchoMode(QLineEdit::Password);
        }
        rowLayout->addWidget(edit, 1);

        if (sensitive) {
            auto* showBtn = new QPushButton(QStringLiteral("Show"), rowWidget);
            showBtn->setCheckable(true);
            showBtn->setFocusPolicy(Qt::NoFocus);
            showBtn->setMinimumHeight(50);
            showBtn->setMinimumWidth(76);
            connect(showBtn, &QAbstractButton::toggled, edit, [edit, showBtn](bool visible) {
                edit->setEchoMode(visible ? QLineEdit::Normal : QLineEdit::Password);
                showBtn->setText(visible ? QStringLiteral("Hide") : QStringLiteral("Show"));
            });
            rowLayout->addWidget(showBtn);
        }

        form->addRow(lbl, rowWidget);
        promptEdits_.append(edit);
        promptNamedEdits_.insert(name, edit);
        if (activePromptEdit_.isNull()) {
            activePromptEdit_ = edit;
        }
    }
    cardLayout->addLayout(form);

    for (qsizetype i = 0; i < promptEdits_.size(); ++i) {
        QLineEdit* edit = promptEdits_.at(i).data();
        if (edit == nullptr) {
            continue;
        }
        connect(edit, &QLineEdit::returnPressed, this, [this, i]() {
            if (i + 1 < promptEdits_.size() && !promptEdits_.at(i + 1).isNull()) {
                QLineEdit* nextEdit = promptEdits_.at(i + 1).data();
                activePromptEdit_ = nextEdit;
                nextEdit->setFocus();
            } else {
                submitDevicePasscodePrompt();
            }
        });
    }

    auto* btnRow = new QHBoxLayout();
    btnRow->setSpacing(10);

    auto* cancelBtn = new QPushButton(QStringLiteral("Cancel"), card);
    cancelBtn->setObjectName(QStringLiteral("topPromptCancelButton"));
    cancelBtn->setFocusPolicy(Qt::NoFocus);
    cancelBtn->setMinimumHeight(52);
    cancelBtn->setMinimumWidth(120);
    connect(cancelBtn, &QPushButton::clicked, this, &DualScreenManager::cancelDevicePasscodePrompt);
    btnRow->addWidget(cancelBtn);

    btnRow->addStretch(1);

    auto* connectBtn = new QPushButton(QStringLiteral("Connect"), card);
    connectBtn->setObjectName(QStringLiteral("topPromptConnectButton"));
    connectBtn->setFocusPolicy(Qt::NoFocus);
    connectBtn->setProperty("btnRole", QStringLiteral("accent"));
    connectBtn->setMinimumHeight(52);
    connectBtn->setMinimumWidth(150);
    connect(connectBtn, &QPushButton::clicked, this, &DualScreenManager::submitDevicePasscodePrompt);
    btnRow->addWidget(connectBtn);
    cardLayout->addLayout(btnRow);

    hCenter->addWidget(card);
    hCenter->addStretch(1);
    wrapperLayout->addLayout(hCenter);
    wrapperLayout->addStretch(1);

    topPromptHost_->layout()->addWidget(wrapper);
    topStack_->setCurrentWidget(topPromptHost_);

    if (topWindow_) {
        topWindow_->raise();
        topWindow_->activateWindow();
        activateTopWindowViaKWin();
    }
    if (!activePromptEdit_.isNull()) {
        activePromptEdit_->setFocus(Qt::OtherFocusReason);
    }

    if (controlDeck_ != nullptr) {
        if (!controlsRelocatedToTop_) {
            controlDeck_->selectTabByName(QStringLiteral("keyboard"));
        }
        controlDeck_->setLocalKeySink([this](const QVector<KeyEvent>& events) -> bool {
            if (!hasActiveTopPrompt_) {
                return false;
            }
            QLineEdit* edit = activePromptEdit_.data();
            if (edit == nullptr && !promptEdits_.isEmpty()) {
                edit = promptEdits_.constFirst().data();
                activePromptEdit_ = edit;
            }
            if (edit == nullptr) {
                return false;
            }

            for (const KeyEvent& ev : events) {
                if (!ev.pressed) {
                    continue;
                }
                if (ev.keysym == keysym::BackSpace) {
                    edit->backspace();
                } else if (ev.keysym == keysym::Delete) {
                    edit->del();
                } else if (ev.keysym == keysym::Left) {
                    edit->cursorBackward(false);
                } else if (ev.keysym == keysym::Right) {
                    edit->cursorForward(false);
                } else if (ev.keysym == keysym::Home) {
                    edit->home(false);
                } else if (ev.keysym == keysym::End) {
                    edit->end(false);
                } else if (ev.keysym == keysym::Return || ev.keysym == 0xFF8D) {
                    submitDevicePasscodePrompt();
                    return true;
                } else if (ev.keysym == keysym::Escape) {
                    cancelDevicePasscodePrompt();
                    return true;
                } else if (ev.keysym == keysym::Tab) {
                    if (promptEdits_.size() > 1) {
                        const int curIdx = static_cast<int>(promptEdits_.indexOf(edit));
                        const int nextIdx = (curIdx + 1) % static_cast<int>(promptEdits_.size());
                        if (QLineEdit* nextEdit = promptEdits_.at(nextIdx).data()) {
                            activePromptEdit_ = nextEdit;
                            edit = nextEdit;
                            edit->setFocus(Qt::OtherFocusReason);
                        }
                    }
                } else if (ev.keysym >= 0x01000000 && ev.keysym <= 0x0110FFFF) {
                    const char32_t cp = ev.keysym & 0x00FFFFFF;
                    edit->insert(QString::fromUcs4(&cp, 1));
                } else if (ev.keysym >= 0x0020 && ev.keysym <= 0x00FF) {
                    const char32_t cp = ev.keysym;
                    edit->insert(QString::fromUcs4(&cp, 1));
                }
            }
            return true;
        });
    }
}

void DualScreenManager::submitDevicePasscodePrompt()
{
    if (!hasActiveTopPrompt_) {
        return;
    }
    QMap<QString, QString> values;
    for (auto it = promptNamedEdits_.cbegin(); it != promptNamedEdits_.cend(); ++it) {
        if (!it.value().isNull()) {
            values.insert(it.key(), it.value()->text());
        }
    }
    qInfo("Submitting top-screen device parameters (%lld fields)", static_cast<long long>(values.size()));
    hideDevicePasscodePrompt();
    if (session_ != nullptr) {
        session_->sendRequiredParameters(values);
    }
}

void DualScreenManager::cancelDevicePasscodePrompt()
{
    qInfo("Cancelling top-screen device passcode prompt");
    hideDevicePasscodePrompt();
    if (session_ != nullptr) {
        session_->disconnectSession();
    }
}

void DualScreenManager::hideDevicePasscodePrompt()
{
    hasActiveTopPrompt_ = false;
    promptEdits_.clear();
    promptNamedEdits_.clear();
    activePromptEdit_.clear();

    if (controlDeck_ != nullptr) {
        controlDeck_->setLocalKeySink(nullptr);
    }
    clearWidgetLayout(topPromptHost_);

    if (topStack_ != nullptr) {
        if (controlsRelocatedToTop_ && topControlHost_ != nullptr) {
            topStack_->setCurrentWidget(topControlHost_);
        } else if (displayWidget_ != nullptr) {
            topStack_->setCurrentWidget(displayWidget_);
        }
    }
}

void DualScreenManager::requestQuit()
{
    if (shuttingDown_) {
        return;
    }
    shuttingDown_ = true;
    oskPollTimer_.stop();
    if (session_ != nullptr) {
        session_->disconnectSession();
    }
    qApp->quit();
}

bool DualScreenManager::eventFilter(QObject* watched, QEvent* event)
{
    if (!shuttingDown_ && event->type() == QEvent::Close
        && (watched == topWindow_.get() || watched == bottomWindow_.get() || watched == singleWindow_.get())) {
        requestQuit();
    }
    if (watched == bottomWindow_.get() && event->type() == QEvent::Resize) {
        QTimer::singleShot(0, this, &DualScreenManager::updateOskRelocationState);
    }
    if (event->type() == QEvent::FocusIn) {
        if (auto* le = qobject_cast<QLineEdit*>(watched)) {
            if (promptEdits_.contains(le)) {
                activePromptEdit_ = le;
            }
        }
    }
    return QObject::eventFilter(watched, event);
}

} // namespace duoguac
