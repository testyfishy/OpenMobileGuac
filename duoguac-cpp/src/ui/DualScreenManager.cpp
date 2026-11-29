#include "ui/DualScreenManager.h"

#include "ui/ControlDeckWidget.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/SessionManager.h"

#include <QApplication>
#include <QCloseEvent>
#include <QEvent>
#include <QGuiApplication>
#include <QScreen>
#include <QSplitter>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <cmath>

namespace duoguac {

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
    controlDeck_->setScreenInfoProvider([this]() {
        return std::pair<QSize, int>{targetRemotePixelSize(), targetRemoteDpi()};
    });

    connect(displayWidget_, &RemoteDisplayWidget::mouseInput, session_, &SessionManager::sendPointerAbsolute);
    connect(displayWidget_, &RemoteDisplayWidget::keyInput, session_, &SessionManager::sendKeyEvent);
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
        &SessionManager::connectionStateChanged,
        this,
        [this](SessionManager::ConnectionState state, const QString& text) {
            const bool showOverlay = (state != SessionManager::ConnectionState::Connected);
            const QString msg = text.isEmpty()
                ? QStringLiteral("Ready — select a server on the bottom screen")
                : text;
            displayWidget_->setStatusOverlay(msg, showOverlay);
        });
    displayWidget_->setStatusOverlay(
        QStringLiteral("Ready — select a server on the bottom screen"),
        true);
}

DualScreenManager::~DualScreenManager()
{
    shuttingDown_ = true;
    tearDownWindows();
}

void DualScreenManager::show()
{
    applyLayout();
}

void DualScreenManager::swapScreens()
{
    swapped_ = !swapped_;
    applyLayout();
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

void DualScreenManager::tearDownWindows()
{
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
        topLayout->addWidget(displayWidget_);

        bottomWindow_ = std::make_unique<QWidget>();
        bottomWindow_->setWindowTitle(QStringLiteral("DuoGuac Controls"));
        bottomWindow_->setAttribute(Qt::WA_StyledBackground, true);
        bottomWindow_->setStyleSheet(QStringLiteral("background-color: #141820;"));
        bottomWindow_->installEventFilter(this);
        auto* bottomLayout = new QVBoxLayout(bottomWindow_.get());
        bottomLayout->setContentsMargins(0, 0, 0, 0);
        bottomLayout->setSpacing(0);
        bottomLayout->addWidget(controlDeck_);

        auto placeWindow = [this](QWidget* win, QScreen* targetScreen) {
            if (targetScreen != nullptr) {
                if (!options_.windowed) {
                    win->setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
                }
                win->setGeometry(targetScreen->geometry());
                win->winId();
                if (QWindow* handle = win->windowHandle()) {
                    handle->setScreen(targetScreen);
                }
            }
            if (options_.windowed) {
                win->show();
            } else {
                win->showFullScreen();
            }
        };

        placeWindow(topWindow_.get(), topScreen);
        placeWindow(bottomWindow_.get(), bottomScreen);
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
    splitter->addWidget(displayWidget_);
    splitter->addWidget(controlDeck_);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    root->addWidget(splitter);

    singleWindow_->resize(1024, 900);
    singleWindow_->show();
}

void DualScreenManager::requestQuit()
{
    if (shuttingDown_) {
        return;
    }
    shuttingDown_ = true;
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
    return QObject::eventFilter(watched, event);
}

} // namespace duoguac
