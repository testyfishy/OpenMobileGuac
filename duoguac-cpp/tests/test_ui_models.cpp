#include "ui/ControlDeckWidget.h"
#include "ui/DualScreenManager.h"
#include "ui/SessionManager.h"
#include "ui/TouchKeyboardWidget.h"
#include "ui/TrackpadWidget.h"
#include "ui/ViewportModel.h"

#include <QSignalSpy>
#include <QStandardPaths>
#include <QTabWidget>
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
};

QTEST_MAIN(TestUiModels)
#include "test_ui_models.moc"
