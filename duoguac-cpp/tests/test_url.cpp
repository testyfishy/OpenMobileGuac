#include "core/GuacUrl.h"

#include <QtTest/QTest>

using namespace duoguac;

class TestUrl : public QObject {
    Q_OBJECT

private slots:
    void normalizesServerUrls()
    {
        QCOMPARE(
            normalizeBaseUrl(QStringLiteral("  guac.example/guacamole/#/  ")),
            QStringLiteral("https://guac.example/guacamole/"));
        QCOMPARE(
            normalizeBaseUrl(QStringLiteral("http://10.0.0.5:8080/guac/index.html?x=1")),
            QStringLiteral("http://10.0.0.5:8080/guac/"));
        QCOMPARE(
            normalizeBaseUrl(QStringLiteral("https://guac.example:443/")),
            QStringLiteral("https://guac.example/"));
        QCOMPARE(
            normalizeBaseUrl(QStringLiteral("::1")),
            QStringLiteral("https://[::1]/"));
        QCOMPARE(normalizeBaseUrl(QStringLiteral("ftp://guac.example")), QString());
        QCOMPARE(normalizeBaseUrl(QStringLiteral("   ")), QString());
    }

    void buildsOrderedProbeCandidates()
    {
        QCOMPARE(
            probeCandidates(QStringLiteral("guac.example")),
            (QStringList{
                QStringLiteral("https://guac.example/guacamole/"),
                QStringLiteral("https://guac.example/"),
            }));

        QCOMPARE(
            probeCandidates(QStringLiteral("guac.example"), true),
            (QStringList{
                QStringLiteral("https://guac.example/guacamole/"),
                QStringLiteral("https://guac.example/"),
                QStringLiteral("http://guac.example/guacamole/"),
                QStringLiteral("http://guac.example/"),
            }));

        QCOMPARE(
            probeCandidates(QStringLiteral("https://guac.example/guacamole")),
            (QStringList{QStringLiteral("https://guac.example/guacamole/")}));

        QCOMPARE(
            probeCandidates(QStringLiteral("http://10.0.0.5:8080/remote")),
            (QStringList{
                QStringLiteral("http://10.0.0.5:8080/remote/"),
                QStringLiteral("http://10.0.0.5:8080/remote/guacamole/"),
            }));
    }

    void buildsAutoProbeCandidatesForHttpAndHttps()
    {
        QCOMPARE(
            autoProbeCandidates(QStringLiteral("100.64.1.2:8080")),
            (QStringList{
                QStringLiteral("https://100.64.1.2:8080/guacamole/"),
                QStringLiteral("https://100.64.1.2:8080/"),
                QStringLiteral("http://100.64.1.2:8080/guacamole/"),
                QStringLiteral("http://100.64.1.2:8080/"),
            }));

        QCOMPARE(
            autoProbeCandidates(QStringLiteral("http://100.64.1.2:8080")),
            (QStringList{
                QStringLiteral("http://100.64.1.2:8080/guacamole/"),
                QStringLiteral("http://100.64.1.2:8080/"),
                QStringLiteral("https://100.64.1.2:8080/guacamole/"),
                QStringLiteral("https://100.64.1.2:8080/"),
            }));

        QCOMPARE(
            autoProbeCandidates(QStringLiteral("https://guac.example:8443/guacamole")),
            (QStringList{
                QStringLiteral("https://guac.example:8443/guacamole/"),
                QStringLiteral("http://guac.example:8443/guacamole/"),
            }));
    }

    void buildsRestAndWebSocketUrls()
    {
        QCOMPARE(
            buildRestUrl(QStringLiteral("https://guac.example/guacamole/"), QStringLiteral("/api/tokens"))
                .toString(),
            QStringLiteral("https://guac.example/guacamole/api/tokens"));

        QCOMPARE(
            buildWebSocketTunnelUrl(QStringLiteral("https://guac.example/guacamole/")).toString(),
            QStringLiteral("wss://guac.example/guacamole/websocket-tunnel"));

        QCOMPARE(
            buildWebSocketTunnelUrl(QStringLiteral("http://10.0.0.5:8080/")).toString(),
            QStringLiteral("ws://10.0.0.5:8080/websocket-tunnel"));
    }

    void serializesConnectQueryInGuacamoleOrder()
    {
        ConnectParams params;
        params.authToken = QStringLiteral("tok+1/2");
        params.dataSource = QStringLiteral("postgresql");
        params.identifier = QStringLiteral("conn 42");
        params.type = QStringLiteral("c");
        params.width = 1920;
        params.height = 1080;
        params.dpi = 144;
        params.timezone = QStringLiteral("America/Denver");
        params.audioMimetypes = {QStringLiteral("audio/L16;rate=44100,channels=2")};
        params.imageMimetypes = {QStringLiteral("image/png"), QStringLiteral("image/webp")};

        QCOMPARE(
            buildConnectQuery(params),
            QStringLiteral(
                "token=tok%2B1%2F2"
                "&GUAC_DATA_SOURCE=postgresql"
                "&GUAC_ID=conn%2042"
                "&GUAC_TYPE=c"
                "&GUAC_WIDTH=1920"
                "&GUAC_HEIGHT=1080"
                "&GUAC_DPI=144"
                "&GUAC_TIMEZONE=America%2FDenver"
                "&GUAC_AUDIO=audio%2FL16%3Brate%3D44100%2Cchannels%3D2"
                "&GUAC_IMAGE=image%2Fpng"
                "&GUAC_IMAGE=image%2Fwebp"));
    }
};

QTEST_GUILESS_MAIN(TestUrl)
#include "test_url.moc"
