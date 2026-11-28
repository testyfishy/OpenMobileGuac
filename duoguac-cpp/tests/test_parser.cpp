#include "core/GuacInstruction.h"
#include "core/GuacParser.h"

#include <QtTest/QTest>

using namespace duoguac;

class TestParser : public QObject {
    Q_OBJECT

private slots:
    void parsesSingleAndMultipleInstructions()
    {
        GuacParser parser;
        QVector<GuacInstruction> received;
        parser.onInstruction = [&](GuacInstruction instr) {
            received.append(std::move(instr));
        };

        parser.receive(QStringLiteral("3.nop;4.size,1.0,4.1024,3.768;"));

        QCOMPARE(received.size(), 2);
        QCOMPARE(received[0].opcode, QStringLiteral("nop"));
        QVERIFY(received[0].args.isEmpty());

        QCOMPARE(received[1].opcode, QStringLiteral("size"));
        QCOMPARE(received[1].args, (QStringList{QStringLiteral("0"), QStringLiteral("1024"), QStringLiteral("768")}));
    }

    void parsesArbitraryChunkBoundaries()
    {
        GuacParser parser;
        QVector<GuacInstruction> received;
        parser.onInstruction = [&](GuacInstruction instr) {
            received.append(std::move(instr));
        };

        const QString wire = serializeInstruction(
            QStringLiteral("clipboard"),
            {QStringLiteral("0"), QStringLiteral("text/plain")});

        for (qsizetype i = 0; i < wire.size(); ++i) {
            parser.receive(QStringView(wire).sliced(i, 1));
        }

        QVERIFY(!parser.hasError());
        QCOMPARE(received.size(), 1);
        QCOMPARE(received[0].opcode, QStringLiteral("clipboard"));
        QCOMPARE(received[0].args, (QStringList{QStringLiteral("0"), QStringLiteral("text/plain")}));
    }

    void handlesAstralEmojiAndSurrogateSplitAcrossChunks()
    {
        // U+1F600 GRINNING FACE occupies 2 UTF-16 code units but counts as 1 Unicode codepoint.
        const QString emoji = QString::fromUcs4(U"\U0001F600", 1);
        QCOMPARE(emoji.size(), 2);
        QCOMPARE(unicodeCodePointCount(emoji), 1);

        const QString payload = QStringLiteral("A") + emoji + QStringLiteral("B");
        QCOMPARE(unicodeCodePointCount(payload), 3);

        const QString wire = serializeInstruction(QStringLiteral("msg"), {payload});
        QCOMPARE(wire, QStringLiteral("3.msg,3.") + payload + QStringLiteral(";"));

        // Split directly between the high surrogate (0xD83D) and low surrogate (0xDE00).
        const qsizetype highIndex = wire.indexOf(QChar(0xD83D));
        QVERIFY(highIndex > 0);

        GuacParser parser;
        QVector<GuacInstruction> received;
        parser.onInstruction = [&](GuacInstruction instr) {
            received.append(std::move(instr));
        };

        parser.receive(QStringView(wire).sliced(0, highIndex + 1));
        QVERIFY(received.isEmpty());
        parser.receive(QStringView(wire).sliced(highIndex + 1));

        QVERIFY(!parser.hasError());
        QCOMPARE(received.size(), 1);
        QCOMPARE(received[0].opcode, QStringLiteral("msg"));
        QCOMPARE(received[0].args, QStringList{payload});
    }

    void parsesEmptyInternalOpcode()
    {
        GuacParser parser;
        QVector<GuacInstruction> received;
        parser.onInstruction = [&](GuacInstruction instr) {
            received.append(std::move(instr));
        };

        const QString uuid = QStringLiteral("12345678-1234-1234-1234-1234567890ab");
        parser.receive(serializeInstruction(QString(), {uuid}));

        QCOMPARE(received.size(), 1);
        QVERIFY(received[0].opcode.isEmpty());
        QCOMPARE(received[0].args, QStringList{uuid});
    }

    void reportsMalformedFramingErrors()
    {
        for (const QString& bad : {
                 QStringLiteral(".nop;"),
                 QStringLiteral("3x.nop;"),
                 QStringLiteral("3.nop!"),
             }) {
            GuacParser parser;
            QString err;
            parser.onError = [&](const QString& msg) { err = msg; };
            parser.receive(bad);
            QVERIFY2(parser.hasError(), qPrintable(bad));
            QVERIFY(!err.isEmpty());
        }
    }
};

QTEST_GUILESS_MAIN(TestParser)
#include "test_parser.moc"
