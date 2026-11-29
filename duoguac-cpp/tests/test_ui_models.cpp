#include "session/GuacDisplay.h"
#include "ui/ControlDeckWidget.h"
#include "ui/DualScreenManager.h"
#include "ui/HapticFeedback.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/SessionManager.h"
#include "ui/TouchKeyboardWidget.h"
#include "ui/TrackpadWidget.h"
#include "ui/ViewportModel.h"
#include "ui/VisualToggleCard.h"
#include "ui/VoiceDictator.h"

#include <QApplication>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QPointingDevice>
#include <QPushButton>
#include <QScroller>
#include <QScrollerProperties>
#include <QSignalSpy>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QtEndian>
#include <QtTest/QTest>

#include <cstring>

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

    void trackpadVisualSettingsAndSettingsPaneNavigation()
    {
        QStandardPaths::setTestModeEnabled(true);

        // Trackpad defaults: decluttered (speed bar and scroll buttons hidden by default).
        TrackpadWidget pad;
        QVERIFY(!pad.isSpeedBarVisible());
        QVERIFY(!pad.areScrollButtonsVisible());

        QSignalSpy clickSpy(&pad, &TrackpadWidget::mouseClick);
        QSignalSpy wheelSpy(&pad, &TrackpadWidget::wheelScroll);

        // Gestures enabled by default.
        pad.triggerTapGesture(1);
        pad.triggerTapGesture(2);
        QCOMPARE(clickSpy.count(), 2);
        QCOMPARE(clickSpy.at(0).at(0).toInt(), 1);
        QCOMPARE(clickSpy.at(1).at(0).toInt(), 4);

        pad.triggerScrollDelta(30.0);
        QCOMPARE(wheelSpy.count(), 1);
        QCOMPARE(wheelSpy.at(0).at(0).toInt(), 1);

        // Disable gestures, disable acceleration, enable natural scroll, show aux bars.
        TrackpadSettings st = pad.settings();
        st.sensitivity = 2.0;
        st.pointerAcceleration = false;
        st.tapToLeftClick = false;
        st.twoFingerRightClick = false;
        st.twoFingerScroll = false;
        st.showSpeedBar = true;
        st.showScrollButtons = true;
        pad.applySettings(st);

        QVERIFY(pad.isSpeedBarVisible());
        QVERIFY(pad.areScrollButtonsVisible());
        // Without acceleration, scaling is strictly linear (delta * sensitivity).
        QCOMPARE(pad.scaleRelativeDelta(QPointF(10.0, -5.0)), QPointF(20.0, -10.0));

        clickSpy.clear();
        wheelSpy.clear();
        pad.triggerTapGesture(1);
        pad.triggerTapGesture(2);
        pad.triggerScrollDelta(40.0);
        QCOMPARE(clickSpy.count(), 0);
        QCOMPARE(wheelSpy.count(), 0);

        // Natural scroll inverts scroll direction.
        st.twoFingerScroll = true;
        st.naturalScroll = true;
        pad.applySettings(st);
        pad.triggerScrollDelta(35.0);
        QCOMPARE(wheelSpy.count(), 1);
        QCOMPARE(wheelSpy.at(0).at(0).toInt(), -1);

        // Settings pane navigation & VisualToggleCard live sync into ControlDeckWidget.
        SessionManager session;
        ControlDeckWidget deck(&session, nullptr);
        QVERIFY(!deck.isSettingsOpen());

        deck.selectTabByName(QStringLiteral("devices"));
        auto* tabs = deck.findChild<QTabWidget*>();
        QVERIFY(tabs != nullptr);
        QCOMPARE(tabs->currentIndex(), 4);
        QCOMPARE(tabs->tabText(4), QStringLiteral("Devices"));

        deck.selectTabByName(QStringLiteral("settings:trackpad"));
        QVERIFY(deck.isSettingsOpen());

        auto* showSpeedToggle = deck.findChild<VisualToggleCard*>(QStringLiteral("toggleShowSpeedBar"));
        auto* showScrollToggle = deck.findChild<VisualToggleCard*>(QStringLiteral("toggleShowScrollButtons"));
        auto* kbPreviewToggle = deck.findChild<VisualToggleCard*>(QStringLiteral("toggleKbPreview"));
        QVERIFY(showSpeedToggle != nullptr);
        QVERIFY(showScrollToggle != nullptr);
        QVERIFY(kbPreviewToggle != nullptr);

        showSpeedToggle->setChecked(true);
        QVERIFY(deck.trackpadSettings().showSpeedBar);
        showScrollToggle->setChecked(true);
        QVERIFY(deck.trackpadSettings().showScrollButtons);

        kbPreviewToggle->setChecked(false);
        auto* kb = deck.findChild<TouchKeyboardWidget*>();
        QVERIFY(kb != nullptr);
        QVERIFY(!kb->isKeyPreviewEnabled());

        auto* backBtn = deck.findChild<QPushButton*>(QStringLiteral("settingsBackButton"));
        QVERIFY(backBtn != nullptr);
        backBtn->click();
        QVERIFY(!deck.isSettingsOpen());

        // Exit button requires Yes/No confirmation before emitting quitRequested().
        QSignalSpy quitSpy(&deck, &ControlDeckWidget::quitRequested);
        auto* exitBtn = deck.findChild<QPushButton*>(QStringLiteral("exitButton"));
        auto* noBtn = deck.findChild<QPushButton*>(QStringLiteral("exitConfirmNoButton"));
        auto* yesBtn = deck.findChild<QPushButton*>(QStringLiteral("exitConfirmYesButton"));
        QVERIFY(exitBtn != nullptr);
        QVERIFY(noBtn != nullptr);
        QVERIFY(yesBtn != nullptr);
        QVERIFY(!deck.isExitConfirmationOpen());

        exitBtn->click();
        QVERIFY(deck.isExitConfirmationOpen());
        QCOMPARE(quitSpy.count(), 0);

        noBtn->click();
        QVERIFY(!deck.isExitConfirmationOpen());
        QCOMPARE(quitSpy.count(), 0);

        exitBtn->click();
        QVERIFY(deck.isExitConfirmationOpen());
        yesBtn->click();
        QVERIFY(!deck.isExitConfirmationOpen());
        QCOMPARE(quitSpy.count(), 1);
    }

    void localVoiceDictatorWavRmsSanitizerAndMockFlow()
    {
        // 1) Pure C++ WAV generator & logarithmic dBFS RMS level calculation.
        QByteArray pcm(3200, '\0'); // 0.1s @ 16kHz mono s16
        QCOMPARE(VoiceDictator::computeRmsLevel(pcm), 0.0f);

        // Moderate Duo MEMS speech (~RMS 612, ~-34.6 dBFS) should visibly bounce (35%-75%).
        for (int i = 0; i < 1600; ++i) {
            const int16_t sample = static_cast<int16_t>((i % 2 == 0) ? 612 : -612);
            const int16_t le = qToLittleEndian(sample);
            std::memcpy(pcm.data() + i * 2, &le, sizeof(le));
        }
        const float speechLevel = VoiceDictator::computeRmsLevel(pcm);
        QVERIFY(speechLevel >= 0.35f && speechLevel <= 0.75f);

        for (int i = 0; i < 1600; ++i) {
            const int16_t sample = static_cast<int16_t>((i % 2 == 0) ? 12000 : -12000);
            const int16_t le = qToLittleEndian(sample);
            std::memcpy(pcm.data() + i * 2, &le, sizeof(le));
        }
        QVERIFY(VoiceDictator::computeRmsLevel(pcm) > 0.9f);

        const QByteArray wav = VoiceDictator::buildWavFromPcm16(pcm, 16000, 1);
        QCOMPARE(wav.size(), 44 + pcm.size());
        QCOMPARE(wav.mid(0, 4), QByteArray("RIFF"));
        QCOMPARE(wav.mid(8, 4), QByteArray("WAVE"));
        QCOMPARE(wav.mid(36, 4), QByteArray("data"));

        // 2) Whisper audio-ctx scaling keeps short clips fast while preventing <384 repetition loops.
        QCOMPARE(VoiceDictator::computeAudioContext(0.0), 384);
        QCOMPARE(VoiceDictator::computeAudioContext(2.0), 384);
        QCOMPARE(VoiceDictator::computeAudioContext(3.0), 384);
        QCOMPARE(VoiceDictator::computeAudioContext(5.0), 384);
        QCOMPARE(VoiceDictator::computeAudioContext(11.0), 640);
        QCOMPARE(VoiceDictator::computeAudioContext(15.0), 832);
        QCOMPARE(VoiceDictator::computeAudioContext(30.0), 1500);
        QCOMPARE(VoiceDictator::computeAudioContext(90.0), 1500);

        // 3) Whisper transcript sanitizer strips timestamps and silence/noise tokens.
        QCOMPARE(
            VoiceDictator::sanitizeTranscript(QStringLiteral(
                "[00:00:00.000 --> 00:00:02.100]  Hello   Duo\n[BLANK_AUDIO] (silence)  world! ")),
            QStringLiteral("Hello Duo world!"));
        QCOMPARE(VoiceDictator::sanitizeTranscript(QStringLiteral(" [BLANK_AUDIO] \n(music)")), QString());

        // 4) End-to-end async mock recorder -> WAV -> mock whisper-cli -> transcriptionReady + pacing telemetry.
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());

        const QString fakeModel = tmpDir.filePath(QStringLiteral("ggml-tiny.en-q5_1.bin"));
        {
            QFile mf(fakeModel);
            QVERIFY(mf.open(QIODevice::WriteOnly));
            mf.write("dummy-model");
        }

        const QString mockRec = tmpDir.filePath(QStringLiteral("mock_rec.sh"));
        {
            QFile rf(mockRec);
            QVERIFY(rf.open(QIODevice::WriteOnly));
            rf.write("#!/bin/sh\nhead -c 6400 /dev/zero\nsleep 2\n");
            rf.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }

        const QString capturedArgsPath = tmpDir.filePath(QStringLiteral("whisper_args.txt"));
        const QString mockWhisper = tmpDir.filePath(QStringLiteral("mock_whisper.sh"));
        {
            QFile wf(mockWhisper);
            QVERIFY(wf.open(QIODevice::WriteOnly));
            const QByteArray script =
                "#!/bin/sh\n"
                "printf '%s\\n' \"$*\" > \"" + capturedArgsPath.toUtf8() + "\"\n"
                "echo \"[00:00:00.000 --> 00:00:01.000] open terminal now\"\n";
            wf.write(script);
            wf.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }

        VoiceDictator dictator;
        QCOMPARE(dictator.maxRecordingSeconds(), VoiceDictator::kDefaultMaxRecordSeconds);
        QVERIFY(dictator.threadCount() >= 1 && dictator.threadCount() <= 4);
        dictator.setMaxRecordingSeconds(1);
        QCOMPARE(dictator.maxRecordingSeconds(), VoiceDictator::kMinMaxRecordSeconds);
        dictator.setMaxRecordingSeconds(99);
        QCOMPARE(dictator.maxRecordingSeconds(), VoiceDictator::kMaxMaxRecordSeconds);
        dictator.setMaxRecordingSeconds(15);

        dictator.setRecorderOverride(mockRec, {});
        dictator.setWhisperBinaryOverride(mockWhisper);
        dictator.setModelPathOverride(fakeModel);
        QVERIFY(dictator.isReady());

        QSignalSpy transcriptSpy(&dictator, &VoiceDictator::transcriptionReady);
        QSignalSpy errorSpy(&dictator, &VoiceDictator::errorOccurred);

        dictator.startRecording();
        QCOMPARE(dictator.state(), VoiceDictator::State::Recording);
        QTest::qWait(120);
        dictator.stopAndTranscribe();

        QTRY_COMPARE_WITH_TIMEOUT(transcriptSpy.count(), 1, 4000);
        QCOMPARE(errorSpy.count(), 0);
        QCOMPARE(transcriptSpy.at(0).at(0).toString(), QStringLiteral("open terminal now"));
        QCOMPARE(dictator.state(), VoiceDictator::State::Idle);
        QVERIFY(dictator.lastTranscriptionMs() >= 1);
        QVERIFY(dictator.lastAudioDurationSec() >= 0.1);
        QVERIFY(dictator.lastRealtimeFactor() > 0.0);

        QFile argsFile(capturedArgsPath);
        QVERIFY(argsFile.open(QIODevice::ReadOnly));
        const QString passedArgs = QString::fromUtf8(argsFile.readAll());
        QVERIFY(passedArgs.contains(QStringLiteral("-bo 1")));
        QVERIFY(passedArgs.contains(QStringLiteral("-bs 1")));
        QVERIFY(passedArgs.contains(QStringLiteral("-nf")));
        QVERIFY(passedArgs.contains(QStringLiteral("-ac 384")));

        // 5) Two-pass live draft preview while speaking -> final full-context cleanup on Stop.
        const QString twoPassWhisper = tmpDir.filePath(QStringLiteral("mock_twopass.sh"));
        {
            QFile wf(twoPassWhisper);
            QVERIFY(wf.open(QIODevice::WriteOnly));
            const QByteArray script =
                "#!/bin/sh\n"
                "case \"$*\" in\n"
                "  *\"duoguac_draft_\"*) echo \"live draft hello\" ;;\n"
                "  *) echo \"Final polished, hello world.\" ;;\n"
                "esac\n";
            wf.write(script);
            wf.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        }

        SessionManager session;
        ControlDeckWidget deck(&session, nullptr);
        VoiceDictator* deckDict = deck.voiceDictator();
        QVERIFY(deckDict != nullptr);
        deckDict->setRecorderOverride(mockRec, {});
        deckDict->setWhisperBinaryOverride(twoPassWhisper);
        deckDict->setModelPathOverride(fakeModel);
        deckDict->setLiveDraftEnabled(true);
        deckDict->setDraftIntervalMs(120);
        deckDict->setDraftMinAudioBytes(3200);

        auto* previewLbl = deck.findChild<QLabel*>(QStringLiteral("voicePreviewLabel"));
        QVERIFY(previewLbl != nullptr);

        QSignalSpy partialSpy(deckDict, &VoiceDictator::partialTranscriptionReady);
        QSignalSpy finalSpy(deckDict, &VoiceDictator::transcriptionReady);

        deckDict->startRecording();
        QCOMPARE(deckDict->state(), VoiceDictator::State::Recording);
        QTRY_COMPARE_WITH_TIMEOUT(partialSpy.count(), 1, 4000);
        QCOMPARE(partialSpy.at(0).at(0).toString(), QStringLiteral("live draft hello"));
        QVERIFY(previewLbl->text().contains(QStringLiteral("live draft hello")));

        deckDict->stopAndTranscribe();
        QTRY_COMPARE_WITH_TIMEOUT(finalSpy.count(), 1, 4000);
        QCOMPARE(finalSpy.at(0).at(0).toString(), QStringLiteral("Final polished, hello world."));
        QVERIFY(previewLbl->text().contains(QStringLiteral("Final polished, hello world.")));
        QCOMPARE(deckDict->state(), VoiceDictator::State::Idle);
    }
};

QTEST_MAIN(TestUiModels)
#include "test_ui_models.moc"
