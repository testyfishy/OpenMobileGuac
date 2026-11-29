#include "core/CredentialStore.h"
#include "core/GuacModels.h"
#include "core/ProfileStore.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QTest>

using namespace duoguac;

class TestModelsAndProfiles : public QObject {
    Q_OBJECT

private slots:
    void parsesTotpInsufficientCredentialsError()
    {
        const QByteArray json =
            "{"
            "\"message\": \"A TOTP authentication code is required\","
            "\"translatableMessage\": {"
            "  \"key\": \"TOTP.INFO_ENROLL_REQUIRED\","
            "  \"variables\": { \"COUNT\": 1 }"
            "},"
            "\"statusCode\": null,"
            "\"expected\": ["
            "  {"
            "    \"name\": \"guac-totp\","
            "    \"type\": \"GUAC_TOTP_CODE\","
            "    \"secret\": \"JBSWY3DPEHPK3PXP\","
            "    \"digits\": 6,"
            "    \"period\": 30,"
            "    \"mode\": \"SHA1\","
            "    \"keyUri\": \"otpauth://totp/Guac:alice?secret=JBSWY3DPEHPK3PXP\""
            "  }"
            "],"
            "\"type\": \"INSUFFICIENT_CREDENTIALS\""
            "}";

        const auto err = parseApiError(json, 403);
        QVERIFY(err.has_value());
        QCOMPARE(err->type, QStringLiteral("INSUFFICIENT_CREDENTIALS"));
        QCOMPARE(err->httpStatus, 403);
        QCOMPARE(err->translatableKey, QStringLiteral("TOTP.INFO_ENROLL_REQUIRED"));
        QCOMPARE(err->expected.size(), 1);
        QCOMPARE(err->expected[0].name, QStringLiteral("guac-totp"));
        QCOMPARE(err->expected[0].type, QStringLiteral("GUAC_TOTP_CODE"));
        QCOMPARE(err->expected[0].extra.value(QStringLiteral("secret")).toString(), QStringLiteral("JBSWY3DPEHPK3PXP"));
        QCOMPARE(err->expected[0].extra.value(QStringLiteral("digits")).toInt(), 6);
    }

    void parsesAuthSessionWithFallbackDataSource()
    {
        const QByteArray json =
            "{"
            "\"authToken\": \"ABCDEF\","
            "\"username\": \"alice\","
            "\"dataSource\": \"postgresql\","
            "\"availableDataSources\": []"
            "}";

        const auto session = parseAuthSession(json, QStringLiteral("https://guac.example/guacamole/"));
        QVERIFY(session.has_value());
        QCOMPARE(session->token, QStringLiteral("ABCDEF"));
        QCOMPARE(session->username, QStringLiteral("alice"));
        QCOMPARE(session->primaryDataSource, QStringLiteral("postgresql"));
        QCOMPARE(session->dataSources, QStringList{QStringLiteral("postgresql")});
    }

    void parsesNestedConnectionTree()
    {
        const QByteArray json =
            "{"
            "\"identifier\": \"ROOT\","
            "\"name\": \"ROOT\","
            "\"type\": \"ORGANIZATIONAL\","
            "\"activeConnections\": 1,"
            "\"childConnections\": ["
            "  {"
            "    \"identifier\": \"1\","
            "    \"parentIdentifier\": \"ROOT\","
            "    \"name\": \"Workstation\","
            "    \"protocol\": \"rdp\","
            "    \"activeConnections\": 1,"
            "    \"lastActive\": 1730000000000,"
            "    \"sharingProfiles\": ["
            "      { \"identifier\": \"sp1\", \"name\": \"View only\" }"
            "    ]"
            "  }"
            "],"
            "\"childConnectionGroups\": ["
            "  {"
            "    \"identifier\": \"g1\","
            "    \"parentIdentifier\": \"ROOT\","
            "    \"name\": \"Servers\","
            "    \"type\": \"ORGANIZATIONAL\","
            "    \"activeConnections\": 0,"
            "    \"childConnections\": ["
            "      {"
            "        \"identifier\": \"2\","
            "        \"parentIdentifier\": \"g1\","
            "        \"name\": \"SSH Box\","
            "        \"protocol\": \"ssh\","
            "        \"activeConnections\": 0,"
            "        \"lastActive\": \"2026-11-20T12:00:00Z\""
            "      }"
            "    ]"
            "  }"
            "]"
            "}";

        const auto tree = parseConnectionGroupTree(json, QStringLiteral("postgresql"));
        QVERIFY(tree.has_value());
        QCOMPARE(tree->identifier, QStringLiteral("ROOT"));
        QCOMPARE(tree->childConnections.size(), 1);
        QCOMPARE(tree->childConnections[0].sharingProfiles.size(), 1);
        QCOMPARE(tree->childGroups.size(), 1);
        QCOMPARE(tree->childGroups[0].childConnections.size(), 1);

        const QVector<ConnectionNode> flat = flattenConnections(*tree);
        QCOMPARE(flat.size(), 2);
        QCOMPARE(flat[0].name, QStringLiteral("Workstation"));
        QCOMPARE(flat[0].lastActiveMs, qint64{1730000000000});
        QCOMPARE(flat[1].name, QStringLiteral("SSH Box"));
        QVERIFY(flat[1].lastActiveMs > 0);
    }

    void savesAndLoadsProfiles()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString path = tempDir.filePath(QStringLiteral("nested/profiles.json"));

        QVector<ServerProfile> missingOut;
        QVERIFY(ProfileStore::load(path, missingOut));
        QVERIFY(missingOut.isEmpty());

        const QVector<ServerProfile> input = {
            {
                QStringLiteral("srv-1"),
                QStringLiteral("Home Lab"),
                QStringLiteral("https://guac.example/guacamole/"),
                QStringLiteral("alice"),
                true,
                1730000000000,
            },
            {
                QStringLiteral("srv-2"),
                QStringLiteral("Work"),
                QStringLiteral("http://100.64.0.10:8080/"),
                QStringLiteral("bob"),
                false,
                1730000001000,
            },
        };

        QVERIFY(ProfileStore::save(path, input));

        QVector<ServerProfile> loaded;
        QVERIFY(ProfileStore::load(path, loaded));
        QCOMPARE(loaded, input);
    }

    void savesLoadsAndRemovesBackendCredentials()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString path = tempDir.filePath(QStringLiteral("nested/credentials.json"));

        CredentialStore store;
        QVERIFY(store.load(path));
        QVERIFY(!store.contains(QStringLiteral("srv-1")));

        store.set(QStringLiteral("srv-1"), SavedCredential{QStringLiteral("alice"), QStringLiteral("p@ss!123")});
        store.set(QStringLiteral("srv-2"), SavedCredential{QStringLiteral("bob"), QStringLiteral("hunter2")});
        QVERIFY(store.save(path));

#ifdef Q_OS_UNIX
        const QFileDevice::Permissions perms = QFile::permissions(path);
        QVERIFY(perms.testFlag(QFileDevice::ReadOwner));
        QVERIFY(perms.testFlag(QFileDevice::WriteOwner));
        QVERIFY(!perms.testFlag(QFileDevice::ReadGroup));
        QVERIFY(!perms.testFlag(QFileDevice::ReadOther));
#endif

        CredentialStore reloaded;
        QVERIFY(reloaded.load(path));
        QCOMPARE(reloaded.get(QStringLiteral("srv-1")),
            (std::optional<SavedCredential>{SavedCredential{QStringLiteral("alice"), QStringLiteral("p@ss!123")}}));
        QCOMPARE(reloaded.get(QStringLiteral("srv-2")),
            (std::optional<SavedCredential>{SavedCredential{QStringLiteral("bob"), QStringLiteral("hunter2")}}));

        reloaded.remove(QStringLiteral("srv-1"));
        QVERIFY(!reloaded.contains(QStringLiteral("srv-1")));
        QVERIFY(reloaded.save(path));

        CredentialStore finalStore;
        QVERIFY(finalStore.load(path));
        QVERIFY(!finalStore.contains(QStringLiteral("srv-1")));
        QVERIFY(finalStore.contains(QStringLiteral("srv-2")));
    }
};

QTEST_GUILESS_MAIN(TestModelsAndProfiles)
#include "test_models_and_profiles.moc"
