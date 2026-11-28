#include "ui/ControlDeckWidget.h"

#include "core/GuacKeysyms.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/TouchKeyboardWidget.h"
#include "ui/TrackpadWidget.h"
#include "ui/ViewportModel.h"

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QClipboard>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSizePolicy>
#include <QSplitter>
#include <QTabWidget>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>

namespace duoguac {

namespace {

QPushButton* makeBarButton(const QString& text, QWidget* parent, bool checkable = false)
{
    auto* btn = new QPushButton(text, parent);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setCheckable(checkable);
    btn->setMinimumWidth(0);
    btn->setMinimumHeight(30);
    return btn;
}

QPushButton* makeTopBarButton(const QString& text, QWidget* parent, bool checkable = false)
{
    QPushButton* btn = makeBarButton(text, parent, checkable);
    btn->setProperty("barBtn", true);
    btn->setMinimumHeight(28);
    return btn;
}

} // namespace

ControlDeckWidget::ControlDeckWidget(
    SessionManager* session,
    RemoteDisplayWidget* display,
    QWidget* parent)
    : QWidget(parent)
    , session_(session)
    , display_(display)
{
    buildUi();
    refreshServerList();

    connect(session_, &SessionManager::profilesChanged, this, &ControlDeckWidget::refreshServerList);
    connect(session_, &SessionManager::authSucceeded, this, [this](const AuthSession& auth) {
        statusLabel_->setText(QStringLiteral("Signed in: %1").arg(auth.username.isEmpty() ? QStringLiteral("anonymous") : auth.username));
    });
    connect(session_, &SessionManager::authFailed, this, [this](const QString& msg) {
        statusLabel_->setText(msg);
        QMessageBox::warning(this, QStringLiteral("Sign-in Failed"), msg);
    });
    connect(
        session_,
        &SessionManager::additionalCredentialsRequired,
        this,
        &ControlDeckWidget::promptAdditionalCredentials);
    connect(
        session_,
        &SessionManager::connectionTreesReady,
        this,
        [this](const QVector<ConnectionGroupNode>& trees, const QStringList& unavailable) {
            populateConnectionTree(trees);
            if (!unavailable.isEmpty()) {
                statusLabel_->setText(
                    QStringLiteral("Loaded (unavailable: %1)").arg(unavailable.join(QStringLiteral(", "))));
            }
        });
    connect(
        session_,
        &SessionManager::tlsCertificateUntrusted,
        this,
        &ControlDeckWidget::promptTrustCertificate);
    connect(
        session_,
        &SessionManager::connectionParametersRequired,
        this,
        &ControlDeckWidget::promptRequiredParameters);

    connect(
        session_,
        &SessionManager::connectionStateChanged,
        this,
        [this](SessionManager::ConnectionState state, const QString& text) {
            statusLabel_->setText(text);
            const bool active = (state != SessionManager::ConnectionState::Disconnected);
            disconnectButton_->setEnabled(active);
            if (state == SessionManager::ConnectionState::Disconnected) {
                keyboard_->releaseLockedModifiers();
            } else if (state == SessionManager::ConnectionState::Connected && tabs_->currentIndex() == 4) {
                tabs_->setCurrentIndex(0);
            }
        });

    connect(session_, &SessionManager::remoteClipboardChanged, this, [this](const QString& text) {
        if (clipboardEdit_ != nullptr) {
            clipboardEdit_->setPlainText(text);
        }
    });

    connect(session_, &SessionManager::pointerPositionChanged, this, [this](const QPointF& pt) {
        if (display_ != nullptr) {
            display_->followRemotePoint(pt);
        }
    });
}

void ControlDeckWidget::setScreenInfoProvider(ScreenInfoProvider provider)
{
    screenInfoProvider_ = std::move(provider);
}

void ControlDeckWidget::selectTabByName(const QString& tabName)
{
    if (tabs_ == nullptr) {
        return;
    }
    const QString key = tabName.trimmed().toLower();
    if (key == QLatin1String("keyboard")) {
        tabs_->setCurrentIndex(0);
    } else if (key == QLatin1String("trackpad")) {
        tabs_->setCurrentIndex(1);
    } else if (key == QLatin1String("split")) {
        tabs_->setCurrentIndex(2);
    } else if (key == QLatin1String("clipboard") || key == QLatin1String("macros")) {
        tabs_->setCurrentIndex(3);
    } else if (key == QLatin1String("servers")) {
        tabs_->setCurrentIndex(4);
    }
}

void ControlDeckWidget::buildUi()
{
    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(QStringLiteral(
        "QWidget { background-color: #141820; color: #e5ebf5; }"
        "QTabWidget::pane { border: 1px solid #2a3140; background: #141820; }"
        "QTabBar::tab { background: #1c222e; color: #b7c3d6; padding: 6px 12px; border: 1px solid #2a3140; border-bottom: none; border-top-left-radius: 6px; border-top-right-radius: 6px; margin-right: 2px; font-weight: 600; }"
        "QTabBar::tab:selected { background: #263147; color: #ffffff; }"
        "QPushButton { background-color: #232936; color: #e6ecf5; border: 1px solid #323a4b; border-radius: 5px; padding: 4px 10px; font-weight: 600; }"
        "QPushButton:hover { background-color: #2c3445; }"
        "QPushButton:pressed { background-color: #3a465e; }"
        "QPushButton:checked { background-color: #1d6fe8; border-color: #93c5fd; color: #ffffff; }"
        "QPushButton[barBtn=\"true\"] { padding: 3px 6px; font-size: 12px; }"
        "QPushButton[splitBtn=\"true\"] { padding: 2px 3px; font-size: 12px; }"
        "QPushButton[btnRole=\"accent\"] { background-color: #1f4f99; border-color: #4b86db; color: #ffffff; }"
        "QPushButton[btnRole=\"danger\"] { background-color: #5c2329; border-color: #8f3b43; }"
        "QPushButton[btnRole=\"danger\"]:disabled { background-color: #2a1c20; color: #7e686d; border-color: #452930; }"
        "QPushButton[btnRole=\"exit\"] { background-color: #3a2630; border-color: #6b4252; color: #f0d7de; }"
        "QLineEdit, QPlainTextEdit, QListWidget, QTreeWidget { background-color: #1b202b; color: #eef3fb; border: 1px solid #323a4b; border-radius: 5px; }"));

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(6, 4, 6, 6);
    root->setSpacing(4);

    root->addWidget(buildTopBar());

    tabs_ = new QTabWidget(this);
    tabs_->setFocusPolicy(Qt::NoFocus);

    keyboard_ = new TouchKeyboardWidget(this);
    connect(keyboard_, &TouchKeyboardWidget::keyEventsGenerated, session_, &SessionManager::sendKeyEvents);

    trackpad_ = new TrackpadWidget(this);
    connect(trackpad_, &TrackpadWidget::relativeMove, session_, &SessionManager::sendPointerDelta);
    connect(trackpad_, &TrackpadWidget::mouseButtonChanged, session_, &SessionManager::sendMouseButton);
    connect(trackpad_, &TrackpadWidget::mouseClick, session_, &SessionManager::sendMouseClick);
    connect(trackpad_, &TrackpadWidget::wheelScroll, session_, &SessionManager::sendWheel);

    tabs_->addTab(keyboard_, QStringLiteral("Keyboard"));
    tabs_->addTab(trackpad_, QStringLiteral("Trackpad"));
    tabs_->addTab(buildSplitTab(), QStringLiteral("Split"));
    tabs_->addTab(buildClipboardTab(), QStringLiteral("Clipboard && Macros"));
    tabs_->addTab(buildServersTab(), QStringLiteral("Servers"));

    if (session_->profiles().isEmpty() || !session_->isLoggedIn()) {
        tabs_->setCurrentIndex(4);
    }

    root->addWidget(tabs_, 1);
}

QWidget* ControlDeckWidget::buildTopBar()
{
    auto* bar = new QWidget(this);
    auto* layout = new QHBoxLayout(bar);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(3);

    statusLabel_ = new QLabel(QStringLiteral("Disconnected"), bar);
    statusLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    statusLabel_->setMinimumWidth(80);
    statusLabel_->setStyleSheet(QStringLiteral("color: #9bb0cf; font-weight: 600; padding-left: 4px;"));
    layout->addWidget(statusLabel_, 1);

    auto* fitBtn = makeTopBarButton(QStringLiteral("Fit"), bar);
    connect(fitBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->setFitMode(ViewportModel::FitMode::FitScreen);
        }
    });
    layout->addWidget(fitBtn);

    auto* fitWBtn = makeTopBarButton(QStringLiteral("Fit W"), bar);
    connect(fitWBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->setFitMode(ViewportModel::FitMode::FitWidth);
        }
    });
    layout->addWidget(fitWBtn);

    auto* oneToOneBtn = makeTopBarButton(QStringLiteral("1:1"), bar);
    connect(oneToOneBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->setFitMode(ViewportModel::FitMode::OneToOne);
        }
    });
    layout->addWidget(oneToOneBtn);

    auto* zoomOutBtn = makeTopBarButton(QStringLiteral("-"), bar);
    connect(zoomOutBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->zoomBy(0.8);
        }
    });
    layout->addWidget(zoomOutBtn);

    auto* zoomInBtn = makeTopBarButton(QStringLiteral("+"), bar);
    connect(zoomInBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->zoomBy(1.25);
        }
    });
    layout->addWidget(zoomInBtn);

    auto* resetZoomBtn = makeTopBarButton(QStringLiteral("Reset"), bar);
    connect(resetZoomBtn, &QPushButton::clicked, this, [this]() {
        if (display_ != nullptr) {
            display_->resetZoom();
        }
    });
    layout->addWidget(resetZoomBtn);

    muteButton_ = makeTopBarButton(QStringLiteral("Mute"), bar, true);
    connect(muteButton_, &QAbstractButton::toggled, session_, &SessionManager::setAudioMuted);
    layout->addWidget(muteButton_);

    auto* pasteBtn = makeTopBarButton(QStringLiteral("Paste"), bar);
    connect(pasteBtn, &QPushButton::clicked, this, [this]() {
        if (const QClipboard* cb = QGuiApplication::clipboard()) {
            const QString text = cb->text();
            if (!text.isEmpty()) {
                session_->sendClipboardText(text, true);
            }
        }
    });
    layout->addWidget(pasteBtn);

    auto* swapBtn = makeTopBarButton(QStringLiteral("Swap"), bar);
    connect(swapBtn, &QPushButton::clicked, this, &ControlDeckWidget::swapScreensRequested);
    layout->addWidget(swapBtn);

    disconnectButton_ = makeTopBarButton(QStringLiteral("Disconnect"), bar);
    disconnectButton_->setEnabled(false);
    disconnectButton_->setProperty("btnRole", QStringLiteral("danger"));
    connect(disconnectButton_, &QPushButton::clicked, session_, &SessionManager::disconnectSession);
    layout->addWidget(disconnectButton_);

    auto* exitBtn = makeTopBarButton(QStringLiteral("Exit"), bar);
    exitBtn->setProperty("btnRole", QStringLiteral("exit"));
    connect(exitBtn, &QPushButton::clicked, this, &ControlDeckWidget::quitRequested);
    layout->addWidget(exitBtn);

    return bar;
}

QWidget* ControlDeckWidget::buildSplitTab()
{
    auto* container = new QWidget(this);
    auto* layout = new QHBoxLayout(container);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(6);

    auto* padPanel = new QWidget(container);
    auto* grid = new QGridLayout(padPanel);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(4);

    auto addKey = [&](int r, int c, const QString& label, uint32_t ks, int rSpan = 1, int cSpan = 1) {
        auto* btn = makeBarButton(label, padPanel);
        btn->setProperty("splitBtn", true);
        btn->setMinimumHeight(38);
        connect(btn, &QPushButton::clicked, this, [this, ks]() {
            session_->sendKeyEvent(true, ks);
            session_->sendKeyEvent(false, ks);
        });
        grid->addWidget(btn, r, c, rSpan, cSpan);
    };
    auto addCombo = [&](int r, int c, const QString& label, bool ctrl, bool alt, bool shift, bool super, uint32_t ks, char32_t ch = 0) {
        auto* btn = makeBarButton(label, padPanel);
        btn->setProperty("splitBtn", true);
        btn->setMinimumHeight(38);
        connect(btn, &QPushButton::clicked, this, [this, ctrl, alt, shift, super, ks, ch]() {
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

    layout->addWidget(padPanel, 2);

    splitTrackpad_ = new TrackpadWidget(container, true);
    connect(splitTrackpad_, &TrackpadWidget::relativeMove, session_, &SessionManager::sendPointerDelta);
    connect(splitTrackpad_, &TrackpadWidget::mouseButtonChanged, session_, &SessionManager::sendMouseButton);
    connect(splitTrackpad_, &TrackpadWidget::mouseClick, session_, &SessionManager::sendMouseClick);
    connect(splitTrackpad_, &TrackpadWidget::wheelScroll, session_, &SessionManager::sendWheel);
    layout->addWidget(splitTrackpad_, 3);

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
    leftCol->addWidget(clipboardEdit_, 1);

    auto* clipBtns = new QHBoxLayout();
    clipBtns->setSpacing(5);
    auto* pullBtn = makeBarButton(QStringLiteral("Pull OS"), container);
    pullBtn->setMinimumHeight(34);
    connect(pullBtn, &QPushButton::clicked, this, [this]() {
        if (const QClipboard* cb = QGuiApplication::clipboard()) {
            clipboardEdit_->setPlainText(cb->text());
        }
    });
    clipBtns->addWidget(pullBtn);

    auto* sendBtn = makeBarButton(QStringLiteral("Send"), container);
    sendBtn->setMinimumHeight(34);
    connect(sendBtn, &QPushButton::clicked, this, [this]() {
        session_->sendClipboardText(clipboardEdit_->toPlainText(), false);
    });
    clipBtns->addWidget(sendBtn);

    auto* sendPasteBtn = makeBarButton(QStringLiteral("Send && Paste"), container);
    sendPasteBtn->setMinimumHeight(34);
    connect(sendPasteBtn, &QPushButton::clicked, this, [this]() {
        session_->sendClipboardText(clipboardEdit_->toPlainText(), true);
    });
    clipBtns->addWidget(sendPasteBtn);

    auto* typeBtn = makeBarButton(QStringLiteral("Type Keys"), container);
    typeBtn->setMinimumHeight(34);
    connect(typeBtn, &QPushButton::clicked, this, [this]() {
        session_->typeClipboardAsKeys(clipboardEdit_->toPlainText());
    });
    clipBtns->addWidget(typeBtn);
    leftCol->addLayout(clipBtns);
    layout->addLayout(leftCol, 3);

    auto* macroBox = new QWidget(container);
    auto* macroGrid = new QGridLayout(macroBox);
    macroGrid->setContentsMargins(0, 0, 0, 0);
    macroGrid->setSpacing(6);

    auto addMacro = [&](int r, int c, const QString& label, bool ctrl, bool alt, bool shift, bool super, uint32_t ks, char32_t ch = 0) {
        auto* btn = makeBarButton(label, macroBox);
        btn->setMinimumHeight(40);
        connect(btn, &QPushButton::clicked, this, [this, ctrl, alt, shift, super, ks, ch]() {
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

    layout->addWidget(macroBox, 2);
    return container;
}

QWidget* ControlDeckWidget::buildServersTab()
{
    auto* splitter = new QSplitter(Qt::Horizontal, this);

    auto* leftPane = new QWidget(splitter);
    auto* leftLayout = new QVBoxLayout(leftPane);
    leftLayout->setContentsMargins(4, 4, 4, 4);
    leftLayout->setSpacing(4);

    serverList_ = new QListWidget(leftPane);
    connect(serverList_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem*) {
        promptLoginForSelectedServer();
    });
    leftLayout->addWidget(serverList_, 1);

    auto* srvBtns = new QHBoxLayout();
    auto* addBtn = makeBarButton(QStringLiteral("Add"), leftPane);
    addBtn->setMinimumHeight(36);
    addBtn->setProperty("btnRole", QStringLiteral("accent"));
    connect(addBtn, &QPushButton::clicked, this, [this]() { promptAddOrEditServer(nullptr); });
    srvBtns->addWidget(addBtn);

    auto* editBtn = makeBarButton(QStringLiteral("Edit"), leftPane);
    editBtn->setMinimumHeight(36);
    connect(editBtn, &QPushButton::clicked, this, [this]() {
        const int row = serverList_->currentRow();
        if (row >= 0 && row < session_->profiles().size()) {
            const ServerProfile p = session_->profiles().at(row);
            promptAddOrEditServer(&p);
        }
    });
    srvBtns->addWidget(editBtn);

    auto* delBtn = makeBarButton(QStringLiteral("Delete"), leftPane);
    delBtn->setMinimumHeight(36);
    connect(delBtn, &QPushButton::clicked, this, [this]() {
        const int row = serverList_->currentRow();
        if (row >= 0 && row < session_->profiles().size()) {
            session_->removeProfile(session_->profiles().at(row).id);
        }
    });
    srvBtns->addWidget(delBtn);

    auto* signInBtn = makeBarButton(QStringLiteral("Sign In"), leftPane);
    signInBtn->setMinimumHeight(36);
    connect(signInBtn, &QPushButton::clicked, this, &ControlDeckWidget::promptLoginForSelectedServer);
    srvBtns->addWidget(signInBtn);

    leftLayout->addLayout(srvBtns);
    splitter->addWidget(leftPane);

    auto* rightPane = new QWidget(splitter);
    auto* rightLayout = new QVBoxLayout(rightPane);
    rightLayout->setContentsMargins(4, 4, 4, 4);
    rightLayout->setSpacing(4);

    auto* searchRow = new QHBoxLayout();
    treeSearchEdit_ = new QLineEdit(rightPane);
    treeSearchEdit_->setMinimumHeight(34);
    treeSearchEdit_->setPlaceholderText(QStringLiteral("Search connections..."));
    connect(treeSearchEdit_, &QLineEdit::textChanged, this, &ControlDeckWidget::filterConnectionTree);
    searchRow->addWidget(treeSearchEdit_, 1);

    auto* refreshBtn = makeBarButton(QStringLiteral("Refresh"), rightPane);
    refreshBtn->setMinimumHeight(36);
    connect(refreshBtn, &QPushButton::clicked, session_, &SessionManager::refreshConnectionTrees);
    searchRow->addWidget(refreshBtn);

    auto* connectBtn = makeBarButton(QStringLiteral("Connect"), rightPane);
    connectBtn->setMinimumHeight(36);
    connectBtn->setProperty("btnRole", QStringLiteral("accent"));
    connect(connectBtn, &QPushButton::clicked, this, &ControlDeckWidget::connectSelectedItem);
    searchRow->addWidget(connectBtn);
    rightLayout->addLayout(searchRow);

    connectionTree_ = new QTreeWidget(rightPane);
    connectionTree_->setHeaderLabels({QStringLiteral("Connection"), QStringLiteral("Protocol"), QStringLiteral("Active")});
    connectionTree_->header()->setStretchLastSection(false);
    connectionTree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    connectionTree_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    connectionTree_->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    connectionTree_->setSelectionMode(QAbstractItemView::SingleSelection);
    connect(connectionTree_, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem*, int) {
        connectSelectedItem();
    });
    rightLayout->addWidget(connectionTree_, 1);

    splitter->addWidget(rightPane);
    splitter->setStretchFactor(0, 2);
    splitter->setStretchFactor(1, 3);
    return splitter;
}

void ControlDeckWidget::refreshServerList()
{
    if (serverList_ == nullptr) {
        return;
    }
    const int prevRow = serverList_->currentRow();
    serverList_->clear();
    for (const ServerProfile& profile : session_->profiles()) {
        const QString title = profile.name.isEmpty() ? profile.baseUrl : profile.name;
        const QString label = QStringLiteral("%1  (%2)").arg(title, profile.baseUrl);
        serverList_->addItem(label);
    }
    if (serverList_->count() > 0) {
        serverList_->setCurrentRow(std::clamp(prevRow, 0, serverList_->count() - 1));
    }
}

void ControlDeckWidget::populateConnectionTree(const QVector<ConnectionGroupNode>& trees)
{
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

void ControlDeckWidget::connectSelectedItem()
{
    QTreeWidgetItem* item = connectionTree_->currentItem();
    if (item == nullptr) {
        return;
    }
    const int idx = item->data(0, Qt::UserRole).toInt();
    if (idx < 0 || idx >= loadedConnections_.size()) {
        return;
    }

    QSize pxSize(1280, 720);
    int dpi = 96;
    if (screenInfoProvider_) {
        const auto info = screenInfoProvider_();
        pxSize = info.first;
        dpi = info.second;
    }
    session_->connectToConnection(loadedConnections_.at(idx), pxSize, dpi);
}

void ControlDeckWidget::promptAddOrEditServer(const ServerProfile* existing)
{
    QDialog dlg(this);
    dlg.setWindowTitle(existing != nullptr ? QStringLiteral("Edit Guacamole Server") : QStringLiteral("Add Guacamole Server"));
    dlg.setMinimumWidth(420);
    auto* form = new QFormLayout(&dlg);

    auto* nameEdit = new QLineEdit(existing != nullptr ? existing->name : QString(), &dlg);
    nameEdit->setMinimumHeight(34);
    auto* urlEdit = new QLineEdit(existing != nullptr ? existing->baseUrl : QString(), &dlg);
    urlEdit->setMinimumHeight(34);
    urlEdit->setPlaceholderText(QStringLiteral("https://guac.example/guacamole"));
    auto* userEdit = new QLineEdit(existing != nullptr ? existing->username : QString(), &dlg);
    userEdit->setMinimumHeight(34);

    form->addRow(QStringLiteral("Name:"), nameEdit);
    form->addRow(QStringLiteral("Server URL:"), urlEdit);
    form->addRow(QStringLiteral("Username:"), userEdit);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(buttons);

    if (dlg.exec() != QDialog::Accepted) {
        return;
    }

    const QString rawUrl = urlEdit->text().trimmed();
    if (rawUrl.isEmpty()) {
        return;
    }

    ServerProfile profile;
    profile.id = (existing != nullptr)
        ? existing->id
        : QUuid::createUuid().toString(QUuid::WithoutBraces);
    profile.name = nameEdit->text().trimmed();
    profile.baseUrl = rawUrl;
    profile.username = userEdit->text().trimmed();
    profile.rememberPassword = false;
    profile.createdAtMs = (existing != nullptr)
        ? existing->createdAtMs
        : QDateTime::currentMSecsSinceEpoch();

    session_->addOrUpdateProfile(profile);
}

void ControlDeckWidget::promptLoginForSelectedServer()
{
    const int row = serverList_->currentRow();
    if (row < 0 || row >= session_->profiles().size()) {
        return;
    }
    ServerProfile profile = session_->profiles().at(row);

    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Sign In — %1").arg(profile.name.isEmpty() ? profile.baseUrl : profile.name));
    dlg.setMinimumWidth(420);
    auto* form = new QFormLayout(&dlg);

    auto* userEdit = new QLineEdit(profile.username, &dlg);
    userEdit->setMinimumHeight(34);
    auto* passEdit = new QLineEdit(&dlg);
    passEdit->setMinimumHeight(34);
    passEdit->setEchoMode(QLineEdit::Password);

    form->addRow(QStringLiteral("Username:"), userEdit);
    form->addRow(QStringLiteral("Password:"), passEdit);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    form->addRow(buttons);

    if (dlg.exec() != QDialog::Accepted) {
        return;
    }

    profile.username = userEdit->text().trimmed();
    session_->addOrUpdateProfile(profile);

    lastLoginProfileId_ = profile.id;
    lastLoginPassword_ = passEdit->text();
    pendingLoginFields_ = {
        {QStringLiteral("username"), profile.username},
        {QStringLiteral("password"), lastLoginPassword_},
    };
    session_->probeAndLogin(profile, lastLoginPassword_);
}

void ControlDeckWidget::promptAdditionalCredentials(
    const QString& baseUrl,
    const QVector<AuthField>& fields,
    const QString& message)
{
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Additional Credentials Required"));
    dlg.setMinimumWidth(420);
    auto* layout = new QVBoxLayout(&dlg);

    if (!message.isEmpty()) {
        auto* msgLbl = new QLabel(message, &dlg);
        msgLbl->setWordWrap(true);
        layout->addWidget(msgLbl);
    }

    auto* form = new QFormLayout();
    QMap<QString, QLineEdit*> inputs;
    for (const AuthField& field : fields) {
        if (field.extra.contains(QStringLiteral("secret"))) {
            const QString secret = field.extra.value(QStringLiteral("secret")).toString();
            auto* secretLbl = new QLineEdit(secret, &dlg);
            secretLbl->setMinimumHeight(34);
            secretLbl->setReadOnly(true);
            form->addRow(QStringLiteral("TOTP Enrolment Secret:"), secretLbl);
        }

        auto* edit = new QLineEdit(&dlg);
        edit->setMinimumHeight(34);
        if (field.type == QLatin1String("PASSWORD") || field.name.contains(QLatin1String("password"), Qt::CaseInsensitive)) {
            edit->setEchoMode(QLineEdit::Password);
        }
        if (pendingLoginFields_.contains(field.name) && field.type != QLatin1String("GUAC_TOTP_CODE")) {
            edit->setText(pendingLoginFields_.value(field.name));
        }
        form->addRow(field.name + QLatin1Char(':'), edit);
        inputs.insert(field.name, edit);
    }
    layout->addLayout(form);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);

    if (dlg.exec() != QDialog::Accepted) {
        return;
    }

    for (auto it = inputs.cbegin(); it != inputs.cend(); ++it) {
        pendingLoginFields_.insert(it.key(), it.value()->text());
    }
    session_->submitExtraAuthFields(baseUrl, pendingLoginFields_);
}

void ControlDeckWidget::promptTrustCertificate(
    const QString& hostKey,
    const QString& fingerprint,
    const QSslCertificate&,
    bool isMismatch)
{
    QMessageBox box(this);
    box.setWindowTitle(QStringLiteral("TLS Certificate Verification"));
    box.setIcon(isMismatch ? QMessageBox::Critical : QMessageBox::Warning);

    const QString headline = isMismatch
        ? QStringLiteral("WARNING: The certificate presented by %1 does NOT match your previously pinned certificate!").arg(hostKey)
        : QStringLiteral("The certificate presented by %1 is not trusted by the system CA store.").arg(hostKey);
    box.setText(headline);
    box.setInformativeText(QStringLiteral("SHA-256 Fingerprint:\n%1").arg(fingerprint));

    auto* trustBtn = box.addButton(QStringLiteral("Trust Certificate"), QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.exec();

    if (box.clickedButton() == trustBtn) {
        session_->trustCertificate(hostKey, fingerprint);
        for (const ServerProfile& p : session_->profiles()) {
            if (p.id == lastLoginProfileId_) {
                session_->probeAndLogin(p, lastLoginPassword_);
                break;
            }
        }
    }
}

void ControlDeckWidget::promptRequiredParameters(const QStringList& names)
{
    QDialog dlg(this);
    dlg.setWindowTitle(QStringLiteral("Connection Credentials Required"));
    dlg.setMinimumWidth(420);
    auto* form = new QFormLayout(&dlg);
    QMap<QString, QLineEdit*> edits;

    for (const QString& name : names) {
        auto* edit = new QLineEdit(&dlg);
        edit->setMinimumHeight(34);
        if (name.contains(QLatin1String("password"), Qt::CaseInsensitive)) {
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
