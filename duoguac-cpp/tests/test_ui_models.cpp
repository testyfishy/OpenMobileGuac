#include "session/GuacDisplay.h"
#include "ui/ControlDeckWidget.h"
#include "ui/DualScreenManager.h"
#include "ui/HapticFeedback.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/SessionManager.h"
#include "ui/TouchKeyboardWidget.h"
#include "ui/TrackpadWidget.h"
#include "ui/ViewportModel.h"

#include <QApplication>
#include <QLineEdit>
#include <QPointingDevice>
#include <QPushButton>
#include <QScroller>
#include <QScrollerProperties>
#include <QSignalSpy>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTreeWidget>
#include <QtTest/QTest>

using namespace duoguac;

class TestUiModels : public QObject {
    Q_OBJECT

private slots:
    void viewportFitZoomPanAndEnsureVisible()
    {
        ViewportModel vm;
        vm.setRemoteSize(QSize(1920, 1080));
        vm.setViewportSize(QSizeF(960.0, 1080.0));
        vm.setFitMode(ViewportModel::FitMode::FitScreen);

        QCOMPARE(vm.baseScale(), 0.5);
        QCOMPARE(vm.contentRect(), QRectF(0.0, 270.0, 960.0, 540.0));

        vm.setFitMode(ViewportModel::FitMode::OneToOne);
        QCOMPARE(vm.baseScale(), 1.0);
        QCOMPARE(vm.effectiveScale(), 1.0);

        const QPointF anchor(480.0, 540.0);
        const QPointF beforeRemote = vm.screenToRemote(anchor);
        vm.zoomAt(anchor, 2.0);
        QCOMPARE(vm.zoom(), 2.0);
        const QPointF afterRemote = vm.screenToRemote(anchor);
        QVERIFY(qAbs(afterRemote.x() - beforeRemote.x()) < 1.0);
        QVERIFY(qAbs(afterRemote.y() - beforeRemote.y()) < 1.0);

        vm.panBy(QPointF(5000.0, 5000.0));
        QCOMPARE(vm.panOffset(), QPointF(0.0, 0.0));

        vm.ensureVisible(QPointF(1900.0, 1060.0));
        const QPointF visibleScreen = vm.remoteToScreen(QPointF(1900.0, 1060.0));
        QVERIFY(visibleScreen.x() <= 960.0);
        QVERIFY(visibleScreen.y() <= 1080.0);
    }

    void assignsTopAndBottomScreens()
    {
        QCOMPARE(
            DualScreenManager::assignScreens({}),
            (DualScreenManager::ScreenAssignment{-1, -1}));

        const auto single = DualScreenManager::assignScreens({QRect(0, 0, 1280, 720)});
        QCOMPARE(single, (DualScreenManager::ScreenAssignment{0, -1}));
        QVERIFY(!single.isDualScreen());

        const auto ordered = DualScreenManager::assignScreens({
            QRect(0, 0, 1080, 1920),
            QRect(0, 1920, 1080, 1920),
        });
        QCOMPARE(ordered, (DualScreenManager::ScreenAssignment{0, 1}));
        QVERIFY(ordered.isDualScreen());

        const auto reversed = DualScreenManager::assignScreens({
            QRect(0, 720, 1280, 480),
            QRect(0, 0, 1280, 720),
        });
        QCOMPARE(reversed, (DualScreenManager::ScreenAssignment{1, 0}));

        const auto swapped = DualScreenManager::assignScreens(
            {
                QRect(0, 720, 1280, 480),
                QRect(0, 0, 1280, 720),
            },
            true);
        QCOMPARE(swapped, (DualScreenManager::ScreenAssignment{0, 1}));
    }

    void touchKeyboardStickyModifiersAndChords()
    {
        TouchKeyboardWidget kb;
        QSignalSpy spy(&kb, &TouchKeyboardWidget::keyEventsGenerated);

        kb.tapModifier(TouchKeyboardWidget::Modifier::Shift);
        QCOMPARE(kb.modifierState(TouchKeyboardWidget::Modifier::Shift), TouchKeyboardWidget::ModState::Once);
        QCOMPARE(spy.count(), 0);

        const auto shiftedOne = kb.pressCharKey(U'1');
        QCOMPARE(
            shiftedOne,
            (QVector<KeyEvent>{
                {true, keysym::ShiftL},
                {true, 0x21},
                {false, 0x21},
                {false, keysym::ShiftL},
            }));
        QCOMPARE(kb.modifierState(TouchKeyboardWidget::Modifier::Shift), TouchKeyboardWidget::ModState::Off);

        kb.tapModifier(TouchKeyboardWidget::Modifier::Ctrl);
        const auto ctrlT = kb.pressCharKey(U't');
        QCOMPARE(
            ctrlT,
            (QVector<KeyEvent>{
                {true, keysym::ControlL},
                {true, 0x74},
                {false, 0x74},
                {false, keysym::ControlL},
            }));

        spy.clear();
        kb.tapModifier(TouchKeyboardWidget::Modifier::Ctrl); // Once
        kb.tapModifier(TouchKeyboardWidget::Modifier::Ctrl); // Locked
        QCOMPARE(kb.modifierState(TouchKeyboardWidget::Modifier::Ctrl), TouchKeyboardWidget::ModState::Locked);
        QCOMPARE(spy.count(), 1);

        const auto lockedC = kb.pressCharKey(U'c');
        QCOMPARE(lockedC, (QVector<KeyEvent>{{true, 0x63}, {false, 0x63}}));
        QCOMPARE(kb.modifierState(TouchKeyboardWidget::Modifier::Ctrl), TouchKeyboardWidget::ModState::Locked);

        spy.clear();
        kb.releaseLockedModifiers();
        QCOMPARE(kb.modifierState(TouchKeyboardWidget::Modifier::Ctrl), TouchKeyboardWidget::ModState::Off);
        QCOMPARE(spy.count(), 1);
    }

    void trackpadSensitivityAndDragLock()
    {
        TrackpadWidget pad;
        QSignalSpy btnSpy(&pad, &TrackpadWidget::mouseButtonChanged);

        pad.setSensitivity(2.0);
        QCOMPARE(pad.sensitivity(), 2.0);
        QCOMPARE(pad.scaleRelativeDelta(QPointF(0.0, 0.0)), QPointF(0.0, 0.0));
        QVERIFY(pad.scaleRelativeDelta(QPointF(3.0, 4.0)).x() > 6.0);

        pad.setDragLocked(true);
        QVERIFY(pad.isDragLocked());
        QCOMPARE(btnSpy.count(), 1);
        QCOMPARE(btnSpy.at(0).at(0).toInt(), 1);
        QCOMPARE(btnSpy.at(0).at(1).toBool(), true);

        pad.setDragLocked(false);
        QVERIFY(!pad.isDragLocked());
        QCOMPARE(btnSpy.count(), 2);
        QCOMPARE(btnSpy.at(1).at(1).toBool(), false);
    }

    void compactTrackpadAndTabSelection()
    {
        TrackpadWidget compactPad(nullptr, true);
        QCOMPARE(compactPad.sensitivity(), 1.4);
        compactPad.setSensitivity(2.2);
        QCOMPARE(compactPad.sensitivity(), 2.2);
        compactPad.setDragLocked(true);
        QVERIFY(compactPad.isDragLocked());

        QStandardPaths::setTestModeEnabled(true);
        SessionManager session;
        ControlDeckWidget deck(&session, nullptr);
        auto* tabs = deck.findChild<QTabWidget*>();
        QVERIFY(tabs != nullptr);

        deck.selectTabByName(QStringLiteral("keyboard"));
        QCOMPARE(tabs->currentIndex(), 0);
        deck.selectTabByName(QStringLiteral("TrackPad"));
        QCOMPARE(tabs->currentIndex(), 1);
        deck.selectTabByName(QStringLiteral("SPLIT"));
        QCOMPARE(tabs->currentIndex(), 2);
        deck.selectTabByName(QStringLiteral("clipboard"));
        QCOMPARE(tabs->currentIndex(), 3);
        deck.selectTabByName(QStringLiteral("Macros"));
        QCOMPARE(tabs->currentIndex(), 3);
        deck.selectTabByName(QStringLiteral("Servers"));
        QCOMPARE(tabs->currentIndex(), 4);
        deck.selectTabByName(QStringLiteral("nonexistent"));
        QCOMPARE(tabs->currentIndex(), 4);
    }

    void compactTouchKeyboardAndCustomSplitPanes()
    {
        TouchKeyboardWidget compactKb(nullptr, true);
        QVERIFY(!compactKb.isSymbolsActive());
        QVERIFY(!compactKb.isFnActive());

        compactKb.setSymbolsActive(true);
        QVERIFY(compactKb.isSymbolsActive());
        QVERIFY(!compactKb.isFnActive());

        // Enabling Fn automatically turns off 123 symbols mode.
        compactKb.setFnActive(true);
        QVERIFY(compactKb.isFnActive());
        QVERIFY(!compactKb.isSymbolsActive());

        compactKb.tapModifier(TouchKeyboardWidget::Modifier::Shift);
        const auto shiftedQ = compactKb.pressCharKey(U'q');
        QCOMPARE(
            shiftedQ,
            (QVector<KeyEvent>{
                {true, keysym::ShiftL},
                {true, 0x51},
                {false, 0x51},
                {false, keysym::ShiftL},
            }));

        QVERIFY(ControlDeckWidget::parseSplitPaneKind(QStringLiteral("keyboard"))
            == ControlDeckWidget::SplitPaneKind::Keyboard);
        QVERIFY(ControlDeckWidget::parseSplitPaneKind(QStringLiteral("TrackPad"))
            == ControlDeckWidget::SplitPaneKind::Trackpad);
        QVERIFY(ControlDeckWidget::parseSplitPaneKind(QStringLiteral("macros"))
            == ControlDeckWidget::SplitPaneKind::Macros);
        QVERIFY(ControlDeckWidget::parseSplitPaneKind(QStringLiteral("CLIPBOARD"))
            == ControlDeckWidget::SplitPaneKind::Clipboard);
        QVERIFY(!ControlDeckWidget::parseSplitPaneKind(QStringLiteral("invalid")).has_value());

        QStandardPaths::setTestModeEnabled(true);
        SessionManager session;
        ControlDeckWidget deck(&session, nullptr);
        deck.setSplitPanes(
            ControlDeckWidget::SplitPaneKind::Trackpad,
            ControlDeckWidget::SplitPaneKind::Macros);
        QCOMPARE(deck.leftSplitPane(), ControlDeckWidget::SplitPaneKind::Trackpad);
        QCOMPARE(deck.rightSplitPane(), ControlDeckWidget::SplitPaneKind::Macros);

        deck.setSplitPanes(
            ControlDeckWidget::SplitPaneKind::Clipboard,
            ControlDeckWidget::SplitPaneKind::Keyboard);
        QCOMPARE(deck.leftSplitPane(), ControlDeckWidget::SplitPaneKind::Clipboard);
        QCOMPARE(deck.rightSplitPane(), ControlDeckWidget::SplitPaneKind::Keyboard);
    }

    void oskRelocationDecisionAndSimplifiedServersTab()
    {
        // Guard against initial zero/unseen window height before KWin places window.
        QVERIFY(!DualScreenManager::shouldRelocateControlsForOsk(false, false, 100, 600, false, false));
        QVERIFY(DualScreenManager::shouldRelocateControlsForOsk(true, false, 550, 600, true, false));
        QVERIFY(DualScreenManager::shouldRelocateControlsForOsk(false, true, 550, 600, true, false));
        // Geometry shrink hysteresis (< 55% enters, stays until >= 65%).
        QVERIFY(DualScreenManager::shouldRelocateControlsForOsk(false, false, 200, 600, true, false));
        QVERIFY(DualScreenManager::shouldRelocateControlsForOsk(false, false, 360, 600, true, true));
        QVERIFY(!DualScreenManager::shouldRelocateControlsForOsk(false, false, 550, 600, true, true));

        QStandardPaths::setTestModeEnabled(true);
        SessionManager session;
        ControlDeckWidget deck(&session, nullptr);

        auto* addrEdit = deck.findChild<QLineEdit*>(QStringLiteral("serverAddressEdit"));
        auto* bodyStack = deck.findChild<QStackedWidget*>(QStringLiteral("serverBodyStack"));
        QVERIFY(addrEdit != nullptr);
        QVERIFY(bodyStack != nullptr);
        QCOMPARE(bodyStack->currentIndex(), 0);

        ServerProfile srv;
        srv.id = QStringLiteral("ui-srv-1");
        srv.name = QStringLiteral("100.64.1.2:8080");
        srv.baseUrl = QStringLiteral("http://100.64.1.2:8080/guacamole/");
        srv.username = QStringLiteral("duo");
        emit session.serverCredentialsRequired(srv, srv.baseUrl, {});
        QCOMPARE(bodyStack->currentIndex(), 1);

        auto* loginUser = deck.findChild<QLineEdit*>(QStringLiteral("loginUserEdit"));
        QVERIFY(loginUser != nullptr);
        QCOMPARE(loginUser->text(), QStringLiteral("duo"));

        // LocalKeySink intercepts TouchKeyboardWidget events when installed.
        QVector<KeyEvent> captured;
        deck.setLocalKeySink([&captured](const QVector<KeyEvent>& evs) {
            captured = evs;
            return true;
        });
        auto* kb = deck.findChild<TouchKeyboardWidget*>();
        QVERIFY(kb != nullptr);
        const QVector<KeyEvent> k = kb->pressCharKey(U'a');
        emit kb->keyEventsGenerated(k);
        QCOMPARE(captured, k);
    }

    void gboardLayersHapticsTouchScrollDoubleTapAndPromptSafety()
    {
        QStandardPaths::setTestModeEnabled(true);

        // HapticFeedback safely degrades to offscreen no-op.
        HapticFeedback::instance().trigger(HapticStrength::Medium);
        QVERIFY(!HapticFeedback::instance().isAvailable());

        // Gboard layers: Letters -> Symbols (?123) -> Extended Symbols (=\<) -> Letters -> Fn
        TouchKeyboardWidget kb(nullptr, false);
        QVERIFY(!kb.isSymbolsActive());
        QVERIFY(!kb.isExtendedSymbolsActive());
        QVERIFY(!kb.isFnActive());
        kb.setSymbolsActive(true);
        QVERIFY(kb.isSymbolsActive());
        QVERIFY(!kb.isExtendedSymbolsActive());
        kb.setExtendedSymbolsActive(true);
        QVERIFY(kb.isSymbolsActive());
        QVERIFY(kb.isExtendedSymbolsActive());
        kb.setSymbolsActive(false);
        QVERIFY(!kb.isSymbolsActive());
        QVERIFY(!kb.isExtendedSymbolsActive());

        // Literal character keys (e.g. ?123 digits / long-press alternates) bypass Shift on unshifted chars.
        kb.tapModifier(TouchKeyboardWidget::Modifier::Shift);
        const QVector<KeyEvent> litOne = kb.pressCharKey(U'1', false);
        QCOMPARE(litOne, (QVector<KeyEvent>{{true, U'1'}, {false, U'1'}}));

        kb.tapModifier(TouchKeyboardWidget::Modifier::Shift);
        kb.tapModifier(TouchKeyboardWidget::Modifier::Shift);
        QCOMPARE(kb.modifierState(TouchKeyboardWidget::Modifier::Shift), TouchKeyboardWidget::ModState::Locked);
        const QVector<KeyEvent> lockedOne = kb.pressCharKey(U'1', false);
        QCOMPARE(lockedOne, (QVector<KeyEvent>{{true, U'1'}, {false, U'1'}}));
        kb.tapModifier(TouchKeyboardWidget::Modifier::Shift);

        const QVector<KeyEvent> literalAt = kb.pressCharKey(U'@', false);
        QCOMPARE(
            literalAt,
            (QVector<KeyEvent>{
                {true, keysym::ShiftL},
                {true, U'@'},
                {false, U'@'},
                {false, keysym::ShiftL},
            }));

        // Starting a 2-finger pinch on RemoteDisplayWidget releases any held mouse button.
        GuacDisplay disp;
        disp.resizeLayer(0, 800, 600);
        disp.flush(1);
        RemoteDisplayWidget canvas;
        canvas.setDisplay(&disp);
        canvas.resize(800, 600);
        canvas.show();
        QSignalSpy mouseSpy(&canvas, &RemoteDisplayWidget::mouseInput);
        QTest::mousePress(&canvas, Qt::LeftButton, Qt::NoModifier, QPoint(100, 100));
        QCOMPARE(mouseSpy.count(), 1);
        QCOMPARE(mouseSpy.last().at(2).toInt(), 1);
        QPointingDevice* touchDev = QTest::createTouchDevice();
        QTest::touchEvent(&canvas, touchDev).press(0, QPoint(90, 90)).press(1, QPoint(130, 130)).commit();
        QVERIFY(mouseSpy.count() >= 2);
        QCOMPARE(mouseSpy.last().at(2).toInt(), 0);

        // Device list has kinetic touch QScroller attached with crisp delay and double-tap connect.
        {
            SessionManager session;
            ControlDeckWidget deck(&session, nullptr);
            auto* tree = deck.findChild<QTreeWidget*>(QStringLiteral("connectionTree"));
            QVERIFY(tree != nullptr);
            QVERIFY(QScroller::hasScroller(tree->viewport()));
            const QScroller* scroller = QScroller::scroller(tree->viewport());
            QVERIFY(scroller != nullptr);
            QVERIFY(
                scroller->scrollerProperties().scrollMetric(QScrollerProperties::MousePressEventDelay).toReal() <= 0.1);

            ConnectionGroupNode root;
            root.dataSource = QStringLiteral("postgresql");
            root.identifier = QStringLiteral("ROOT");
            root.name = QStringLiteral("ROOT");
            ConnectionNode dev;
            dev.dataSource = QStringLiteral("postgresql");
            dev.identifier = QStringLiteral("99");
            dev.name = QStringLiteral("TouchTap Box");
            dev.protocol = QStringLiteral("rdp");
            root.childConnections.append(dev);
            emit session.connectionTreesReady({root}, {});

            QCOMPARE(tree->topLevelItemCount(), 1);
            QTreeWidgetItem* item = tree->topLevelItem(0);
            QVERIFY(item != nullptr);

            QSignalSpy stateSpy(&session, &SessionManager::connectionStateChanged);
            emit tree->itemClicked(item, 0);
            QCOMPARE(stateSpy.count(), 0);
            emit tree->itemClicked(item, 0);
            QCOMPARE(stateSpy.count(), 1);
        }

        // Regression test: submitting/cancelling top passcode prompt must NEVER segfault.
        SessionManager promptSession;
        DualScreenManager::Options opts;
        opts.forceSingleScreen = true;
        DualScreenManager manager(&promptSession, opts);
        manager.show();

        emit promptSession.connectionParametersRequired({QStringLiteral("password")});
        QCoreApplication::processEvents();

        const QWidgetList topLevels = QApplication::topLevelWidgets();
        QPushButton* cancelBtn = nullptr;
        TouchKeyboardWidget* mgrKb = nullptr;
        QLineEdit* promptInput = nullptr;
        for (QWidget* w : topLevels) {
            if (w->findChild<QPushButton*>(QStringLiteral("topPromptConnectButton")) == nullptr) {
                continue;
            }
            cancelBtn = w->findChild<QPushButton*>(QStringLiteral("topPromptCancelButton"));
            if (auto* deckWidget = w->findChild<ControlDeckWidget*>()) {
                mgrKb = deckWidget->findChild<TouchKeyboardWidget*>();
            }
            for (QLineEdit* le : w->findChildren<QLineEdit*>()) {
                if (le->minimumHeight() == 50) {
                    promptInput = le;
                    break;
                }
            }
            break;
        }
        QVERIFY(cancelBtn != nullptr);
        QVERIFY(mgrKb != nullptr);
        QVERIFY(promptInput != nullptr);

        // Typing via TouchKeyboardWidget + Return exercises submitDevicePasscodePrompt() -> hide -> sendRequiredParameters.
        mgrKb->pressCharKey(U'p');
        QCOMPARE(promptInput->text(), QStringLiteral("p"));
        mgrKb->pressNamedKey(keysym::Return);
        QCoreApplication::processEvents();

        // Trigger prompt again and click Cancel (exercises cancelDevicePasscodePrompt()).
        emit promptSession.connectionParametersRequired({QStringLiteral("password")});
        QCoreApplication::processEvents();
        QPushButton* cancelBtn2 = nullptr;
        for (QWidget* w : QApplication::topLevelWidgets()) {
            if (auto* btn = w->findChild<QPushButton*>(QStringLiteral("topPromptCancelButton"))) {
                cancelBtn2 = btn;
                break;
            }
        }
        QVERIFY(cancelBtn2 != nullptr);
        cancelBtn2->click();
        QCoreApplication::processEvents();
    }
};

QTEST_MAIN(TestUiModels)
#include "test_ui_models.moc"
