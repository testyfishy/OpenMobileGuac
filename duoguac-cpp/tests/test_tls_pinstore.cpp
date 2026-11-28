#include "core/GuacTlsPinStore.h"

#include <QTemporaryDir>
#include <QUrl>
#include <QtTest/QTest>

using namespace duoguac;

class TestTlsPinStore : public QObject {
    Q_OBJECT

private slots:
    void computesHostKeysConsistently()
    {
        QCOMPARE(
            GuacTlsPinStore::hostKey(QUrl(QStringLiteral("https://Guac.Example/guacamole/"))),
            QStringLiteral("guac.example:443"));
        QCOMPARE(
            GuacTlsPinStore::hostKey(QUrl(QStringLiteral("wss://guac.example:8443/websocket-tunnel"))),
            QStringLiteral("guac.example:8443"));
        QCOMPARE(
            GuacTlsPinStore::hostKey(QUrl(QStringLiteral("http://10.0.0.2/"))),
            QStringLiteral("10.0.0.2:80"));
        QCOMPARE(
            GuacTlsPinStore::hostKey(QUrl(QStringLiteral("https://[::1]:4443/"))),
            QStringLiteral("[::1]:4443"));
    }

    void evaluatesPinTrustAndMismatch()
    {
        GuacTlsPinStore store;
        const QString key = QStringLiteral("guac.example:443");
        const QString fp1 = QStringLiteral(
            "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
            "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF");
        const QString fp1Compact = QStringLiteral(
            "00112233445566778899aabbccddeeff"
            "00112233445566778899aabbccddeeff");
        const QString fp2 = QStringLiteral(
            "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00:"
            "FF:EE:DD:CC:BB:AA:99:88:77:66:55:44:33:22:11:00");

        QCOMPARE(store.evaluate(key, fp1), GuacTlsPinStore::PinDecision::UntrustedNoPin);

        store.trust(key, fp1Compact);
        QCOMPARE(store.pinnedFingerprint(key), fp1);
        QCOMPARE(store.evaluate(key, fp1), GuacTlsPinStore::PinDecision::TrustedMatch);
        QCOMPARE(store.evaluate(key, fp1Compact), GuacTlsPinStore::PinDecision::TrustedMatch);
        QCOMPARE(store.evaluate(key, fp2), GuacTlsPinStore::PinDecision::Mismatch);

        store.remove(key);
        QCOMPARE(store.evaluate(key, fp1), GuacTlsPinStore::PinDecision::UntrustedNoPin);
    }

    void persistsAndReloadsPins()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString path = tempDir.filePath(QStringLiteral("tls-pins.json"));

        GuacTlsPinStore out;
        const QString key = QStringLiteral("guac.local:8443");
        const QString fp = QStringLiteral("AA:BB:CC:DD");
        out.trust(key, fp);
        QVERIFY(out.save(path));

        GuacTlsPinStore in;
        QVERIFY(in.load(path));
        QCOMPARE(in.evaluate(key, fp), GuacTlsPinStore::PinDecision::TrustedMatch);
    }
};

QTEST_GUILESS_MAIN(TestTlsPinStore)
#include "test_tls_pinstore.moc"
