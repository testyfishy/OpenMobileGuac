#include "core/GuacInstruction.h"
#include "core/GuacKeysyms.h"
#include "core/GuacModels.h"
#include "core/GuacParser.h"
#include "session/GuacClient.h"
#include "session/GuacDisplay.h"
#include "ui/ControlDeckWidget.h"
#include "ui/DualScreenManager.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/SessionManager.h"
#include "ui/TouchKeyboardWidget.h"

#include <QApplication>
#include <QBuffer>
#include <QColor>
#include <QCryptographicHash>
#include <QDir>
#include <QHostAddress>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QMap>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QUrlQuery>
#include <QtEndian>
#include <QtTest/QTest>

#include <cstring>
#include <memory>
#include <random>

using namespace duoguac;

namespace {

void resetTestConfigDir()
{
    const QString dirPath = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    if (!dirPath.isEmpty()) {
        QDir(dirPath).removeRecursively();
    }
}

class ChaosMockGuacServer : public QObject {
    Q_OBJECT

public:
    struct DeviceSpec {
        QString id;
        QString name;
        QString protocol = QStringLiteral("rdp");
        bool requirePasscode = false;
    };

    explicit ChaosMockGuacServer(QObject* parent = nullptr)
        : QObject(parent)
    {
        connect(&server_, &QTcpServer::newConnection, this, &ChaosMockGuacServer::onNewConnection);
        parser_.onInstruction = [this](GuacInstruction instr) {
            receivedInstructions.append(std::move(instr));
        };
    }

    ~ChaosMockGuacServer() override
    {
        abortActiveSocket();
        server_.close();
    }

    bool start()
    {
        return server_.listen(QHostAddress::LocalHost, 0);
    }

    quint16 port() const
    {
        return server_.serverPort();
    }

    QString address() const
    {
        return QStringLiteral("127.0.0.1:%1").arg(server_.serverPort());
    }

    bool hasOpenTunnel() const
    {
        return !wsSocket_.isNull() && wsSocket_->state() == QAbstractSocket::ConnectedState;
    }

    void abortActiveSocket()
    {
        if (!wsSocket_.isNull()) {
            wsSocket_->abort();
            wsSocket_.clear();
        }
    }

    void sendTunnelInstruction(const QString& opcode, const QStringList& args = {})
    {
        if (wsSocket_.isNull() || wsSocket_->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        sendWsFrame(wsSocket_, 0x81, serializeInstruction(opcode, args).toUtf8());
    }

    void sendInitialDisplayFrame(qint64 syncTs = 1000)
    {
        sendTunnelInstruction(QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("32"), QStringLiteral("32")});

        QImage patch(8, 8, QImage::Format_ARGB32);
        patch.fill(QColor(60, 140, 230, 255));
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
        sendTunnelInstruction(QStringLiteral("sync"), {QString::number(syncTs)});
    }

    void sendAudioBurst(int streamIdx = 1)
    {
        const QString idxStr = QString::number(streamIdx);
        sendTunnelInstruction(QStringLiteral("audio"), {idxStr, QStringLiteral("audio/L16;rate=16000,channels=1")});
        QByteArray pcm(320, '\0');
        sendTunnelInstruction(QStringLiteral("blob"), {idxStr, QString::fromLatin1(pcm.toBase64())});
        sendTunnelInstruction(QStringLiteral("end"), {idxStr});
    }

    void sendClipboardMessage(const QString& text, int streamIdx = 2)
    {
        const QString idxStr = QString::number(streamIdx);
        sendTunnelInstruction(QStringLiteral("clipboard"), {idxStr, QStringLiteral("text/plain")});
        sendTunnelInstruction(QStringLiteral("blob"), {idxStr, QString::fromLatin1(text.toUtf8().toBase64())});
        sendTunnelInstruction(QStringLiteral("end"), {idxStr});
    }

    void sendServerError(const QString& reason, int code)
    {
        sendTunnelInstruction(QStringLiteral("error"), {reason, QString::number(code)});
    }

    void sendServerDisconnect()
    {
        sendTunnelInstruction(QStringLiteral("disconnect"), {});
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

    QString serverToken = QStringLiteral("tok-server-a");
    QString expectedUser = QStringLiteral("tester");
    QString expectedPassword = QStringLiteral("secret");
    bool requireTotp = false;
    QString expectedTotp = QStringLiteral("654321");
    int httpDelayMs = 0;
    QVector<DeviceSpec> devices;
    QString lastConnectedDeviceId;
    int wsConnectCount = 0;
    int restRequestCount = 0;
    QVector<GuacInstruction> receivedInstructions;

private:
    struct ConnState {
        QByteArray rxBuf;
        bool wsMode = false;
    };

    bool deviceRequiresPasscode(const QString& id) const
    {
        for (const DeviceSpec& d : devices) {
            if (d.id == id) {
                return d.requirePasscode;
            }
        }
        return false;
    }

    QByteArray buildTreeJson() const
    {
        QJsonArray arr;
        int idx = 0;
        for (const DeviceSpec& d : devices) {
            QJsonObject obj;
            obj.insert(QStringLiteral("identifier"), d.id);
            obj.insert(QStringLiteral("parentIdentifier"), QStringLiteral("ROOT"));
            obj.insert(QStringLiteral("name"), d.name);
            obj.insert(QStringLiteral("protocol"), d.protocol);
            obj.insert(QStringLiteral("activeConnections"), idx % 2);
            arr.append(obj);
            ++idx;
        }
        QJsonObject root;
        root.insert(QStringLiteral("identifier"), QStringLiteral("ROOT"));
        root.insert(QStringLiteral("name"), QStringLiteral("ROOT"));
        root.insert(QStringLiteral("type"), QStringLiteral("ORGANIZATIONAL"));
        root.insert(QStringLiteral("childConnections"), arr);
        return QJsonDocument(root).toJson(QJsonDocument::Compact);
    }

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
        if (!state.rxBuf.isEmpty() && static_cast<unsigned char>(state.rxBuf.at(0)) == 0x16) {
            sock->abort();
            return;
        }
        const qsizetype hdrEnd = state.rxBuf.indexOf("\r\n\r\n");
        if (hdrEnd < 0) {
            return;
        }

        const QList<QByteArray> lines = state.rxBuf.left(hdrEnd).split('\n');
        if (lines.isEmpty()) {
            return;
        }

        const QList<QByteArray> parts = lines.first().trimmed().split(' ');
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
                headers.insert(
                    QString::fromLatin1(line.left(colon)).trimmed().toLower(),
                    QString::fromLatin1(line.mid(colon + 1)).trimmed());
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

        ++restRequestCount;
        if (httpDelayMs > 0) {
            QPointer<QTcpSocket> safeSock(sock);
            QTimer::singleShot(httpDelayMs, this, [this, safeSock, method, target, headers, body]() {
                if (safeSock.isNull() || safeSock->state() != QAbstractSocket::ConnectedState) {
                    return;
                }
                handleHttpRest(safeSock, method, target, headers, body);
            });
            return;
        }

        handleHttpRest(sock, method, target, headers, body);
    }

    static void sendHttpJson(QTcpSocket* sock, int status, const QByteArray& reason, const QByteArray& jsonBody)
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
            const QUrlQuery form(QString::fromUtf8(body));
            const QString user = form.queryItemValue(QStringLiteral("username"));
            const QString pass = form.queryItemValue(QStringLiteral("password"));
            const QString totp = form.queryItemValue(QStringLiteral("guac-totp"));
            if (user == expectedUser && pass == expectedPassword) {
                if (!requireTotp || totp == expectedTotp) {
                    QJsonObject okObj;
                    okObj.insert(QStringLiteral("authToken"), serverToken);
                    okObj.insert(QStringLiteral("username"), expectedUser);
                    okObj.insert(QStringLiteral("dataSource"), QStringLiteral("postgresql"));
                    okObj.insert(QStringLiteral("availableDataSources"), QJsonArray{QStringLiteral("postgresql")});
                    sendHttpJson(sock, 200, "OK", QJsonDocument(okObj).toJson(QJsonDocument::Compact));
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
            if (headers.value(QStringLiteral("guacamole-token")) == serverToken) {
                sendHttpJson(sock, 200, "OK", buildTreeJson());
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
        const QString token = q.queryItemValue(QStringLiteral("token"));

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
        ++wsConnectCount;
        lastConnectedDeviceId = guacId;

        if (token != serverToken) {
            sendServerError(QStringLiteral("Token mismatch"), 516);
            return;
        }

        sendTunnelInstruction(QString(), {QStringLiteral("chaos-uuid-%1").arg(wsConnectCount)});
        if (deviceRequiresPasscode(guacId)) {
            sendTunnelInstruction(QStringLiteral("required"), {QStringLiteral("password")});
        } else {
            sendInitialDisplayFrame(1000 + wsConnectCount);
        }

        if (!state.rxBuf.isEmpty()) {
            consumeWsFrames(sock, state.rxBuf);
        }
    }

    static void sendWsFrame(QTcpSocket* sock, quint8 firstByte, const QByteArray& payload)
    {
        if (sock == nullptr || sock->state() != QAbstractSocket::ConnectedState) {
            return;
        }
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

QWidget* findSingleScreenWindow()
{
    for (QWidget* w : QApplication::topLevelWidgets()) {
        if (w->findChild<ControlDeckWidget*>() != nullptr
            && w->findChild<RemoteDisplayWidget*>() != nullptr) {
            return w;
        }
    }
    return nullptr;
}

QPushButton* findButtonByText(QWidget* root, const QString& text)
{
    if (root == nullptr) {
        return nullptr;
    }
    for (QPushButton* btn : root->findChildren<QPushButton*>()) {
        if (btn->text() == text) {
            return btn;
        }
    }
    return nullptr;
}

QPushButton* findTopPromptButton(const QString& objectName)
{
    for (QWidget* w : QApplication::topLevelWidgets()) {
        if (auto* btn = w->findChild<QPushButton*>(objectName)) {
            return btn;
        }
    }
    return nullptr;
}

QTreeWidgetItem* findConnectionItem(QTreeWidget* tree, const QString& name)
{
    if (tree == nullptr) {
        return nullptr;
    }
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = tree->topLevelItem(i);
        if (item->text(0) == name) {
            return item;
        }
    }
    return nullptr;
}

} // namespace

class TestMultiServerStress : public QObject {
    Q_OBJECT

private slots:
    void multiServerSwitchCancelsStaleSlowRequests()
    {
        QStandardPaths::setTestModeEnabled(true);
        resetTestConfigDir();

        ChaosMockGuacServer serverA;
        serverA.serverToken = QStringLiteral("tok-fast-a");
        serverA.expectedPassword = QStringLiteral("passA");
        serverA.devices = {
            {QStringLiteral("a-1"), QStringLiteral("ServerA Box"), QStringLiteral("rdp"), false},
        };
        QVERIFY(serverA.start());

        ChaosMockGuacServer serverB;
        serverB.serverToken = QStringLiteral("tok-totp-b");
        serverB.expectedPassword = QStringLiteral("passB");
        serverB.requireTotp = true;
        serverB.devices = {
            {QStringLiteral("b-1"), QStringLiteral("ServerB TOTP Box"), QStringLiteral("vnc"), false},
        };
        QVERIFY(serverB.start());

        ChaosMockGuacServer serverC;
        serverC.serverToken = QStringLiteral("tok-slow-c");
        serverC.expectedPassword = QStringLiteral("passC");
        serverC.httpDelayMs = 260;
        serverC.devices = {
            {QStringLiteral("c-1"), QStringLiteral("Slow C Box"), QStringLiteral("ssh"), false},
        };
        QVERIFY(serverC.start());

        SessionManager session;
        ServerProfile profA = session.findOrCreateProfileForAddress(serverA.address());
        profA.username = QStringLiteral("tester");
        session.addOrUpdateProfile(profA);
        ServerProfile profB = session.findOrCreateProfileForAddress(serverB.address());
        profB.username = QStringLiteral("tester");
        session.addOrUpdateProfile(profB);
        ServerProfile profC = session.findOrCreateProfileForAddress(serverC.address());
        profC.username = QStringLiteral("tester");
        session.addOrUpdateProfile(profC);

        QSignalSpy treesSpy(&session, &SessionManager::connectionTreesReady);
        QSignalSpy authOkSpy(&session, &SessionManager::authSucceeded);
        QSignalSpy extraAuthSpy(&session, &SessionManager::additionalCredentialsRequired);

        // Start slow C -> switch rapidly to A -> B -> A mid-flight.
        session.probeAndLogin(profC, QStringLiteral("passC"));
        QTest::qWait(30);
        session.probeAndLogin(profA, QStringLiteral("passA"));
        QTest::qWait(5);
        session.probeAndLogin(profB, QStringLiteral("passB"));
        QTest::qWait(5);
        session.probeAndLogin(profA, QStringLiteral("passA"));

        QTRY_VERIFY_WITH_TIMEOUT(treesSpy.count() >= 1, 5000);
        // Wait past Server C's slow delay to verify late/aborted responses never clobber A.
        QTest::qWait(360);

        QCOMPARE(session.activeProfileId(), profA.id);
        QCOMPARE(session.currentSession().token, serverA.serverToken);
        QCOMPARE(extraAuthSpy.count(), 0);
        QCOMPARE(authOkSpy.count(), 1);
        QCOMPARE(treesSpy.count(), 1);

        const auto trees = qvariant_cast<QVector<ConnectionGroupNode>>(treesSpy.last().at(0));
        QCOMPARE(trees.size(), 1);
        QCOMPARE(trees.at(0).childConnections.size(), 1);
        QCOMPARE(trees.at(0).childConnections.at(0).name, QStringLiteral("ServerA Box"));
    }

    void rapidDeviceSwitchingAcrossMultipleServersWithFullUi()
    {
        QStandardPaths::setTestModeEnabled(true);
        resetTestConfigDir();

        ChaosMockGuacServer serverA;
        serverA.serverToken = QStringLiteral("tok-ui-a");
        serverA.expectedPassword = QStringLiteral("passA");
        serverA.devices = {
            {QStringLiteral("a-1"), QStringLiteral("Alpha Desktop"), QStringLiteral("rdp"), false},
            {QStringLiteral("a-2"), QStringLiteral("Alpha Gate"), QStringLiteral("ssh"), true},
            {QStringLiteral("a-3"), QStringLiteral("Alpha Secondary"), QStringLiteral("vnc"), true},
        };
        QVERIFY(serverA.start());

        ChaosMockGuacServer serverB;
        serverB.serverToken = QStringLiteral("tok-ui-b");
        serverB.expectedPassword = QStringLiteral("passB");
        serverB.devices = {
            {QStringLiteral("b-1"), QStringLiteral("Beta Workstation"), QStringLiteral("rdp"), true},
            {QStringLiteral("b-2"), QStringLiteral("Beta Bastion"), QStringLiteral("ssh"), false},
        };
        QVERIFY(serverB.start());

        SessionManager session;
        DualScreenManager::Options opts;
        opts.forceSingleScreen = true;
        opts.initialTab = QStringLiteral("servers");
        DualScreenManager manager(&session, opts);
        manager.show();

        QWidget* win = findSingleScreenWindow();
        QVERIFY(win != nullptr);
        auto* deck = win->findChild<ControlDeckWidget*>();
        QVERIFY(deck != nullptr);
        auto* addrEdit = deck->findChild<QLineEdit*>(QStringLiteral("serverAddressEdit"));
        auto* connectBtn = deck->findChild<QPushButton*>(QStringLiteral("serverConnectButton"));
        auto* tree = deck->findChild<QTreeWidget*>(QStringLiteral("connectionTree"));
        auto* openDeviceBtn = findButtonByText(deck, QStringLiteral("Open Device"));
        auto* disconnectBtn = findButtonByText(deck, QStringLiteral("Disconnect"));
        QVERIFY(addrEdit != nullptr);
        QVERIFY(connectBtn != nullptr);
        QVERIFY(tree != nullptr);
        QVERIFY(openDeviceBtn != nullptr);
        QVERIFY(disconnectBtn != nullptr);

        QSignalSpy paramSpy(&session, &SessionManager::connectionParametersRequired);

        // Connect to Server A via UI login flow (saving creds).
        addrEdit->setText(serverA.address());
        connectBtn->click();
        auto* loginPass = deck->findChild<QLineEdit*>(QStringLiteral("loginPassEdit"));
        auto* loginUser = deck->findChild<QLineEdit*>(QStringLiteral("loginUserEdit"));
        auto* loginSubmit = deck->findChild<QPushButton*>(QStringLiteral("loginSubmitButton"));
        QVERIFY(loginPass != nullptr);
        QVERIFY(loginUser != nullptr);
        QVERIFY(loginSubmit != nullptr);

        QTRY_VERIFY_WITH_TIMEOUT(loginUser->isVisible(), 4000);
        loginUser->setText(QStringLiteral("tester"));
        loginPass->setText(QStringLiteral("passA"));
        loginSubmit->click();

        QTRY_COMPARE_WITH_TIMEOUT(tree->topLevelItemCount(), 3, 5000);

        // 1) Connect Alpha Desktop via two-tap click -> wait Connected.
        QTreeWidgetItem* itemA1 = findConnectionItem(tree, QStringLiteral("Alpha Desktop"));
        QVERIFY(itemA1 != nullptr);
        emit tree->itemClicked(itemA1, 0);
        emit tree->itemClicked(itemA1, 0);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);
        QCOMPARE(serverA.lastConnectedDeviceId, QStringLiteral("a-1"));

        // 2) Switch directly WITHOUT clicking Disconnect to Alpha Gate (passcode required).
        QTreeWidgetItem* itemA2 = findConnectionItem(tree, QStringLiteral("Alpha Gate"));
        QVERIFY(itemA2 != nullptr);
        emit tree->itemDoubleClicked(itemA2, 0);
        QTRY_COMPARE_WITH_TIMEOUT(paramSpy.count(), 1, 5000);
        QVERIFY(findTopPromptButton(QStringLiteral("topPromptConnectButton")) != nullptr);

        // Call swapScreens() while passcode prompt is active (exercises tearDownWindows + hideDevicePasscodePrompt).
        manager.swapScreens();
        QVERIFY(findTopPromptButton(QStringLiteral("topPromptConnectButton")) == nullptr);

        // Reconnect Alpha Gate via Open Device -> type passcode with TouchKeyboardWidget + Return.
        win = findSingleScreenWindow();
        QVERIFY(win != nullptr);
        deck = win->findChild<ControlDeckWidget*>();
        tree = deck->findChild<QTreeWidget*>(QStringLiteral("connectionTree"));
        openDeviceBtn = findButtonByText(deck, QStringLiteral("Open Device"));
        disconnectBtn = findButtonByText(deck, QStringLiteral("Disconnect"));
        addrEdit = deck->findChild<QLineEdit*>(QStringLiteral("serverAddressEdit"));
        connectBtn = deck->findChild<QPushButton*>(QStringLiteral("serverConnectButton"));
        itemA2 = findConnectionItem(tree, QStringLiteral("Alpha Gate"));
        tree->setCurrentItem(itemA2);
        openDeviceBtn->click();
        QTRY_COMPARE_WITH_TIMEOUT(paramSpy.count(), 2, 5000);

        auto* mgrKb = deck->findChild<TouchKeyboardWidget*>();
        QVERIFY(mgrKb != nullptr);
        mgrKb->pressCharKey(U'p');
        mgrKb->pressCharKey(U'w');
        mgrKb->pressNamedKey(keysym::Return);
        QTRY_VERIFY_WITH_TIMEOUT(serverA.hasInstruction(QStringLiteral("blob")), 5000);
        serverA.sendInitialDisplayFrame(2000);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);

        // 3) Click Disconnect -> double-tap Alpha Secondary -> cancel prompt -> immediately select Alpha Desktop.
        disconnectBtn->click();
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Disconnected, 5000);

        QTreeWidgetItem* itemA3 = findConnectionItem(tree, QStringLiteral("Alpha Secondary"));
        QVERIFY(itemA3 != nullptr);
        emit tree->itemClicked(itemA3, 0);
        emit tree->itemClicked(itemA3, 0);
        QTRY_COMPARE_WITH_TIMEOUT(paramSpy.count(), 3, 5000);

        // Switch directly from passcode-prompted a-3 to a-1 (must hide old prompt and open a-1 cleanly).
        emit tree->itemDoubleClicked(itemA1, 0);
        if (QPushButton* stalePromptBtn = findTopPromptButton(QStringLiteral("topPromptConnectButton"))) {
            QVERIFY(!stalePromptBtn->isVisible());
        }
        QTRY_VERIFY_WITH_TIMEOUT(findTopPromptButton(QStringLiteral("topPromptConnectButton")) == nullptr, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);
        QCOMPARE(serverA.lastConnectedDeviceId, QStringLiteral("a-1"));

        // 4) Cancel passcode prompt on Alpha Secondary via UI button, then switch directly to Server B.
        emit tree->itemDoubleClicked(itemA3, 0);
        QTRY_COMPARE_WITH_TIMEOUT(paramSpy.count(), 4, 5000);
        QPushButton* cancelPromptBtn = findTopPromptButton(QStringLiteral("topPromptCancelButton"));
        QVERIFY(cancelPromptBtn != nullptr);
        cancelPromptBtn->click();
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Disconnected, 5000);

        // Switch directly to Server B while staying in same SessionManager + UI.
        emit tree->itemDoubleClicked(itemA3, 0);
        QTRY_COMPARE_WITH_TIMEOUT(paramSpy.count(), 5, 5000);

        addrEdit->setText(serverB.address());
        connectBtn->click();
        QTRY_VERIFY_WITH_TIMEOUT(loginUser->isVisible(), 4000);
        loginUser->setText(QStringLiteral("tester"));
        loginPass->setText(QStringLiteral("passB"));
        loginSubmit->click();

        QTRY_VERIFY_WITH_TIMEOUT(findConnectionItem(tree, QStringLiteral("Beta Bastion")) != nullptr, 5000);
        QVERIFY(!serverA.hasOpenTunnel());
        QVERIFY(findTopPromptButton(QStringLiteral("topPromptConnectButton")) == nullptr);

        QTreeWidgetItem* itemB2 = findConnectionItem(tree, QStringLiteral("Beta Bastion"));
        emit tree->itemDoubleClicked(itemB2, 0);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);
        QCOMPARE(serverB.lastConnectedDeviceId, QStringLiteral("b-2"));
    }

    void forgetActiveServerWhileConnectedAndStreaming()
    {
        QStandardPaths::setTestModeEnabled(true);
        resetTestConfigDir();

        ChaosMockGuacServer serverA;
        serverA.serverToken = QStringLiteral("tok-forget-a");
        serverA.devices = {{QStringLiteral("fa-1"), QStringLiteral("ForgetMe Box"), QStringLiteral("rdp"), false}};
        QVERIFY(serverA.start());

        ChaosMockGuacServer serverB;
        serverB.serverToken = QStringLiteral("tok-forget-b");
        serverB.devices = {{QStringLiteral("fb-1"), QStringLiteral("NextServer Box"), QStringLiteral("vnc"), false}};
        QVERIFY(serverB.start());

        SessionManager session;
        DualScreenManager::Options opts;
        opts.forceSingleScreen = true;
        opts.initialTab = QStringLiteral("servers");
        DualScreenManager manager(&session, opts);
        manager.show();

        QWidget* win = findSingleScreenWindow();
        auto* deck = win->findChild<ControlDeckWidget*>();
        auto* addrEdit = deck->findChild<QLineEdit*>(QStringLiteral("serverAddressEdit"));
        auto* connectBtn = deck->findChild<QPushButton*>(QStringLiteral("serverConnectButton"));
        auto* forgetBtn = deck->findChild<QPushButton*>(QStringLiteral("forgetServerButton"));
        auto* tree = deck->findChild<QTreeWidget*>(QStringLiteral("connectionTree"));
        QVERIFY(forgetBtn != nullptr);

        const ServerProfile profA = session.findOrCreateProfileForAddress(serverA.address());
        session.saveCredentials(profA.id, QStringLiteral("tester"), QStringLiteral("secret"));
        const ServerProfile profB = session.findOrCreateProfileForAddress(serverB.address());
        session.saveCredentials(profB.id, QStringLiteral("tester"), QStringLiteral("secret"));

        addrEdit->setText(serverA.address());
        connectBtn->click();
        QTRY_VERIFY_WITH_TIMEOUT(findConnectionItem(tree, QStringLiteral("ForgetMe Box")) != nullptr, 5000);

        emit tree->itemDoubleClicked(findConnectionItem(tree, QStringLiteral("ForgetMe Box")), 0);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);

        serverA.sendAudioBurst();
        serverA.sendClipboardMessage(QStringLiteral("streamed-before-forget"));
        serverA.sendInitialDisplayFrame(2500);
        QCoreApplication::processEvents();

        QSignalSpy stateSpy(&session, &SessionManager::connectionStateChanged);
        forgetBtn->click();

        QCOMPARE(session.connectionState(), SessionManager::ConnectionState::Disconnected);
        QVERIFY(session.activeProfileId().isEmpty());
        QCOMPARE(tree->topLevelItemCount(), 0);
        QTest::qWait(250);
        QVERIFY(session.connectionState() == SessionManager::ConnectionState::Disconnected);
        for (const auto& callArgs : stateSpy) {
            const auto st = callArgs.at(0).value<SessionManager::ConnectionState>();
            QVERIFY(st != SessionManager::ConnectionState::Reconnecting);
        }

        // Cleanly connect to Server B right after forgetting Server A.
        addrEdit->setText(serverB.address());
        connectBtn->click();
        QTRY_VERIFY_WITH_TIMEOUT(findConnectionItem(tree, QStringLiteral("NextServer Box")) != nullptr, 5000);
        emit tree->itemDoubleClicked(findConnectionItem(tree, QStringLiteral("NextServer Box")), 0);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);
        QCOMPARE(serverB.lastConnectedDeviceId, QStringLiteral("fb-1"));
    }

    void serverDropsErrorsAndSynchronousReconnect()
    {
        QStandardPaths::setTestModeEnabled(true);
        resetTestConfigDir();

        ChaosMockGuacServer server;
        server.serverToken = QStringLiteral("tok-drop");
        server.devices = {
            {QStringLiteral("d-1"), QStringLiteral("Primary"), QStringLiteral("rdp"), false},
            {QStringLiteral("d-2"), QStringLiteral("Backup"), QStringLiteral("vnc"), false},
        };
        QVERIFY(server.start());

        SessionManager session;
        const ServerProfile prof = session.findOrCreateProfileForAddress(server.address());
        session.saveCredentials(prof.id, QStringLiteral("tester"), QStringLiteral("secret"));
        QSignalSpy treesSpy(&session, &SessionManager::connectionTreesReady);
        session.connectToServer(prof, false);
        QTRY_COMPARE_WITH_TIMEOUT(treesSpy.count(), 1, 5000);

        const ConnectionNode dev1{
            QStringLiteral("postgresql"),
            QStringLiteral("d-1"),
            QStringLiteral("ROOT"),
            QStringLiteral("Primary"),
            QStringLiteral("rdp"),
            0,
            -1,
            {},
            {},
        };
        const ConnectionNode dev2{
            QStringLiteral("postgresql"),
            QStringLiteral("d-2"),
            QStringLiteral("ROOT"),
            QStringLiteral("Backup"),
            QStringLiteral("vnc"),
            0,
            -1,
            {},
            {},
        };

        // 1) Reconnectable protocol error (519 = UpstreamNotFound).
        session.connectToConnection(dev1, QSize(800, 600), 96);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);
        server.sendServerError(
            QStringLiteral("upstream offline"),
            static_cast<int>(GuacStatusCode::UpstreamNotFound));
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Reconnecting, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);

        // 2) Abrupt socket drop mid-session triggers auto-reconnect cleanly.
        server.abortActiveSocket();
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Reconnecting, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);

        // 3) Server-initiated disconnect ends cleanly in Disconnected.
        server.sendServerDisconnect();
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Disconnected, 5000);

        // 4) Non-reconnectable fatal error (769 = ClientUnauthorized) triggers synchronous failover to Backup inside slot!
        session.connectToConnection(dev1, QSize(800, 600), 96);
        QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);

        bool failoverTriggered = false;
        const QMetaObject::Connection conn = connect(
            &session,
            &SessionManager::connectionStateChanged,
            this,
            [&](SessionManager::ConnectionState st) {
                if (st == SessionManager::ConnectionState::Error && !failoverTriggered) {
                    failoverTriggered = true;
                    session.connectToConnection(dev2, QSize(800, 600), 96);
                }
            });

        server.sendServerError(
            QStringLiteral("fatal auth fail"),
            static_cast<int>(GuacStatusCode::ClientUnauthorized));
        QTRY_VERIFY_WITH_TIMEOUT(
            failoverTriggered && session.connectionState() == SessionManager::ConnectionState::Connected,
            5000);
        QCOMPARE(server.lastConnectedDeviceId, QStringLiteral("d-2"));
        disconnect(conn);
    }

    void adversarialProtocolAndDisplayFuzzing()
    {
        GuacClient client;
        QObject::connect(&client, &GuacClient::protocolError, &client, [&client](GuacStatusCode, const QString&) {
            client.reset();
        });
        QObject::connect(&client, &GuacClient::disconnectedByServer, &client, [&client]() {
            client.reset();
        });

        // 1) Self-parenting & mutual cycle layer move protection + oversized layer resize clamping.
        client.processInstruction({QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("9999999"), QStringLiteral("9999999")}});
        client.processInstruction({QStringLiteral("size"), {QStringLiteral("1"), QStringLiteral("32"), QStringLiteral("32")}});
        client.processInstruction({QStringLiteral("size"), {QStringLiteral("2"), QStringLiteral("32"), QStringLiteral("32")}});
        client.processInstruction({QStringLiteral("move"), {QStringLiteral("1"), QStringLiteral("1"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0")}});
        client.processInstruction({QStringLiteral("move"), {QStringLiteral("2"), QStringLiteral("1"), QStringLiteral("10"), QStringLiteral("10"), QStringLiteral("0")}});
        client.processInstruction({QStringLiteral("move"), {QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("5"), QStringLiteral("5"), QStringLiteral("0")}});
        client.processInstruction({QStringLiteral("rect"), {QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("64"), QStringLiteral("64")}});
        client.processInstruction({QStringLiteral("cfill"), {QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("10"), QStringLiteral("20"), QStringLiteral("30"), QStringLiteral("255")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("100")}});

        QVERIFY(client.display().width() <= 16384);
        QVERIFY(client.display().height() <= 16384);
        const QImage comp = client.display().renderComposite();
        Q_UNUSED(comp);

        RemoteDisplayWidget widget;
        widget.resize(400, 300);
        widget.setDisplay(&client.display());
        const QPixmap snap = widget.grab();
        QVERIFY(!snap.isNull());

        // 2) Nested parser packet triggers error -> reset() mid-chunk; trailing size instruction must be ignored.
        client.reset();
        const QString nestedPayload =
            serializeInstruction(QStringLiteral("error"), {QStringLiteral("boom"), QStringLiteral("514")})
            + serializeInstruction(QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("777"), QStringLiteral("555")})
            + serializeInstruction(QStringLiteral("sync"), {QStringLiteral("999")});
        client.processInstruction({QStringLiteral("nest"), {QStringLiteral("4"), nestedPayload}});
        QCOMPARE(client.display().size(), QSize(0, 0));

        // 3) Re-entrant reset() during syncFlush frameReady must not crash.
        bool didResetOnSync = false;
        const QMetaObject::Connection syncConn = QObject::connect(
            &client.display(),
            &GuacDisplay::frameReady,
            &client,
            [&]() {
                if (!didResetOnSync) {
                    didResetOnSync = true;
                    client.reset();
                }
            });
        client.processInstruction({QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("100"), QStringLiteral("100")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("101")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("102")}});
        QVERIFY(didResetOnSync);
        QObject::disconnect(syncConn);
    }

    void randomizedMultiServerMultiDeviceChaosAndMidFlightTeardown()
    {
        QStandardPaths::setTestModeEnabled(true);
        resetTestConfigDir();

        ChaosMockGuacServer servers[4];
        for (int i = 0; i < 4; ++i) {
            servers[i].serverToken = QStringLiteral("tok-chaos-%1").arg(i);
            servers[i].httpDelayMs = (i == 2) ? 35 : (i == 3 ? 15 : 0);
            servers[i].devices = {
                {QStringLiteral("dev-%1-1").arg(i), QStringLiteral("Node %1A").arg(i), QStringLiteral("rdp"), false},
                {QStringLiteral("dev-%1-2").arg(i), QStringLiteral("Node %1B").arg(i), QStringLiteral("ssh"), (i % 2) == 1},
            };
            QVERIFY(servers[i].start());
        }

        {
            SessionManager session;
            QVector<ServerProfile> profs;
            for (int i = 0; i < 4; ++i) {
                const ServerProfile p = session.findOrCreateProfileForAddress(servers[i].address());
                session.saveCredentials(p.id, QStringLiteral("tester"), QStringLiteral("secret"));
                profs.append(p);
            }

            DualScreenManager::Options opts;
            opts.forceSingleScreen = true;
            opts.initialTab = QStringLiteral("servers");
            DualScreenManager manager(&session, opts);
            manager.show();

            QWidget* win = findSingleScreenWindow();
            QVERIFY(win != nullptr);
            auto* deck = win->findChild<ControlDeckWidget*>();
            QVERIFY(deck != nullptr);
            auto* tree = deck->findChild<QTreeWidget*>(QStringLiteral("connectionTree"));
            QVERIFY(tree != nullptr);

            // Establish initial connection so chaos begins from an active tree.
            session.connectToServer(profs[0], false);
            QTRY_VERIFY_WITH_TIMEOUT(tree->topLevelItemCount() == 2, 5000);

            std::mt19937 rng(0xD0090ACu);
            for (int step = 0; step < 25; ++step) {
                const int op = static_cast<int>(rng() % 8);
                const int srvIdx = static_cast<int>(rng() % 4);
                switch (op) {
                case 0:
                    session.connectToServer(profs[srvIdx], false);
                    break;
                case 1:
                    if (tree->topLevelItemCount() > 0) {
                        const int row = static_cast<int>(rng() % static_cast<unsigned>(tree->topLevelItemCount()));
                        emit tree->itemDoubleClicked(tree->topLevelItem(row), 0);
                    }
                    break;
                case 2:
                    session.disconnectSession();
                    break;
                case 3:
                    for (auto& srv : servers) {
                        if (srv.hasOpenTunnel()) {
                            srv.sendInitialDisplayFrame(3000 + step);
                            srv.sendClipboardMessage(QStringLiteral("clip-%1").arg(step));
                        }
                    }
                    break;
                case 4:
                    for (auto& srv : servers) {
                        if (srv.hasOpenTunnel()) {
                            srv.abortActiveSocket();
                        }
                    }
                    break;
                case 5:
                    for (auto& srv : servers) {
                        if (srv.hasOpenTunnel()) {
                            const int errCode = (step % 2 == 0)
                                ? static_cast<int>(GuacStatusCode::UpstreamNotFound)
                                : static_cast<int>(GuacStatusCode::ClientUnauthorized);
                            srv.sendServerError(QStringLiteral("chaos-err"), errCode);
                        }
                    }
                    break;
                case 6:
                    if (auto* btn = findTopPromptButton(QStringLiteral("topPromptCancelButton"))) {
                        btn->click();
                    } else if (auto* kb = deck->findChild<TouchKeyboardWidget*>()) {
                        kb->pressCharKey(U'k');
                    }
                    break;
                case 7:
                    session.sendPointerDelta(12.0, -7.0);
                    session.sendWheel(1);
                    break;
                }
                QTest::qWait(15);
            }

            // Settle onto Server 0 Device 0 reliably after chaos.
            servers[0].httpDelayMs = 0;
            QSignalSpy settledTreesSpy(&session, &SessionManager::connectionTreesReady);
            session.connectToServer(profs[0], false);
            QTRY_VERIFY_WITH_TIMEOUT(
                settledTreesSpy.count() >= 1
                    && session.activeProfileId() == profs[0].id
                    && findConnectionItem(tree, QStringLiteral("Node 0A")) != nullptr,
                5000);
            emit tree->itemDoubleClicked(findConnectionItem(tree, QStringLiteral("Node 0A")), 0);
            QTRY_VERIFY_WITH_TIMEOUT(session.connectionState() == SessionManager::ConnectionState::Connected, 5000);
        }

        // Mid-flight destruction stress: destroy UI + SessionManager while slow HTTP/WS + prompt are active.
        servers[2].httpDelayMs = 150;
        for (int round = 0; round < 3; ++round) {
            auto session = std::make_unique<SessionManager>();
            DualScreenManager::Options opts;
            opts.forceSingleScreen = true;
            auto manager = std::make_unique<DualScreenManager>(session.get(), opts);
            manager->show();

            const ServerProfile slowProf = session->findOrCreateProfileForAddress(servers[2].address());
            session->saveCredentials(slowProf.id, QStringLiteral("tester"), QStringLiteral("secret"));
            session->connectToServer(slowProf, false);
            QTest::qWait(15);

            // Force open WebSocket or top passcode prompt simultaneously before tearing down.
            const ServerProfile fastProf = session->findOrCreateProfileForAddress(servers[1].address());
            session->saveCredentials(fastProf.id, QStringLiteral("tester"), QStringLiteral("secret"));
            session->connectToServer(fastProf, false);
            QTRY_VERIFY_WITH_TIMEOUT(session->isLoggedIn(), 4000);
            session->connectToConnection(
                ConnectionNode{
                    QStringLiteral("postgresql"),
                    servers[1].devices[1].id,
                    QStringLiteral("ROOT"),
                    QStringLiteral("Prompted"),
                    QStringLiteral("ssh"),
                    0,
                    -1,
                    {},
                    {},
                },
                QSize(1280, 720),
                96);
            QTest::qWait(10);
            // Queue another slow REST probe right before teardown.
            session->connectToServer(slowProf, false);

            manager.reset();
            session.reset();
            QTest::qWait(180);
        }
    }
};

QTEST_MAIN(TestMultiServerStress)
#include "test_multi_server_stress.moc"
