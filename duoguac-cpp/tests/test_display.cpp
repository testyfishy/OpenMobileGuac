#include "session/GuacDisplay.h"

#include <QColor>
#include <QImage>
#include <QtTest/QTest>

#include <atomic>
#include <memory>

using namespace duoguac;

class TestDisplay : public QObject {
    Q_OBJECT

private slots:
    void drawsRectAndFillColor()
    {
        GuacDisplay display;
        display.resizeLayer(0, 100, 100);
        display.rect(0, 10, 20, 30, 40);
        display.fillColor(0, 220, 40, 60, 255);
        display.flush(1);

        const QImage frame = display.renderComposite();
        QCOMPARE(frame.size(), QSize(100, 100));
        QCOMPARE(frame.pixelColor(25, 35), QColor(220, 40, 60, 255));
        QCOMPARE(frame.pixelColor(5, 5).alpha(), 0);
    }

    void handlesCopyIncludingOverlappingSelfCopy()
    {
        GuacDisplay display;
        display.resizeLayer(0, 60, 30);
        display.setChannelMask(0, 0xC);
        display.rect(0, 0, 0, 20, 20);
        display.fillColor(0, 0, 0, 255, 255);
        display.rect(0, 20, 0, 20, 20);
        display.fillColor(0, 255, 0, 0, 255);

        // Self-copy overlapping source [10..30) -> [15..35)
        display.copy(0, 10, 0, 20, 20, 0, 15, 0);
        display.flush(2);

        const QImage frame = display.renderComposite();
        QCOMPARE(frame.pixelColor(18, 5), QColor(0, 0, 255, 255));
        QCOMPARE(frame.pixelColor(32, 5), QColor(255, 0, 0, 255));
    }

    void executesBinaryTransferRops()
    {
        GuacDisplay display;
        display.resizeLayer(0, 40, 20);
        display.setChannelMask(0, 0xC);
        display.rect(0, 0, 0, 40, 20);
        display.fillColor(0, 200, 100, 50, 255);

        // Off-screen buffer -1 with autosize
        display.rect(-1, 0, 0, 10, 10);
        display.fillColor(-1, 15, 240, 85, 255);

        display.transfer(-1, 0, 0, 10, 10, 0, 0, 0, 0x0);  // BLACK
        display.transfer(-1, 0, 0, 10, 10, 0, 10, 0, 0xF); // WHITE
        display.transfer(-1, 0, 0, 10, 10, 0, 20, 0, 0xA); // INVERT_DEST
        display.transfer(-1, 0, 0, 10, 10, 0, 30, 0, 0x6); // XOR
        display.flush(3);

        const QImage frame = display.renderComposite();
        QCOMPARE(frame.pixelColor(2, 2), QColor(0, 0, 0, 255));
        QCOMPARE(frame.pixelColor(12, 2), QColor(255, 255, 255, 255));
        QCOMPARE(frame.pixelColor(22, 2), QColor(200 ^ 0xFF, 100 ^ 0xFF, 50 ^ 0xFF, 255));
        QCOMPARE(frame.pixelColor(32, 2), QColor(200 ^ 15, 100 ^ 240, 50 ^ 85, 255));
    }

    void pushPopClipAndTransform()
    {
        GuacDisplay display;
        display.resizeLayer(0, 50, 50);
        display.setChannelMask(0, 0xC);

        display.push(0);
        display.rect(0, 10, 10, 10, 10);
        display.clip(0);
        display.rect(0, 0, 0, 50, 50);
        display.fillColor(0, 255, 0, 0, 255);
        display.pop(0);

        // Outside clip region remains transparent until after pop()
        display.flush(4);
        QImage frame = display.renderComposite();
        QCOMPARE(frame.pixelColor(15, 15), QColor(255, 0, 0, 255));
        QCOMPARE(frame.pixelColor(5, 5).alpha(), 0);

        display.setTransform(0, 1.0, 0.0, 0.0, 1.0, 20.0, 20.0);
        display.rect(0, 0, 0, 10, 10);
        display.fillColor(0, 0, 255, 0, 255);
        display.flush(5);
        frame = display.renderComposite();
        QCOMPARE(frame.pixelColor(25, 25), QColor(0, 255, 0, 255));
    }

    void compositesLayersByZOrderAndShade()
    {
        GuacDisplay display;
        display.resizeLayer(0, 40, 40);
        display.rect(0, 0, 0, 40, 40);
        display.fillColor(0, 0, 0, 0, 255);

        display.resizeLayer(1, 20, 20);
        display.rect(1, 0, 0, 20, 20);
        display.fillColor(1, 255, 0, 0, 255);
        display.moveLayer(1, 0, 5, 5, 1);

        display.resizeLayer(2, 20, 20);
        display.rect(2, 0, 0, 20, 20);
        display.fillColor(2, 0, 0, 255, 255);
        display.moveLayer(2, 0, 5, 5, 2);
        display.shadeLayer(2, 255);
        display.flush(6);

        QImage frame = display.renderComposite();
        QCOMPARE(frame.pixelColor(10, 10), QColor(0, 0, 255, 255));

        // Move layer 1 above layer 2
        display.moveLayer(1, 0, 5, 5, 5);
        display.flush(7);
        frame = display.renderComposite();
        QCOMPARE(frame.pixelColor(10, 10), QColor(255, 0, 0, 255));
    }

    void handlesCursorAndAsyncBlockedFrames()
    {
        GuacDisplay display;
        display.resizeLayer(0, 32, 32);

        QImage sprite(16, 16, QImage::Format_ARGB32_Premultiplied);
        sprite.fill(QColor(10, 200, 30, 255));

        auto slot = std::make_shared<QImage>();
        auto blocked = std::make_shared<std::atomic<bool>>(true);
        display.drawImageAsync(-1, 0, 0, slot, blocked);
        display.setCursor(3, 4, -1, 0, 0, 16, 16);

        bool flushed = false;
        display.flush(8, 1, [&]() { flushed = true; });
        QVERIFY(!flushed);

        *slot = sprite;
        blocked->store(false);
        display.notifyTaskUnblocked();

        QVERIFY(flushed);
        QCOMPARE(display.cursorHotspot(), QPoint(3, 4));
        QCOMPARE(display.cursorImage().pixelColor(2, 2), QColor(10, 200, 30, 255));
    }
};

QTEST_MAIN(TestDisplay)
#include "test_display.moc"
