#include "core/GuacKeysyms.h"

#include <QtCore/qnamespace.h>
#include <QtTest/QTest>

using namespace duoguac;

class TestKeysyms : public QObject {
    Q_OBJECT

private slots:
    void chordEventsMatchGuacdProtocolNotes()
    {
        // Table from docs/protocol-notes.md §5.1:
        // Ctrl+Shift+T -> FFE3↓ FFE1↓ 54↓ 54↑ FFE1↑ FFE3↑
        QCOMPARE(
            buildChordEvents(true, false, true, false, 0, U't'),
            (QVector<KeyEvent>{
                {true, keysym::ControlL},
                {true, keysym::ShiftL},
                {true, 0x54},
                {false, 0x54},
                {false, keysym::ShiftL},
                {false, keysym::ControlL},
            }));

        // Ctrl+T -> FFE3↓ 74↓ 74↑ FFE3↑
        QCOMPARE(
            buildChordEvents(true, false, false, false, 0, U'T'),
            (QVector<KeyEvent>{
                {true, keysym::ControlL},
                {true, 0x74},
                {false, 0x74},
                {false, keysym::ControlL},
            }));

        // Key bar: sticky Shift, then "1" -> FFE1↓ 21↓ 21↑ FFE1↑
        QCOMPARE(
            buildChordEvents(false, false, true, false, 0, U'1'),
            (QVector<KeyEvent>{
                {true, keysym::ShiftL},
                {true, 0x21},
                {false, 0x21},
                {false, keysym::ShiftL},
            }));

        // Ctrl+! -> FFE3↓ FFE1↓ 21↓ 21↑ FFE1↑ FFE3↑
        QCOMPARE(
            buildChordEvents(true, false, false, false, 0, U'!'),
            (QVector<KeyEvent>{
                {true, keysym::ControlL},
                {true, keysym::ShiftL},
                {true, 0x21},
                {false, 0x21},
                {false, keysym::ShiftL},
                {false, keysym::ControlL},
            }));

        // Alt+Shift+Tab -> FFE9↓ FFE1↓ FF09↓ FF09↑ FFE1↑ FFE9↑
        QCOMPARE(
            buildChordEvents(false, true, true, false, keysym::Tab),
            (QVector<KeyEvent>{
                {true, keysym::AltL},
                {true, keysym::ShiftL},
                {true, keysym::Tab},
                {false, keysym::Tab},
                {false, keysym::ShiftL},
                {false, keysym::AltL},
            }));

        // Ctrl+Shift+Esc -> FFE3↓ FFE1↓ FF1B↓ FF1B↑ FFE1↑ FFE3↑
        QCOMPARE(
            buildChordEvents(true, false, true, false, keysym::Escape),
            (QVector<KeyEvent>{
                {true, keysym::ControlL},
                {true, keysym::ShiftL},
                {true, keysym::Escape},
                {false, keysym::Escape},
                {false, keysym::ShiftL},
                {false, keysym::ControlL},
            }));

        // Super+Shift+S -> FFEB↓ FFE1↓ 53↓ 53↑ FFE1↑ FFEB↑
        QCOMPARE(
            buildChordEvents(false, false, true, true, 0, U's'),
            (QVector<KeyEvent>{
                {true, keysym::SuperL},
                {true, keysym::ShiftL},
                {true, 0x53},
                {false, 0x53},
                {false, keysym::ShiftL},
                {false, keysym::SuperL},
            }));

        // Shift+A -> FFE1↓ 41↓ 41↑ FFE1↑
        QCOMPARE(
            buildChordEvents(false, false, true, false, 0, U'a'),
            (QVector<KeyEvent>{
                {true, keysym::ShiftL},
                {true, 0x41},
                {false, 0x41},
                {false, keysym::ShiftL},
            }));
    }

    void mapsUnicodeAndQtKeys()
    {
        QCOMPARE(unicodeToKeysym(U'a'), uint32_t{0x61});
        QCOMPARE(unicodeToKeysym(0x00E9), uint32_t{0xE9});
        QCOMPARE(unicodeToKeysym(0x20AC), uint32_t{0x010020AC});
        QCOMPARE(unicodeToKeysym(0x1F600), uint32_t{0x0101F600});
        QCOMPARE(unicodeToKeysym(U'\n'), keysym::Return);
        QCOMPARE(unicodeToKeysym(U'\t'), keysym::Tab);
        QCOMPARE(unicodeToKeysym(0x01), uint32_t{0});

        QCOMPARE(qtKeyToKeysym(Qt::Key_Escape), keysym::Escape);
        QCOMPARE(qtKeyToKeysym(Qt::Key_Backtab), keysym::Tab);
        QCOMPARE(qtKeyToKeysym(Qt::Key_F12), keysym::F1 + 11);
        QCOMPARE(qtKeyToKeysym(Qt::Key_A, QStringLiteral("a")), uint32_t{0x61});
        QCOMPARE(qtKeyToKeysym(Qt::Key_A, QStringLiteral("A")), uint32_t{0x41});
    }

    void buildsTextEventsAndCollapsesCrlf()
    {
        const QString text = QStringLiteral("Hi\r\n") + QString::fromUcs4(U"\U0001F600", 1);
        QCOMPARE(
            buildTextEvents(text),
            (QVector<KeyEvent>{
                {true, 0x48},
                {false, 0x48},
                {true, 0x69},
                {false, 0x69},
                {true, keysym::Return},
                {false, keysym::Return},
                {true, 0x0101F600},
                {false, 0x0101F600},
            }));
    }
};

QTEST_GUILESS_MAIN(TestKeysyms)
#include "test_keysyms.moc"
