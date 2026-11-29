#include "core/CredentialStore.h"
#include "core/GuacInstruction.h"
#include "core/GuacKeysyms.h"
#include "core/GuacModels.h"
#include "core/GuacParser.h"
#include "core/ProfileStore.h"
#include "ui/SessionManager.h"

#include <QBuffer>
#include <QColor>
#include <QCryptographicHash>
#include <QFile>
#include <QHostAddress>
#include <QImage>
#include <QMap>
#include <QPointer>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtEndian>
#include <QtTest/QTest>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <cstring>

using namespace duoguac;

namespace {

class MockGuacServer : public QObject {
    Q_OBJECT

public:
    explicit MockGuacServer(QObject* parent = nullptr)
        : QObject(parent)
    {
        connect(&server_, &QTcpServer::newConnection, this, &MockGuacServer::onNewConnection);
        parser_.onInstruction = [this](GuacInstruction instr) {
            receivedInstructions.append(std::move(instr));
        };
    }

    bool start()
    {
        return server_.listen(QHostAddress::LocalHost, 0);
    }

    quint16 port() const
    {
        return server_.serverPort();
    }

    bool hasOpenTunnel() const
    {
        return !wsSocket_.isNull() && wsSocket_->state() == QAbstractSocket::ConnectedState;
    }

    void sendTunnelInstruction(const QString& opcode, const QStringList& args = {})
    {
        if (wsSocket_.isNull()) {
            return;
        }
        sendWsFrame(wsSocket_, 0x81, serializeInstruction(opcode, args).toUtf8());
    }

    int countAcksForStream(const QString& streamIdx) const
    {
        int count = 0;
        for (const GuacInstruction& instr : receivedInstructions) {
            if (instr.opcode == QLatin1String("ack")
                && instr.args.size() >= 3
                && instr.args.at(0) == streamIdx
                && instr.args.at(1) == QLatin1String("OK")
                && instr.args.at(2) == QLatin1String("0")) {
                ++count;
            }
        }
        return count;
    }

    bool hasInstruction(const QString& opcode, const QStringList& expectedArgs = {}) const
    {
        for (const GuacInstruction& instr : receivedInstructions) {
            if (instr.opcode == opcode) {
                if (expectedArgs.isEmpty() || instr.args == expectedArgs) {
                    return true;
                }
            }
        }
        return false;
    }

    int tokenRequestCount = 0;
    bool requireTotp = true;
    bool sendRequiredOnConnect = false;
    bool treeAuthHeaderOk = false;
    bool wsParamsOk = false;
    bool wsSubprotocolOk = false;
    QVector<GuacInstruction> receivedInstructions;

    void sendInitialDisplayFrame()
    {
        sendTunnelInstruction(QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("16"), QStringLiteral("16")});

        QImage patch(4, 4, QImage::Format_ARGB32);
        patch.fill(QColor(255, 110, 20, 255));
        QByteArray pngBytes;
        QBuffer buf(&pngBytes);
        buf.open(QIODevice::WriteOnly);
        patch.save(&buf, "PNG");

        sendTunnelInstruction(
            QStringLiteral("img"),
            {
                QStringLiteral("0"),
                QStringLiteral("14"),
                QStringLiteral("0"),
                QStringLiteral("image/png"),
                QStringLiteral("0"),
                QStringLiteral("0"),
            });
        sendTunnelInstruction(
            QStringLiteral("blob"),
            {QStringLiteral("0"), QString::fromLatin1(pngBytes.toBase64())});
        sendTunnelInstruction(QStringLiteral("end"), {QStringLiteral("0")});
        sendTunnelInstruction(QStringLiteral("sync"), {QStringLiteral("1000")});
    }

private:
    struct ConnState {
        QByteArray rxBuf;
        bool wsMode = false;
    };

    void onNewConnection()
    {
        while (QTcpSocket* sock = server_.nextPendingConnection()) {
            auto state = std::make_shared<ConnState>();
            connect(sock, &QTcpSocket::readyRead, this, [this, sock, state]() {
                state->rxBuf.append(sock->readAll());
                if (state->wsMode) {
                    consumeWsFrames(sock, state->rxBuf);
                } else {
                    consumeHttpRequest(sock, *state);
                }
            });
            connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
        }
    }

    void consumeHttpRequest(QTcpSocket* sock, ConnState& state)
    {
        const qsizetype hdrEnd = state.rxBuf.indexOf("\r\n\r\n");
        if (hdrEnd < 0) {
            return;
        }

        const QList<QByteArray> lines = state.rxBuf.left(hdrEnd).split('\n');
        if (lines.isEmpty()) {
            return;
        }

        const QByteArray requestLine = lines.first().trimmed();
        const QList<QByteArray> parts = requestLine.split(' ');
        if (parts.size() < 2) {
            return;
        }
        const QString method = QString::fromLatin1(parts[0]);
        const QString target = QString::fromLatin1(parts[1]);

        QMap<QString, QString> headers;
        for (qsizetype i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            const qsizetype colon = line.indexOf(':');
            if (colon > 0) {
                const QString name = QString::fromLatin1(line.left(colon)).trimmed().toLower();
                const QString val = QString::fromLatin1(line.mid(colon + 1)).trimmed();
                headers.insert(name, val);
            }
        }

        const int contentLength = headers.value(QStringLiteral("content-length")).toInt();
        const qsizetype totalLen = hdrEnd + 4 + contentLength;
        if (state.rxBuf.size() < totalLen) {
            return;
        }

        const QByteArray body = state.rxBuf.mid(hdrEnd + 4, contentLength);
        state.rxBuf.remove(0, totalLen);

        if (headers.value(QStringLiteral("upgrade")).compare(QLatin1String("websocket"), Qt::CaseInsensitive) == 0) {
            handleWsUpgrade(sock, state, target, headers);
            return;
        }

        handleHttpRest(sock, method, target, headers, body);
    }

    void sendHttpJson(QTcpSocket* sock, int status, const QByteArray& reason, const QByteArray& jsonBody)
    {
        QByteArray resp = "HTTP/1.1 " + QByteArray::number(status) + " " + reason + "\r\n"
            + "Content-Type: application/json\r\n"
            + "Content-Length: " + QByteArray::number(jsonBody.size()) + "\r\n"
            + "Connection: close\r\n\r\n"
            + jsonBody;
        sock->write(resp);
        sock->flush();
        sock->disconnectFromHost();
    }

    void handleHttpRest(
        QTcpSocket* sock,
        const QString& method,
        const QString& target,
        const QMap<QString, QString>& headers,
        const QByteArray& body)
    {
        const QUrl targetUrl(target);
        const QString path = targetUrl.path();

        if (method == QLatin1String("GET") && path == QLatin1String("/guacamole/api/languages")) {
            sendHttpJson(sock, 200, "OK", QByteArray("{\"en\":\"English\"}"));
            return;
        }

        if (method == QLatin1String("POST") && path == QLatin1String("/guacamole/api/tokens")) {
            ++tokenRequestCount;
            const QUrlQuery form(QString::fromUtf8(body));
            const QString user = form.queryItemValue(QStringLiteral("username"));
            const QString pass = form.queryItemValue(QStringLiteral("password"));
            const QString totp = form.queryItemValue(QStringLiteral("guac-totp"));
            if (user == QLatin1String("tester") && pass == QLatin1String("secret")) {
                if (!requireTotp || totp == QLatin1String("123456")) {
                    sendHttpJson(
                        sock,
                        200,
                        "OK",
                        QByteArray("{\"authToken\":\"tok-abc-123\",\"username\":\"tester\","
                                   "\"dataSource\":\"postgresql\",\"availableDataSources\":[\"postgresql\"]}"));
                    return;
                }
                sendHttpJson(
                    sock,
                    403,
                    "Forbidden",
                    QByteArray("{\"message\":\"TOTP required\",\"type\":\"INSUFFICIENT_CREDENTIALS\","
                               "\"expected\":[{\"name\":\"guac-totp\",\"type\":\"GUAC_TOTP_CODE\","
                               "\"options\":[],\"extra\":{\"secret\":\"BASE32SECRET\"}}]}"));
                return;
            }
            sendHttpJson(
                sock,
                403,
                "Forbidden",
                QByteArray("{\"message\":\"Invalid Login\",\"type\":\"INVALID_CREDENTIALS\",\"expected\":[]}"));
            return;
        }

        if (method == QLatin1String("GET")
            && path == QLatin1String("/guacamole/api/session/data/postgresql/connectionGroups/ROOT/tree")) {
            if (headers.value(QStringLiteral("guacamole-token")) == QLatin1String("tok-abc-123")) {
                treeAuthHeaderOk = true;
                sendHttpJson(
                    sock,
                    200,
                    "OK",
                    QByteArray("{\"identifier\":\"ROOT\",\"name\":\"ROOT\",\"type\":\"ORGANIZATIONAL\","
                               "\"childConnections\":[{\"identifier\":\"42\",\"parentIdentifier\":\"ROOT\","
                               "\"name\":\"Lab Desktop\",\"protocol\":\"rdp\",\"activeConnections\":1},"
                               "{\"identifier\":\"43\",\"parentIdentifier\":\"ROOT\","
                               "\"name\":\"Workstation 2\",\"protocol\":\"vnc\",\"activeConnections\":0}]}"));
                return;
            }
            sendHttpJson(sock, 403, "Forbidden", QByteArray("{\"message\":\"Unauthorized\"}"));
            return;
        }

        sendHttpJson(sock, 404, "Not Found", QByteArray("{\"message\":\"Not found\"}"));
    }

    void handleWsUpgrade(
        QTcpSocket* sock,
        ConnState& state,
        const QString& target,
        const QMap<QString, QString>& headers)
    {
        const QUrl url(target);
        const QUrlQuery q(url);
        const QString guacId = q.queryItemValue(QStringLiteral("GUAC_ID"));
        wsParamsOk = (url.path() == QLatin1String("/guacamole/websocket-tunnel")
            && q.queryItemValue(QStringLiteral("token")) == QLatin1String("tok-abc-123")
            && q.queryItemValue(QStringLiteral("GUAC_DATA_SOURCE")) == QLatin1String("postgresql")
            && (guacId == QLatin1String("42") || guacId == QLatin1String("43"))
            && q.queryItemValue(QStringLiteral("GUAC_TYPE")) == QLatin1String("c"));
        wsSubprotocolOk = headers.value(QStringLiteral("sec-websocket-protocol"))
                              .contains(QLatin1String("guacamole"), Qt::CaseInsensitive);

        const QByteArray wsKey = headers.value(QStringLiteral("sec-websocket-key")).toLatin1();
        const QByteArray accept = QCryptographicHash::hash(
            wsKey + QByteArray("258EAFA5-E914-47DA-95CA-C5AB0DC85B11"),
            QCryptographicHash::Sha1).toBase64();

        const QByteArray resp = "HTTP/1.1 101 Switching Protocols\r\n"
                                "Upgrade: websocket\r\n"
                                "Connection: Upgrade\r\n"
                                "Sec-WebSocket-Accept: " + accept + "\r\n"
                                "Sec-WebSocket-Protocol: guacamole\r\n\r\n";
        sock->write(resp);
        sock->flush();

        state.wsMode = true;
        wsSocket_ = sock;

        // Send initial tunnel UUID, then either request required parameters or send initial frame.
        sendTunnelInstruction(QString(), {QStringLiteral("test-uuid")});
        if (sendRequiredOnConnect) {
            sendTunnelInstruction(QStringLiteral("required"), {QStringLiteral("password")});
        } else {
            sendInitialDisplayFrame();
        }

        if (!state.rxBuf.isEmpty()) {
            consumeWsFrames(sock, state.rxBuf);
        }
    }

    static void sendWsFrame(QTcpSocket* sock, quint8 firstByte, const QByteArray& payload)
    {
        QByteArray frame;
        frame.append(static_cast<char>(firstByte));
        const qsizetype len = payload.size();
        if (len < 126) {
            frame.append(static_cast<char>(len));
        } else if (len <= 65535) {
            frame.append(static_cast<char>(126));
            const quint16 n16 = qToBigEndian(static_cast<quint16>(len));
            frame.append(reinterpret_cast<const char*>(&n16), sizeof(n16));
        } else {
            frame.append(static_cast<char>(127));
            const quint64 n64 = qToBigEndian(static_cast<quint64>(len));
            frame.append(reinterpret_cast<const char*>(&n64), sizeof(n64));
        }
        frame.append(payload);
        sock->write(frame);
        sock->flush();
    }

    void consumeWsFrames(QTcpSocket* sock, QByteArray& buf)
    {
        while (buf.size() >= 2) {
            const auto b0 = static_cast<quint8>(buf.at(0));
            const auto b1 = static_cast<quint8>(buf.at(1));
            const quint8 opcode = b0 & 0x0F;
            const bool masked = (b1 & 0x80) != 0;
            quint64 payloadLen = b1 & 0x7F;
            qsizetype offset = 2;

            if (payloadLen == 126) {
                if (buf.size() < offset + 2) {
                    return;
                }
                quint16 n16 = 0;
                std::memcpy(&n16, buf.constData() + offset, sizeof(n16));
                payloadLen = qFromBigEndian(n16);
                offset += 2;
            } else if (payloadLen == 127) {
                if (buf.size() < offset + 8) {
                    return;
                }
                quint64 n64 = 0;
                std::memcpy(&n64, buf.constData() + offset, sizeof(n64));
                payloadLen = qFromBigEndian(n64);
                offset += 8;
            }

            if (masked && buf.size() < offset + 4) {
                return;
            }
            quint8 mask[4] = {0, 0, 0, 0};
            if (masked) {
                std::memcpy(mask, buf.constData() + offset, 4);
                offset += 4;
            }

            if (static_cast<quint64>(buf.size() - offset) < payloadLen) {
                return;
            }

            QByteArray payload = buf.mid(offset, static_cast<qsizetype>(payloadLen));
            buf.remove(0, offset + static_cast<qsizetype>(payloadLen));

            if (masked) {
                for (qsizetype i = 0; i < payload.size(); ++i) {
                    payload[i] = static_cast<char>(static_cast<quint8>(payload.at(i)) ^ mask[i % 4]);
                }
            }

            if (opcode == 0x8) {
                sendWsFrame(sock, 0x88, {});
                sock->disconnectFromHost();
                return;
            }
            if (opcode == 0x9) {
                sendWsFrame(sock, 0x8A, payload);
                continue;
            }
            if (opcode == 0x1 || opcode == 0x0) {
                parser_.receive(QString::fromUtf8(payload));
            }
        }
    }

    QTcpServer server_;
    QPointer<QTcpSocket> wsSocket_;
    GuacParser parser_;
};

} // namespace

class TestE2eSession : public QObject {
    Q_OBJECT

private slots:
    void fullAuthTreeTunnelDisplayClipboardAudioInputAndErrorFlow()
    {
        QStandardPaths::setTestModeEnabled(true);

        MockGuacServer mockServer;
        QVERIFY(mockServer.start());
        const QString baseUrl = QStringLiteral("http://127.0.0.1:%1/guacamole").arg(mockServer.port());

        SessionManager session;
        QSignalSpy extraCredsSpy(&session, &SessionManager::additionalCredentialsRequired);
        QSignalSpy authOkSpy(&session, &SessionManager::authSucceeded);
        QSignalSpy authFailSpy(&session, &SessionManager::authFailed);
        QSignalSpy treesSpy(&session, &SessionManager::connectionTreesReady);
        QSignalSpy stateSpy(&session, &SessionManager::connectionStateChanged);
        QSignalSpy clipSpy(&session, &SessionManager::remoteClipboardChanged);

        // Phase A: Probe + password triggers 403 INSUFFICIENT_CREDENTIALS (TOTP)
        ServerProfile profile;
        profile.id = QStringLiteral("e2e-profile");
        profile.name = QStringLiteral("Local E2E");
        profile.baseUrl = baseUrl;
        profile.username = QStringLiteral("tester");
        session.addOrUpdateProfile(profile);
        session.probeAndLogin(profile, QStringLiteral("secret"));

        QTRY_COMPARE_WITH_TIMEOUT(extraCredsSpy.count(), 1, 5000);
        const auto fields = qvariant_cast<QVector<AuthField>>(extraCredsSpy.at(0).at(1));
        QCOMPARE(fields.size(), 1);
        QCOMPARE(fields[0].name, QStringLiteral("guac-totp"));
        QCOMPARE(fields[0].type, QStringLiteral("GUAC_TOTP_CODE"));

        // Phase B: Submit TOTP -> succeeds + fetches connection tree
        session.submitExtraAuthFields(baseUrl, {
            {QStringLiteral("username"), QStringLiteral("tester")},
            {QStringLiteral("password"), QStringLiteral("secret")},
            {QStringLiteral("guac-totp"), QStringLiteral("123456")},
        });
        QTRY_COMPARE_WITH_TIMEOUT(treesSpy.count(), 1, 5000);
        QCOMPARE(authFailSpy.count(), 0);
        QCOMPARE(authOkSpy.count(), 1);
        QVERIFY(mockServer.treeAuthHeaderOk);
        QCOMPARE(mockServer.tokenRequestCount, 2);

        const auto trees = qvariant_cast<QVector<ConnectionGroupNode>>(treesSpy.at(0).at(0));
        QCOMPARE(trees.size(), 1);
        QCOMPARE(trees[0].childConnections.size(), 2);
        const ConnectionNode targetConn = trees[0].childConnections.at(0);
        QCOMPARE(targetConn.identifier, QStringLiteral("42"));
        QCOMPARE(targetConn.protocol, QStringLiteral("rdp"));

        // Phase C: Connect WebSocket tunnel + verify rendered PNG frame + sync reply
        session.connectToConnection(targetConn, QSize(1280, 720), 96);
        QTRY_VERIFY_WITH_TIMEOUT(
            session.connectionState() == SessionManager::ConnectionState::Connected,
            5000);
        QVERIFY(mockServer.wsParamsOk);
        QVERIFY(mockServer.wsSubprotocolOk);
        QTRY_VERIFY_WITH_TIMEOUT(mockServer.hasInstruction(QStringLiteral("sync"), {QStringLiteral("1000")}), 5000);

        const QImage frame = session.display()->renderComposite();
        QCOMPARE(frame.size(), QSize(16, 16));
        QCOMPARE(frame.pixelColor(2, 2), QColor(255, 110, 20, 255));

        // Phase D: 2-chunk UTF-8 + astral emoji clipboard requires 3 OK acks (open + 2 blobs)
        const QString remoteClip = QStringLiteral("Hello ") + QString::fromUcs4(U"\U0001F30D", 1) + QStringLiteral(" DuoGuac!");
        const QByteArray clipUtf8 = remoteClip.toUtf8();
        const QByteArray clipPart1 = clipUtf8.left(8);
        const QByteArray clipPart2 = clipUtf8.mid(8);

        mockServer.sendTunnelInstruction(QStringLiteral("clipboard"), {QStringLiteral("10"), QStringLiteral("text/plain")});
        mockServer.sendTunnelInstruction(QStringLiteral("blob"), {QStringLiteral("10"), QString::fromLatin1(clipPart1.toBase64())});
        mockServer.sendTunnelInstruction(QStringLiteral("blob"), {QStringLiteral("10"), QString::fromLatin1(clipPart2.toBase64())});
        mockServer.sendTunnelInstruction(QStringLiteral("end"), {QStringLiteral("10")});

        QTRY_COMPARE_WITH_TIMEOUT(clipSpy.count(), 1, 5000);
        QCOMPARE(clipSpy.at(0).at(0).toString(), remoteClip);
        QTRY_COMPARE_WITH_TIMEOUT(mockServer.countAcksForStream(QStringLiteral("10")), 3, 5000);

        // Phase E: 2-chunk raw PCM audio requires 3 OK acks (open + 2 blobs)
        const QByteArray pcmChunk(64, '\0');
        mockServer.sendTunnelInstruction(
            QStringLiteral("audio"),
            {QStringLiteral("11"), QStringLiteral("audio/L16;rate=44100,channels=2")});
        mockServer.sendTunnelInstruction(
            QStringLiteral("blob"),
            {QStringLiteral("11"), QString::fromLatin1(pcmChunk.toBase64())});
        mockServer.sendTunnelInstruction(
            QStringLiteral("blob"),
            {QStringLiteral("11"), QString::fromLatin1(pcmChunk.toBase64())});
        mockServer.sendTunnelInstruction(QStringLiteral("end"), {QStringLiteral("11")});

        QTRY_COMPARE_WITH_TIMEOUT(mockServer.countAcksForStream(QStringLiteral("11")), 3, 5000);

        // Phase F: Client input -> server WebSocket instructions
        session.sendPointerAbsolute(10, 12, 1);
        session.sendKeyEvents(buildChordEvents(true, false, false, false, 0, U'c'));
        const QString outgoingClip = QStringLiteral("FromDuo ") + QString::fromUcs4(U"\U0001F4CB", 1);
        session.sendClipboardText(outgoingClip, false);

        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("mouse"),
                {QStringLiteral("10"), QStringLiteral("12"), QStringLiteral("1")}),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("key"),
                {QString::number(keysym::ControlL), QStringLiteral("1")}),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("key"),
                {QString::number(0x63u), QStringLiteral("1")}),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("clipboard"),
                {QStringLiteral("0"), QStringLiteral("text/plain")}),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("blob"),
                {QStringLiteral("0"), QString::fromLatin1(outgoingClip.toUtf8().toBase64())}),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(QStringLiteral("end"), {QStringLiteral("0")}),
            5000);

        // Delayed Send & Paste transmits clipboard before Ctrl+V chord, and resizeRemoteDisplay sends size.
        mockServer.receivedInstructions.clear();
        session.sendClipboardText(QStringLiteral("paste-me"), true);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(QStringLiteral("clipboard"))
                && mockServer.hasInstruction(QStringLiteral("end")),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("key"),
                {QString::number(keysym::ControlL), QStringLiteral("1")}),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("key"),
                {QString::number(0x76u), QStringLiteral("1")}),
            5000);

        mockServer.receivedInstructions.clear();
        session.resizeRemoteDisplay(QSize(1024, 768));
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("size"),
                {QStringLiteral("1024"), QStringLiteral("768")}),
            5000);

        // Phase G: Server protocol error keeps real error message and does NOT emit "Session ended by server"
        const qsizetype stateCountBeforeError = stateSpy.count();
        mockServer.sendTunnelInstruction(
            QStringLiteral("error"),
            {QStringLiteral("Upstream error"), QString::number(static_cast<int>(GuacStatusCode::UpstreamNotFound))});

        QTRY_VERIFY_WITH_TIMEOUT(stateSpy.count() > stateCountBeforeError, 5000);
        bool sawUpstreamError = false;
        bool sawCleanEnded = false;
        for (qsizetype i = stateCountBeforeError; i < stateSpy.count(); ++i) {
            const QString msg = stateSpy.at(i).at(1).toString();
            if (msg.contains(QLatin1String("Upstream error"))) {
                sawUpstreamError = true;
            }
            if (msg == QLatin1String("Session ended by server")) {
                sawCleanEnded = true;
            }
        }
        QVERIFY(sawUpstreamError);
        QVERIFY(!sawCleanEnded);

        session.disconnectSession();
    }

    void bareHostPortAutoProbeSavedCredsAndRequiredPasscode()
    {
        QStandardPaths::setTestModeEnabled(true);
        QFile::remove(ProfileStore::defaultFilePath());
        QFile::remove(CredentialStore::defaultFilePath());

        MockGuacServer mockServer;
        mockServer.requireTotp = false;
        mockServer.sendRequiredOnConnect = true;
        QVERIFY(mockServer.start());

        const QString bareAddress = QStringLiteral("127.0.0.1:%1").arg(mockServer.port());

        // 1) Bare host:port auto-probes HTTPS->HTTP and prompts for credentials once.
        SessionManager session1;
        QSignalSpy credsReqSpy1(&session1, &SessionManager::serverCredentialsRequired);
        QSignalSpy treesSpy1(&session1, &SessionManager::connectionTreesReady);
        QSignalSpy authFailSpy1(&session1, &SessionManager::authFailed);

        const ServerProfile created = session1.findOrCreateProfileForAddress(bareAddress);
        QVERIFY(!created.id.isEmpty());
        session1.connectToServer(created, false);

        QTRY_COMPARE_WITH_TIMEOUT(credsReqSpy1.count(), 1, 8000);
        const ServerProfile promptedProfile = qvariant_cast<ServerProfile>(credsReqSpy1.at(0).at(0));
        const QString resolvedBaseUrl = credsReqSpy1.at(0).at(1).toString();
        QVERIFY(resolvedBaseUrl.startsWith(QLatin1String("http://127.0.0.1:")));
        QVERIFY(resolvedBaseUrl.endsWith(QLatin1String("/guacamole"))
            || resolvedBaseUrl.endsWith(QLatin1String("/guacamole/")));

        session1.loginWithCredentials(
            promptedProfile,
            resolvedBaseUrl,
            QStringLiteral("tester"),
            QStringLiteral("secret"),
            true);
        QTRY_COMPARE_WITH_TIMEOUT(treesSpy1.count(), 1, 5000);
        QCOMPARE(authFailSpy1.count(), 0);
        QVERIFY(session1.hasSavedCredentials(created.id));

        // 2) Fresh SessionManager reuses saved backend credentials without prompting,
        //    then handles a device-level 'required' passcode prompt before sync.
        SessionManager session2;
        QSignalSpy credsReqSpy2(&session2, &SessionManager::serverCredentialsRequired);
        QSignalSpy treesSpy2(&session2, &SessionManager::connectionTreesReady);
        QSignalSpy paramReqSpy2(&session2, &SessionManager::connectionParametersRequired);

        const ServerProfile matched = session2.findOrCreateProfileForAddress(bareAddress);
        QCOMPARE(matched.id, created.id);
        session2.connectToServer(matched, false);

        QTRY_COMPARE_WITH_TIMEOUT(treesSpy2.count(), 1, 5000);
        QCOMPARE(credsReqSpy2.count(), 0);

        const auto trees = qvariant_cast<QVector<ConnectionGroupNode>>(treesSpy2.at(0).at(0));
        const ConnectionNode targetConn = trees.at(0).childConnections.at(0);
        session2.connectToConnection(targetConn, QSize(1280, 720), 96);

        QTRY_COMPARE_WITH_TIMEOUT(paramReqSpy2.count(), 1, 5000);
        QCOMPARE(paramReqSpy2.at(0).at(0).toStringList(), QStringList{QStringLiteral("password")});

        session2.sendRequiredParameters({{QStringLiteral("password"), QStringLiteral("device-pass-99")}});
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("argv"),
                {QStringLiteral("0"), QStringLiteral("text/plain"), QStringLiteral("password")}),
            5000);
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("blob"),
                {QStringLiteral("0"), QString::fromLatin1(QByteArray("device-pass-99").toBase64())}),
            5000);

        mockServer.sendInitialDisplayFrame();
        QTRY_VERIFY_WITH_TIMEOUT(
            session2.connectionState() == SessionManager::ConnectionState::Connected,
            5000);

        // 2b) Disconnect, then connect a second device on the same SessionManager cleanly.
        session2.disconnectSession();
        QCOMPARE(session2.connectionState(), SessionManager::ConnectionState::Disconnected);

        mockServer.receivedInstructions.clear();
        const ConnectionNode secondConn = trees.at(0).childConnections.at(1);
        QCOMPARE(secondConn.identifier, QStringLiteral("43"));
        session2.connectToConnection(secondConn, QSize(1280, 720), 96);

        QTRY_COMPARE_WITH_TIMEOUT(paramReqSpy2.count(), 2, 5000);
        session2.sendRequiredParameters({{QStringLiteral("password"), QStringLiteral("second-pass-43")}});
        QTRY_VERIFY_WITH_TIMEOUT(
            mockServer.hasInstruction(
                QStringLiteral("blob"),
                {QStringLiteral("0"), QString::fromLatin1(QByteArray("second-pass-43").toBase64())}),
            5000);
        mockServer.sendInitialDisplayFrame();
        QTRY_VERIFY_WITH_TIMEOUT(
            session2.connectionState() == SessionManager::ConnectionState::Connected,
            5000);

        // 3) Rejected saved credentials fall back cleanly to credential prompt instead of failing silently.
        session2.saveCredentials(matched.id, QStringLiteral("tester"), QStringLiteral("wrong-password"));
        session2.connectToServer(matched, false);
        QTRY_COMPARE_WITH_TIMEOUT(credsReqSpy2.count(), 1, 5000);
        QVERIFY(credsReqSpy2.at(0).at(2).toString().contains(QLatin1String("rejected")));

        session2.disconnectSession();
        QFile::remove(ProfileStore::defaultFilePath());
        QFile::remove(CredentialStore::defaultFilePath());
    }
};

QTEST_MAIN(TestE2eSession)
#include "test_e2e_session.moc"
