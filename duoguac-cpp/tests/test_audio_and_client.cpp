#include "session/GuacClient.h"
#include "session/RawAudioFormat.h"

#include <QBuffer>
#include <QColor>
#include <QImage>
#include <QtTest/QTest>

using namespace duoguac;

namespace {

struct SentInstruction {
    QString opcode;
    QStringList args;
};

} // namespace

class TestAudioAndClient : public QObject {
    Q_OBJECT

private slots:
    void parsesRawAudioMimetypesAndConvertsL8()
    {
        const auto l16 = parseRawAudioMimetype(QStringLiteral("audio/L16;rate=44100,channels=2"));
        QVERIFY(l16.has_value());
        QCOMPARE(l16->bytesPerSample, 2);
        QCOMPARE(l16->rate, 44100);
        QCOMPARE(l16->channels, 2);

        const auto l8 = parseRawAudioMimetype(QStringLiteral("audio/L8;rate=8000"));
        QVERIFY(l8.has_value());
        QCOMPARE(l8->bytesPerSample, 1);
        QCOMPARE(l8->rate, 8000);
        QCOMPARE(l8->channels, 1);

        QVERIFY(!parseRawAudioMimetype(QStringLiteral("audio/ogg")).has_value());
        QVERIFY(!parseRawAudioMimetype(QStringLiteral("audio/L16;channels=2")).has_value());

        const QByteArray signedL8 = QByteArray::fromRawData("\x80\x00\x7f", 3);
        const QByteArray u8 = convertSignedL8ToUnsignedU8(signedL8);
        QCOMPARE(u8.size(), 3);
        QCOMPARE(static_cast<uint8_t>(u8[0]), uint8_t{0});
        QCOMPARE(static_cast<uint8_t>(u8[1]), uint8_t{128});
        QCOMPARE(static_cast<uint8_t>(u8[2]), uint8_t{255});
    }

    void replaysImageStreamAndSyncsAfterEnd()
    {
        GuacClient client;
        QVector<SentInstruction> sent;
        client.setSendCallback([&](const QString& op, const QStringList& args) {
            sent.append({op, args});
        });

        qint64 syncedTs = -1;
        connect(&client, &GuacClient::synced, this, [&](qint64 ts) {
            syncedTs = ts;
        });

        QImage patch(8, 8, QImage::Format_ARGB32);
        patch.fill(QColor(255, 140, 0, 255));
        QByteArray pngBytes;
        {
            QBuffer buf(&pngBytes);
            QVERIFY(buf.open(QIODevice::WriteOnly));
            QVERIFY(patch.save(&buf, "PNG"));
        }
        const QString b64 = QString::fromLatin1(pngBytes.toBase64());

        client.processInstruction({QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("32"), QStringLiteral("32")}});
        client.processInstruction({
            QStringLiteral("img"),
            {
                QStringLiteral("7"),
                QStringLiteral("14"),
                QStringLiteral("0"),
                QStringLiteral("image/png"),
                QStringLiteral("10"),
                QStringLiteral("12"),
            },
        });
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("7"), b64}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("12345")}});

        QCOMPARE(syncedTs, qint64{-1});

        client.processInstruction({QStringLiteral("end"), {QStringLiteral("7")}});

        QCOMPARE(syncedTs, qint64{12345});
        QCOMPARE(sent.size(), 1);
        QCOMPARE(sent[0].opcode, QStringLiteral("sync"));
        QCOMPARE(sent[0].args, QStringList{QStringLiteral("12345")});

        const QImage out = client.display().renderComposite();
        QCOMPARE(out.size(), QSize(32, 32));
        QCOMPARE(out.pixelColor(12, 14), QColor(255, 140, 0, 255));
    }

    void roundTripsUtf8ClipboardWithAstralEmojiAndChunking()
    {
        GuacClient client;
        QVector<SentInstruction> sent;
        client.setSendCallback([&](const QString& op, const QStringList& args) {
            sent.append({op, args});
        });

        QString receivedText;
        connect(&client, &GuacClient::clipboardTextReceived, this, [&](const QString& text) {
            receivedText = text;
        });

        const QString emojiText = QStringLiteral("Hi ") + QString::fromUcs4(U"\U0001F600", 1) + QStringLiteral("!");
        const QByteArray utf8 = emojiText.toUtf8();
        const QByteArray first = utf8.left(4);
        const QByteArray second = utf8.mid(4);

        client.processInstruction({QStringLiteral("clipboard"), {QStringLiteral("3"), QStringLiteral("text/plain")}});
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("3"), QString::fromLatin1(first.toBase64())}});
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("3"), QString::fromLatin1(second.toBase64())}});
        client.processInstruction({QStringLiteral("end"), {QStringLiteral("3")}});

        QCOMPARE(receivedText, emojiText);
        QCOMPARE(sent.size(), 3);
        for (const SentInstruction& ack : sent) {
            QCOMPARE(ack.opcode, QStringLiteral("ack"));
            QCOMPARE(ack.args[0], QStringLiteral("3"));
            QCOMPARE(ack.args[2], QStringLiteral("0"));
        }

        sent.clear();
        const QString largeText = QString(7000, QLatin1Char('x')) + QString::fromUcs4(U"\U0001F600", 1);
        client.sendClipboardText(largeText);

        QCOMPARE(sent.size(), 4);
        QCOMPARE(sent[0].opcode, QStringLiteral("clipboard"));
        QCOMPARE(sent[1].opcode, QStringLiteral("blob"));
        QCOMPARE(sent[2].opcode, QStringLiteral("blob"));
        QCOMPARE(sent[3].opcode, QStringLiteral("end"));

        QByteArray reassembled;
        reassembled.append(QByteArray::fromBase64(sent[1].args[1].toLatin1()));
        reassembled.append(QByteArray::fromBase64(sent[2].args[1].toLatin1()));
        QCOMPARE(QString::fromUtf8(reassembled), largeText);
    }

    void handlesRequiredArgvAudioAndNest()
    {
        GuacClient client;
        QVector<SentInstruction> sent;
        client.setSendCallback([&](const QString& op, const QStringList& args) {
            sent.append({op, args});
        });

        QStringList requiredParams;
        connect(&client, &GuacClient::parametersRequired, this, [&](const QStringList& params) {
            requiredParams = params;
        });

        client.processInstruction({
            QStringLiteral("required"),
            {QStringLiteral("username"), QStringLiteral("password")},
        });
        QCOMPARE(requiredParams, (QStringList{QStringLiteral("username"), QStringLiteral("password")}));

        client.sendArgumentValue(QStringLiteral("password"), QStringLiteral("s3cr3t!"));
        QCOMPARE(sent.size(), 3);
        QCOMPARE(sent[0].opcode, QStringLiteral("argv"));
        QCOMPARE(sent[0].args, (QStringList{QStringLiteral("0"), QStringLiteral("text/plain"), QStringLiteral("password")}));
        QCOMPARE(sent[1].opcode, QStringLiteral("blob"));
        QCOMPARE(QByteArray::fromBase64(sent[1].args[1].toLatin1()), QByteArray("s3cr3t!"));
        QCOMPARE(sent[2].opcode, QStringLiteral("end"));

        sent.clear();
        client.processInstruction({QStringLiteral("audio"), {QStringLiteral("1"), QStringLiteral("audio/L16;rate=44100,channels=2")}});
        client.processInstruction({QStringLiteral("audio"), {QStringLiteral("2"), QStringLiteral("audio/ogg")}});
        QCOMPARE(sent.size(), 2);
        QCOMPARE(sent[0].args[2], QStringLiteral("0"));
        QCOMPARE(sent[1].args[2], QString::number(static_cast<int>(GuacStatusCode::ClientBadType)));

        client.processInstruction({QStringLiteral("nest"), {QStringLiteral("0"), QStringLiteral("4.name,8.DuoLinux;")}});
        QCOMPARE(client.connectionName(), QStringLiteral("DuoLinux"));
    }
};

QTEST_MAIN(TestAudioAndClient)
#include "test_audio_and_client.moc"
