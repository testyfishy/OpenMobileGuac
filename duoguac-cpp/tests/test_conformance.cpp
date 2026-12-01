#include "core/GuacInstruction.h"
#include "core/GuacKeysyms.h"
#include "core/GuacParser.h"
#include "core/GuacTunnel.h"
#include "session/CursorClassifier.h"
#include "session/DamageTracker.h"
#include "session/GuacAudioPlayer.h"
#include "session/GuacClient.h"
#include "session/GuacDisplay.h"
#include "session/InputCoalescer.h"
#include "session/PredictiveEcho.h"
#include "session/SyncGovernor.h"
#include "ui/ControlDeckWidget.h"
#include "ui/RemoteDisplayWidget.h"
#include "ui/SessionManager.h"
#include "ui/TrackpadWidget.h"

#include <QBuffer>
#include <QColor>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QPushButton>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QtEndian>
#include <QtTest/QTest>

#include <cmath>
#include <cstring>

using namespace duoguac;

namespace {

QString resolveConformanceDir()
{
    const QString envDir = qEnvironmentVariable("DUOGUAC_CONFORMANCE_DIR");
    const QStringList candidates = {
        envDir,
#ifdef DUOGUAC_CONFORMANCE_SOURCE_DIR
        QStringLiteral(DUOGUAC_CONFORMANCE_SOURCE_DIR),
#endif
        QStringLiteral("/protocol-conformance"),
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../../protocol-conformance")),
        QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../../../protocol-conformance")),
    };
    for (const QString& dir : candidates) {
        if (!dir.isEmpty() && QFileInfo::exists(QDir(dir).filePath(QStringLiteral("vectors/parser.json")))) {
            return dir;
        }
    }
    return {};
}

QJsonObject loadJsonObject(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return {};
    }
    return doc.object();
}

QString healthName(SyncGovernor::LinkHealth h)
{
    switch (h) {
    case SyncGovernor::LinkHealth::Unknown:
        return QStringLiteral("unknown");
    case SyncGovernor::LinkHealth::Good:
        return QStringLiteral("good");
    case SyncGovernor::LinkHealth::Fair:
        return QStringLiteral("fair");
    case SyncGovernor::LinkHealth::Poor:
        return QStringLiteral("poor");
    }
    return QStringLiteral("unknown");
}

QString livenessName(SyncGovernor::Liveness l)
{
    switch (l) {
    case SyncGovernor::Liveness::Alive:
        return QStringLiteral("alive");
    case SyncGovernor::Liveness::Probing:
        return QStringLiteral("probing");
    case SyncGovernor::Liveness::Zombie:
        return QStringLiteral("zombie");
    }
    return QStringLiteral("alive");
}

QString syncActionName(SyncGovernor::SyncAction a)
{
    switch (a) {
    case SyncGovernor::SyncAction::None:
        return QStringLiteral("none");
    case SyncGovernor::SyncAction::AckNow:
        return QStringLiteral("ack_now");
    case SyncGovernor::SyncAction::Defer:
        return QStringLiteral("defer");
    }
    return QStringLiteral("none");
}

QByteArray makeSolidPng(int w, int h, const QColor& color)
{
    QImage img(w, h, QImage::Format_ARGB32);
    img.fill(color);
    QByteArray out;
    QBuffer buf(&out);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return out;
}

class SilentBlackholeWsServer final : public QObject {
    Q_OBJECT

public:
    explicit SilentBlackholeWsServer(QObject* parent = nullptr)
        : QObject(parent)
    {
        connect(&server_, &QTcpServer::newConnection, this, &SilentBlackholeWsServer::onNewConnection);
        parser_.onInstruction = [this](GuacInstruction instr) {
            receivedInstructions.append(std::move(instr));
        };
    }

    ~SilentBlackholeWsServer() override
    {
        if (!wsSock_.isNull()) {
            wsSock_->abort();
        }
        server_.close();
    }

    bool start() { return server_.listen(QHostAddress::LocalHost, 0); }
    quint16 port() const { return server_.serverPort(); }

    int connectionCount = 0;
    QVector<GuacInstruction> receivedInstructions;

private:
    void onNewConnection()
    {
        while (QTcpSocket* sock = server_.nextPendingConnection()) {
            auto rxBuf = std::make_shared<QByteArray>();
            auto upgraded = std::make_shared<bool>(false);
            connect(sock, &QTcpSocket::readyRead, this, [this, sock, rxBuf, upgraded]() {
                rxBuf->append(sock->readAll());
                if (!*upgraded) {
                    const qsizetype hdrEnd = rxBuf->indexOf("\r\n\r\n");
                    if (hdrEnd < 0) {
                        return;
                    }
                    const QList<QByteArray> lines = rxBuf->left(hdrEnd).split('\n');
                    QByteArray wsKey;
                    for (const QByteArray& line : lines) {
                        if (line.toLower().startsWith("sec-websocket-key:")) {
                            wsKey = line.mid(line.indexOf(':') + 1).trimmed();
                        }
                    }
                    rxBuf->remove(0, hdrEnd + 4);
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
                    *upgraded = true;
                    wsSock_ = sock;
                    ++connectionCount;

                    // Send UUID + single initial frame, then intentionally go silent (blackhole).
                    sendWsText(sock, serializeInstruction(QString(), {QStringLiteral("blackhole-uuid")}));
                    sendWsText(sock, serializeInstruction(QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("16"), QStringLiteral("16")}));
                    sendWsText(sock, serializeInstruction(QStringLiteral("rect"), {QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("0"), QStringLiteral("16"), QStringLiteral("16")}));
                    sendWsText(sock, serializeInstruction(QStringLiteral("cfill"), {QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("40"), QStringLiteral("120"), QStringLiteral("200"), QStringLiteral("255")}));
                    sendWsText(sock, serializeInstruction(QStringLiteral("sync"), {QStringLiteral("1000")}));
                }

                if (*upgraded) {
                    parseClientFrames(*rxBuf);
                }
            });
            connect(sock, &QTcpSocket::disconnected, sock, &QObject::deleteLater);
        }
    }

    static void sendWsText(QTcpSocket* sock, const QString& text)
    {
        const QByteArray payload = text.toUtf8();
        QByteArray frame;
        frame.append(static_cast<char>(0x81));
        const qsizetype len = payload.size();
        if (len < 126) {
            frame.append(static_cast<char>(len));
        } else {
            frame.append(static_cast<char>(126));
            const quint16 n16 = qToBigEndian(static_cast<quint16>(len));
            frame.append(reinterpret_cast<const char*>(&n16), sizeof(n16));
        }
        frame.append(payload);
        sock->write(frame);
        sock->flush();
    }

    void parseClientFrames(QByteArray& buf)
    {
        while (buf.size() >= 2) {
            const auto b0 = static_cast<quint8>(buf.at(0));
            const auto b1 = static_cast<quint8>(buf.at(1));
            const quint8 opcode = b0 & 0x0Fu;
            const bool masked = (b1 & 0x80u) != 0;
            quint64 payloadLen = b1 & 0x7Fu;
            qsizetype off = 2;
            if (payloadLen == 126) {
                if (buf.size() < off + 2) {
                    return;
                }
                quint16 n16 = 0;
                std::memcpy(&n16, buf.constData() + off, sizeof(n16));
                payloadLen = qFromBigEndian(n16);
                off += 2;
            } else if (payloadLen == 127) {
                if (buf.size() < off + 8) {
                    return;
                }
                quint64 n64 = 0;
                std::memcpy(&n64, buf.constData() + off, sizeof(n64));
                payloadLen = qFromBigEndian(n64);
                off += 8;
            }
            if (masked && buf.size() < off + 4) {
                return;
            }
            quint8 mask[4] = {0, 0, 0, 0};
            if (masked) {
                std::memcpy(mask, buf.constData() + off, 4);
                off += 4;
            }
            if (static_cast<quint64>(buf.size() - off) < payloadLen) {
                return;
            }
            QByteArray payload = buf.mid(off, static_cast<qsizetype>(payloadLen));
            buf.remove(0, off + static_cast<qsizetype>(payloadLen));
            if (masked) {
                for (qsizetype i = 0; i < payload.size(); ++i) {
                    payload[i] = static_cast<char>(static_cast<quint8>(payload.at(i)) ^ mask[i % 4]);
                }
            }
            if (opcode == 0x1 || opcode == 0x0) {
                parser_.receiveUtf8(payload);
            }
        }
    }

    QTcpServer server_;
    QPointer<QTcpSocket> wsSock_;
    GuacParser parser_;
};

} // namespace

class TestConformance : public QObject {
    Q_OBJECT

private slots:
    void conformanceParserVectors()
    {
        const QString dir = resolveConformanceDir();
        QVERIFY2(!dir.isEmpty(), "Could not locate protocol-conformance directory");

        const QJsonObject doc = loadJsonObject(QDir(dir).filePath(QStringLiteral("vectors/parser.json")));
        const QJsonArray vectors = doc.value(QStringLiteral("vectors")).toArray();
        QCOMPARE(vectors.size(), 28);

        for (const QJsonValue& val : vectors) {
            const QJsonObject vec = val.toObject();
            const QString id = vec.value(QStringLiteral("id")).toString();
            const bool expectError = vec.value(QStringLiteral("expectError")).toBool();
            const QString expectedErrorCode = vec.value(QStringLiteral("errorCode")).toString();
            const QJsonArray expectedArr = vec.value(QStringLiteral("expected")).toArray();

            auto verifyResult = [&](const QVector<GuacInstruction>& actual, const GuacParser& parser, const char* mode) {
                QVERIFY2(
                    parser.hasError() == expectError,
                    qPrintable(QStringLiteral("[%1:%2] error mismatch").arg(id, QLatin1String(mode))));
                if (expectError && !expectedErrorCode.isEmpty()) {
                    QCOMPARE(GuacParser::errorCodeName(parser.errorCode()), expectedErrorCode);
                }
                QCOMPARE(actual.size(), expectedArr.size());
                for (qsizetype i = 0; i < expectedArr.size(); ++i) {
                    const QJsonObject exp = expectedArr.at(i).toObject();
                    QCOMPARE(actual.at(i).opcode, exp.value(QStringLiteral("opcode")).toString());
                    QStringList expArgs;
                    for (const QJsonValue& a : exp.value(QStringLiteral("args")).toArray()) {
                        expArgs.append(a.toString());
                    }
                    QCOMPARE(actual.at(i).args, expArgs);
                }
            };

            // 1) UTF-16 QStringView chunks
            {
                GuacParser parser;
                QVector<GuacInstruction> received;
                parser.onInstruction = [&](GuacInstruction instr) { received.append(std::move(instr)); };
                for (const QJsonValue& ch : vec.value(QStringLiteral("chunks")).toArray()) {
                    parser.receive(ch.toString());
                }
                verifyResult(received, parser, "utf16");

                // Verify expectedNested if present
                if (vec.contains(QStringLiteral("expectedNested"))) {
                    const QJsonObject nestedObj = vec.value(QStringLiteral("expectedNested")).toObject();
                    QHash<QString, std::shared_ptr<GuacParser>> nestedParsers;
                    QHash<QString, QVector<GuacInstruction>> nestedOut;
                    for (const GuacInstruction& instr : received) {
                        if (instr.opcode == QLatin1String("nest") && instr.args.size() >= 2) {
                            const QString idx = instr.args.at(0);
                            auto& np = nestedParsers[idx];
                            if (!np) {
                                np = std::make_shared<GuacParser>();
                                np->onInstruction = [&nestedOut, idx](GuacInstruction inner) {
                                    nestedOut[idx].append(std::move(inner));
                                };
                            }
                            np->receive(instr.args.at(1));
                        }
                    }
                    for (auto it = nestedObj.begin(); it != nestedObj.end(); ++it) {
                        const QJsonArray expInner = it.value().toArray();
                        const QVector<GuacInstruction>& actInner = nestedOut[it.key()];
                        QCOMPARE(actInner.size(), expInner.size());
                        for (qsizetype i = 0; i < expInner.size(); ++i) {
                            const QJsonObject eo = expInner.at(i).toObject();
                            QCOMPARE(actInner.at(i).opcode, eo.value(QStringLiteral("opcode")).toString());
                            QStringList ea;
                            for (const QJsonValue& a : eo.value(QStringLiteral("args")).toArray()) {
                                ea.append(a.toString());
                            }
                            QCOMPARE(actInner.at(i).args, ea);
                        }
                    }
                }

                // Verify 6KB blob SHA-256 if present
                if (vec.contains(QStringLiteral("payloadRawSha256"))) {
                    const QByteArray raw = QByteArray::fromBase64(received.at(0).args.at(1).toLatin1());
                    QCOMPARE(raw.size(), vec.value(QStringLiteral("payloadRawBytes")).toInt());
                    const QString sha = QString::fromLatin1(
                        QCryptographicHash::hash(raw, QCryptographicHash::Sha256).toHex());
                    QCOMPARE(sha, vec.value(QStringLiteral("payloadRawSha256")).toString());
                }
            }

            // 2) UTF-8 byte-stream chunks (all vectors + mid-codepoint chunksHex)
            {
                GuacParser parser;
                QVector<GuacInstruction> received;
                parser.onInstruction = [&](GuacInstruction instr) { received.append(std::move(instr)); };
                if (vec.contains(QStringLiteral("chunksHex"))) {
                    for (const QJsonValue& hexVal : vec.value(QStringLiteral("chunksHex")).toArray()) {
                        const QByteArray bytes = QByteArray::fromHex(hexVal.toString().toLatin1());
                        parser.receiveUtf8(bytes);
                    }
                } else {
                    for (const QJsonValue& ch : vec.value(QStringLiteral("chunks")).toArray()) {
                        const QByteArray bytes = ch.toString().toUtf8();
                        parser.receiveUtf8(bytes);
                    }
                }
                verifyResult(received, parser, "utf8");
            }

            // 3) UTF-16 hex chunks split directly between surrogates
            if (vec.contains(QStringLiteral("chunksUtf16Hex"))) {
                GuacParser parser;
                QVector<GuacInstruction> received;
                parser.onInstruction = [&](GuacInstruction instr) { received.append(std::move(instr)); };
                for (const QJsonValue& hexVal : vec.value(QStringLiteral("chunksUtf16Hex")).toArray()) {
                    const QStringList units = hexVal.toString().split(QLatin1Char(' '), Qt::SkipEmptyParts);
                    QString chunk;
                    chunk.reserve(units.size());
                    for (const QString& u : units) {
                        bool ok = false;
                        const uint16_t codeUnit = static_cast<uint16_t>(u.toUInt(&ok, 16));
                        QVERIFY(ok);
                        chunk.append(QChar(codeUnit));
                    }
                    parser.receive(chunk);
                }
                verifyResult(received, parser, "utf16-hex");
            }
        }
    }

    void conformanceInputCoalescerVectors()
    {
        const QString dir = resolveConformanceDir();
        QVERIFY(!dir.isEmpty());

        const QJsonObject doc = loadJsonObject(QDir(dir).filePath(QStringLiteral("vectors/input_coalescer.json")));
        const QJsonArray vectors = doc.value(QStringLiteral("vectors")).toArray();
        QCOMPARE(vectors.size(), 14);

        for (const QJsonValue& val : vectors) {
            const QJsonObject vec = val.toObject();
            InputCoalescer coalescer;
            QVector<InputCoalescer::EmittedEvent> emitted;

            for (const QJsonValue& evVal : vec.value(QStringLiteral("events")).toArray()) {
                const QJsonObject ev = evVal.toObject();
                const QString type = ev.value(QStringLiteral("type")).toString();
                if (type == QLatin1String("mouse")) {
                    coalescer.enqueueMouse(
                        ev.value(QStringLiteral("x")).toInt(),
                        ev.value(QStringLiteral("y")).toInt(),
                        ev.value(QStringLiteral("buttonMask")).toInt(),
                        emitted);
                } else if (type == QLatin1String("key")) {
                    coalescer.enqueueKey(
                        static_cast<uint32_t>(ev.value(QStringLiteral("keysym")).toInteger()),
                        ev.value(QStringLiteral("pressed")).toBool(),
                        emitted);
                } else if (type == QLatin1String("tick")) {
                    coalescer.flushTick(emitted);
                } else if (type == QLatin1String("reset")) {
                    coalescer.reset();
                }
            }

            const QJsonArray expArr = vec.value(QStringLiteral("expected")).toArray();
            QCOMPARE(emitted.size(), expArr.size());
            for (qsizetype i = 0; i < expArr.size(); ++i) {
                const QJsonObject exp = expArr.at(i).toObject();
                const QString op = exp.value(QStringLiteral("opcode")).toString();
                if (op == QLatin1String("mouse")) {
                    QCOMPARE(emitted.at(i).kind, InputCoalescer::EmittedEvent::Kind::Mouse);
                    QCOMPARE(emitted.at(i).x, exp.value(QStringLiteral("x")).toInt());
                    QCOMPARE(emitted.at(i).y, exp.value(QStringLiteral("y")).toInt());
                    QCOMPARE(emitted.at(i).buttonMask, exp.value(QStringLiteral("buttonMask")).toInt());
                } else {
                    QCOMPARE(emitted.at(i).kind, InputCoalescer::EmittedEvent::Kind::Key);
                    QCOMPARE(emitted.at(i).keysym, static_cast<uint32_t>(exp.value(QStringLiteral("keysym")).toInteger()));
                    QCOMPARE(emitted.at(i).pressed, exp.value(QStringLiteral("pressed")).toBool());
                }
            }
        }
    }

    void conformanceSyncGovernorVectors()
    {
        const QString dir = resolveConformanceDir();
        QVERIFY(!dir.isEmpty());

        const QJsonObject doc = loadJsonObject(QDir(dir).filePath(QStringLiteral("vectors/sync_governor.json")));
        const double eps = doc.value(QStringLiteral("epsilon")).toDouble(1e-4);
        const QJsonArray vectors = doc.value(QStringLiteral("vectors")).toArray();
        QCOMPARE(vectors.size(), 12);

        for (const QJsonValue& val : vectors) {
            const QJsonObject vec = val.toObject();
            SyncGovernor gov;

            for (const QJsonValue& stepVal : vec.value(QStringLiteral("steps")).toArray()) {
                const QJsonObject step = stepVal.toObject();
                const QJsonObject input = step.value(QStringLiteral("input")).toObject();
                const QJsonObject exp = step.value(QStringLiteral("expected")).toObject();
                const QString op = input.value(QStringLiteral("op")).toString();

                if (op == QLatin1String("rttSample")) {
                    const auto q = gov.onRttSample(input.value(QStringLiteral("rttMs")).toDouble());
                    QVERIFY(std::abs(q.srttMs - exp.value(QStringLiteral("srttMs")).toDouble()) <= eps);
                    QVERIFY(std::abs(q.jitterMs - exp.value(QStringLiteral("jitterMs")).toDouble()) <= eps);
                    QCOMPARE(healthName(q.health), exp.value(QStringLiteral("health")).toString());
                } else if (op == QLatin1String("inboundActivity")) {
                    const auto live = gov.onInboundActivity(input.value(QStringLiteral("nowMs")).toInteger());
                    QCOMPARE(livenessName(live), exp.value(QStringLiteral("liveness")).toString());
                } else if (op == QLatin1String("syncPresented")) {
                    const auto d = gov.onSyncPresented(
                        input.value(QStringLiteral("timestamp")).toInteger(),
                        input.value(QStringLiteral("nowMs")).toInteger());
                    QCOMPARE(syncActionName(d.action), exp.value(QStringLiteral("action")).toString());
                    QCOMPARE(static_cast<qint64>(d.timestamp), exp.value(QStringLiteral("timestamp")).toInteger());
                    QCOMPARE(static_cast<qint64>(d.delayMs), exp.value(QStringLiteral("delayMs")).toInteger());
                    if (exp.contains(QStringLiteral("scheduledAtMs"))) {
                        QCOMPARE(static_cast<qint64>(d.scheduledAtMs), exp.value(QStringLiteral("scheduledAtMs")).toInteger());
                    }
                } else if (op == QLatin1String("setGestureActive")) {
                    const auto d = gov.setGestureActive(
                        input.value(QStringLiteral("active")).toBool(),
                        input.value(QStringLiteral("nowMs")).toInteger());
                    QCOMPARE(syncActionName(d.action), exp.value(QStringLiteral("action")).toString());
                    if (exp.contains(QStringLiteral("timestamp"))) {
                        QCOMPARE(static_cast<qint64>(d.timestamp), exp.value(QStringLiteral("timestamp")).toInteger());
                    }
                    if (exp.contains(QStringLiteral("delayMs"))) {
                        QCOMPARE(static_cast<qint64>(d.delayMs), exp.value(QStringLiteral("delayMs")).toInteger());
                    }
                } else if (op == QLatin1String("poll")) {
                    const auto p = gov.poll(input.value(QStringLiteral("nowMs")).toInteger());
                    if (exp.value(QStringLiteral("ackTimestamp")).isNull()) {
                        QVERIFY(!p.ackTimestamp.has_value());
                    } else {
                        QVERIFY(p.ackTimestamp.has_value());
                        QCOMPARE(static_cast<qint64>(*p.ackTimestamp), exp.value(QStringLiteral("ackTimestamp")).toInteger());
                    }
                    QCOMPARE(livenessName(p.liveness), exp.value(QStringLiteral("liveness")).toString());
                    QCOMPARE(p.shouldProbe, exp.value(QStringLiteral("shouldProbe")).toBool());
                }
            }
        }
    }

    void conformanceCursorClassifierVectors()
    {
        const QString dir = resolveConformanceDir();
        QVERIFY(!dir.isEmpty());

        const QJsonObject doc = loadJsonObject(QDir(dir).filePath(QStringLiteral("vectors/cursor_classifier.json")));
        const QJsonArray vectors = doc.value(QStringLiteral("vectors")).toArray();
        QCOMPARE(vectors.size(), 14);

        for (const QJsonValue& val : vectors) {
            const QJsonObject vec = val.toObject();
            QStringList grid;
            for (const QJsonValue& row : vec.value(QStringLiteral("alphaGrid")).toArray()) {
                grid.append(row.toString());
            }
            const int hx = vec.value(QStringLiteral("hotspotX")).toInt();
            const int hy = vec.value(QStringLiteral("hotspotY")).toInt();
            const double moveDelta = vec.value(QStringLiteral("moveDeltaPx")).toDouble();
            const QJsonObject exp = vec.value(QStringLiteral("expected")).toObject();

            const auto res = CursorClassifier::classifyAlphaGrid(grid, hx, hy);
            QCOMPARE(CursorClassifier::className(res.cursorClass), exp.value(QStringLiteral("cursorClass")).toString());
            QVERIFY(res.confidence >= exp.value(QStringLiteral("minConfidence")).toDouble());
            QCOMPARE(
                CursorClassifier::magneticGain(res.cursorClass, moveDelta),
                exp.value(QStringLiteral("magneticGain")).toDouble());
        }
    }

    void conformanceDamageTrackerVectors()
    {
        const QString dir = resolveConformanceDir();
        QVERIFY(!dir.isEmpty());

        const QJsonObject doc = loadJsonObject(QDir(dir).filePath(QStringLiteral("vectors/damage_tracker.json")));
        const QJsonArray vectors = doc.value(QStringLiteral("vectors")).toArray();
        QCOMPARE(vectors.size(), 12);

        for (const QJsonValue& val : vectors) {
            const QJsonObject vec = val.toObject();
            DamageTracker tracker;
            QVector<DamageTracker::FollowResult> results;

            for (const QJsonValue& evVal : vec.value(QStringLiteral("events")).toArray()) {
                const QJsonObject ev = evVal.toObject();
                const QString op = ev.value(QStringLiteral("op")).toString();
                const int64_t timeMs = ev.value(QStringLiteral("timeMs")).toInteger();
                if (op == QLatin1String("keyInput")) {
                    tracker.onKeyInput(timeMs);
                } else if (op == QLatin1String("userPan")) {
                    tracker.onUserPan(timeMs);
                } else if (op == QLatin1String("frameDamage")) {
                    QVector<QRect> rects;
                    for (const QJsonValue& rVal : ev.value(QStringLiteral("rects")).toArray()) {
                        const QJsonObject r = rVal.toObject();
                        rects.append(QRect(
                            r.value(QStringLiteral("x")).toInt(),
                            r.value(QStringLiteral("y")).toInt(),
                            r.value(QStringLiteral("w")).toInt(),
                            r.value(QStringLiteral("h")).toInt()));
                    }
                    results.append(tracker.onFrameDamage(timeMs, rects));
                }
            }

            const QJsonArray expArr = vec.value(QStringLiteral("expectedDamageResults")).toArray();
            QCOMPARE(results.size(), expArr.size());
            for (qsizetype i = 0; i < expArr.size(); ++i) {
                const QJsonObject exp = expArr.at(i).toObject().value(QStringLiteral("expected")).toObject();
                QCOMPARE(results.at(i).shouldFollow, exp.value(QStringLiteral("shouldFollow")).toBool());
                QCOMPARE(DamageTracker::reasonName(results.at(i).reason), exp.value(QStringLiteral("reason")).toString());
                if (exp.value(QStringLiteral("targetX")).isNull()) {
                    QVERIFY(!results.at(i).targetX.has_value());
                    QVERIFY(!results.at(i).targetY.has_value());
                } else {
                    QVERIFY(results.at(i).targetX.has_value());
                    QVERIFY(results.at(i).targetY.has_value());
                    QVERIFY(std::abs(*results.at(i).targetX - exp.value(QStringLiteral("targetX")).toDouble()) < 1e-6);
                    QVERIFY(std::abs(*results.at(i).targetY - exp.value(QStringLiteral("targetY")).toDouble()) < 1e-6);
                }
            }
        }
    }

    void conformancePredictiveEchoVectors()
    {
        const QString dir = resolveConformanceDir();
        QVERIFY(!dir.isEmpty());

        const QJsonObject doc = loadJsonObject(QDir(dir).filePath(QStringLiteral("vectors/predictive_echo.json")));
        const QJsonArray vectors = doc.value(QStringLiteral("vectors")).toArray();
        QCOMPARE(vectors.size(), 14);

        for (const QJsonValue& val : vectors) {
            const QJsonObject vec = val.toObject();
            PredictiveEcho::Config cfg;
            if (vec.contains(QStringLiteral("config"))) {
                const QJsonObject c = vec.value(QStringLiteral("config")).toObject();
                if (c.contains(QStringLiteral("activationRttMs"))) {
                    cfg.activationRttMs = c.value(QStringLiteral("activationRttMs")).toDouble();
                }
                if (c.contains(QStringLiteral("retireTimeoutMs"))) {
                    cfg.retireTimeoutMs = c.value(QStringLiteral("retireTimeoutMs")).toInteger();
                }
                if (c.contains(QStringLiteral("maxBufferLength"))) {
                    cfg.maxBufferLength = c.value(QStringLiteral("maxBufferLength")).toInt();
                }
            }

            PredictiveEcho echo(cfg);
            for (const QJsonValue& stepVal : vec.value(QStringLiteral("steps")).toArray()) {
                const QJsonObject step = stepVal.toObject();
                const QJsonObject in = step.value(QStringLiteral("input")).toObject();
                const QString op = in.value(QStringLiteral("op")).toString();

                if (op == QLatin1String("setRtt")) {
                    echo.setRtt(in.value(QStringLiteral("rttMs")).toDouble());
                } else if (op == QLatin1String("setPasswordMode")) {
                    echo.setPasswordMode(in.value(QStringLiteral("enabled")).toBool());
                } else if (op == QLatin1String("key")) {
                    echo.onKey(
                        in.value(QStringLiteral("timeMs")).toInteger(),
                        in.value(QStringLiteral("key")).toString(),
                        PredictiveEcho::Modifiers{
                            in.value(QStringLiteral("ctrl")).toBool(false),
                            in.value(QStringLiteral("alt")).toBool(false),
                            in.value(QStringLiteral("meta")).toBool(false),
                        });
                } else if (op == QLatin1String("click")) {
                    echo.onClick(in.value(QStringLiteral("timeMs")).toInteger());
                } else if (op == QLatin1String("sync")) {
                    echo.onSync(
                        in.value(QStringLiteral("timeMs")).toInteger(),
                        in.value(QStringLiteral("hasLocalizedDamage")).toBool());
                } else if (op == QLatin1String("tick")) {
                    echo.tick(in.value(QStringLiteral("timeMs")).toInteger());
                }

                QCOMPARE(echo.predictedText(), step.value(QStringLiteral("expectedText")).toString());
                QCOMPARE(echo.isSuppressed(), step.value(QStringLiteral("expectedSuppressed")).toBool());
            }
        }
    }

    void replayDesktopBurstTraceEndToEndAsync()
    {
        const QString dir = resolveConformanceDir();
        QVERIFY(!dir.isEmpty());

        QFile traceFile(QDir(dir).filePath(QStringLiteral("traces/desktop_burst.guac")));
        QVERIFY(traceFile.open(QIODevice::ReadOnly));
        const QByteArray rawTrace = traceFile.readAll();
        QVERIFY(rawTrace.size() > 50000);

        // Replay in 137-byte fragmented UTF-8 chunks through GuacParser -> GuacClient (async QThreadPool decode) -> GuacDisplay
        GuacClient client;
        client.setAsyncImageDecode(true);

        int parsedCount = 0;
        int syncCount = 0;
        QVector<CursorClassifier::CursorClass> seenCursors;

        connect(&client, &GuacClient::synced, this, [&](qint64) { ++syncCount; });
        connect(
            &client.display(),
            &GuacDisplay::cursorClassified,
            this,
            [&](CursorClassifier::CursorClass cls, double) { seenCursors.append(cls); });

        GuacParser parser;
        parser.onInstruction = [&](GuacInstruction instr) {
            ++parsedCount;
            client.processInstruction(instr);
        };

        for (qsizetype off = 0; off < rawTrace.size(); off += 137) {
            const qsizetype len = std::min<qsizetype>(137, rawTrace.size() - off);
            parser.receiveUtf8(QByteArrayView(rawTrace.constData() + off, len));
        }

        QVERIFY(!parser.hasError());
        QCOMPARE(parsedCount, 211);

        QTRY_COMPARE_WITH_TIMEOUT(syncCount, 21, 5000);
        QCOMPARE(client.display().pendingFrameCount(), 0);
        QCOMPARE(client.display().size(), QSize(1280, 720));

        const QImage frame1 = client.display().renderComposite();
        QCOMPARE(frame1.size(), QSize(1280, 720));

        // Cursor-only move MUST NOT bump compositeRevision or trigger recomposite
        const uint64_t revBefore = client.display().compositeRevision();
        client.display().moveCursor(420, 310);
        QCOMPARE(client.display().compositeRevision(), revBefore);
        const QImage frame2 = client.display().renderComposite();
        QCOMPARE(frame2.constBits(), frame1.constBits());

        // Verify trace exercised Arrow, IBeam, ResizeH, and Hand cursors
        QVERIFY(seenCursors.contains(CursorClassifier::CursorClass::Arrow));
        QVERIFY(seenCursors.contains(CursorClassifier::CursorClass::IBeam));
        QVERIFY(seenCursors.contains(CursorClassifier::CursorClass::ResizeH));
        QVERIFY(seenCursors.contains(CursorClassifier::CursorClass::Hand));
    }

    void chaosCorruptAndTruncatedPngOffThreadDecodeNeverDeadlocks()
    {
        GuacClient client;
        client.setAsyncImageDecode(true);

        QVector<qint64> syncedTimestamps;
        connect(&client, &GuacClient::synced, this, [&](qint64 ts) { syncedTimestamps.append(ts); });

        client.processInstruction({QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("32"), QStringLiteral("32")}});

        // Frame 1: Corrupt garbage bytes disguised as image/png
        client.processInstruction({QStringLiteral("img"), {QStringLiteral("1"), QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("image/png"), QStringLiteral("0"), QStringLiteral("0")}});
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("1"), QString::fromLatin1(QByteArray("not-a-valid-png-payload").toBase64())}});
        client.processInstruction({QStringLiteral("end"), {QStringLiteral("1")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("1001")}});

        // Frame 2: Truncated PNG header
        const QByteArray validPng = makeSolidPng(8, 8, QColor(15, 220, 90, 255));
        const QByteArray truncatedPng = validPng.left(validPng.size() / 2);
        client.processInstruction({QStringLiteral("img"), {QStringLiteral("2"), QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("image/png"), QStringLiteral("0"), QStringLiteral("0")}});
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("2"), QString::fromLatin1(truncatedPng.toBase64())}});
        client.processInstruction({QStringLiteral("end"), {QStringLiteral("2")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("1002")}});

        // Frame 3: Valid PNG tile must render cleanly right after corrupt/truncated tiles
        client.processInstruction({QStringLiteral("img"), {QStringLiteral("3"), QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("image/png"), QStringLiteral("4"), QStringLiteral("4")}});
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("3"), QString::fromLatin1(validPng.toBase64())}});
        client.processInstruction({QStringLiteral("end"), {QStringLiteral("3")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("1003")}});

        QTRY_COMPARE_WITH_TIMEOUT(syncedTimestamps.size(), 3, 5000);
        QCOMPARE(syncedTimestamps, (QVector<qint64>{1001, 1002, 1003}));

        const QImage out = client.display().renderComposite();
        QCOMPARE(out.pixelColor(6, 6), QColor(15, 220, 90, 255));
    }

    void chaosRapidResetMidDecodeConcurrency()
    {
        GuacClient client;
        client.setAsyncImageDecode(true);

        const QByteArray tilePng = makeSolidPng(32, 32, QColor(200, 50, 240, 255));
        const QString tileB64 = QString::fromLatin1(tilePng.toBase64());

        for (int round = 0; round < 5; ++round) {
            client.processInstruction({QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("64"), QStringLiteral("64")}});
            for (int i = 0; i < 12; ++i) {
                const QString id = QString::number(i);
                client.processInstruction({QStringLiteral("img"), {id, QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("image/png"), QStringLiteral("0"), QStringLiteral("0")}});
                client.processInstruction({QStringLiteral("blob"), {id, tileB64}});
                client.processInstruction({QStringLiteral("end"), {id}});
            }
            client.processInstruction({QStringLiteral("sync"), {QString::number(2000 + round)}});
            // Reset immediately while worker pool threads are mid-decode
            client.reset();
        }

        // After rapid resets, a fresh frame must decode and sync cleanly with zero UAF/stale tasks
        qint64 finalSync = -1;
        connect(&client, &GuacClient::synced, this, [&](qint64 ts) { finalSync = ts; });

        client.processInstruction({QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("32"), QStringLiteral("32")}});
        client.processInstruction({QStringLiteral("img"), {QStringLiteral("99"), QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("image/png"), QStringLiteral("0"), QStringLiteral("0")}});
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("99"), tileB64}});
        client.processInstruction({QStringLiteral("end"), {QStringLiteral("99")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("9999")}});

        QTRY_COMPARE_WITH_TIMEOUT(finalSync, qint64{9999}, 5000);
        const QImage out = client.display().renderComposite();
        QCOMPARE(out.pixelColor(10, 10), QColor(200, 50, 240, 255));
    }

    void chaosAudioOddByteBoundaryStereoL16Alignment()
    {
        GuacAudioPlayer player(QStringLiteral("audio/L16;rate=44100,channels=2"));
        QVERIFY(player.isSupported());
        QCOMPARE(player.frameSize(), 4);

        // Adaptive jitter target: clamp(2*jitter + 20, 30, 180)
        player.setNetworkJitterMs(0.0);
        QCOMPARE(player.targetJitterBufferMs(), 30.0);
        player.setNetworkJitterMs(45.0);
        QCOMPARE(player.targetJitterBufferMs(), 110.0);
        player.setNetworkJitterMs(200.0);
        QCOMPARE(player.targetJitterBufferMs(), 180.0);

        // Odd bytesFree values that would permanently corrupt stereo L16 alignment without frame-alignment
        const QVector<qint64> oddFreePattern = {1, 3, 5, 7, 13, 19, 2, 11, 23, 37};
        int patternIdx = 0;
        QByteArray sinkCaptured;
        QVector<qint64> writeSizes;

        player.setTestSink(
            [&]() -> qint64 {
                const qint64 val = oddFreePattern.at(patternIdx % oddFreePattern.size());
                ++patternIdx;
                return val;
            },
            [&](const char* data, qint64 maxBytes) -> qint64 {
                writeSizes.append(maxBytes);
                sinkCaptured.append(data, static_cast<qsizetype>(maxBytes));
                return maxBytes;
            });

        // Build deterministic 1000-frame (4000-byte) stereo L16 test pattern
        QByteArray expectedPcm(4000, Qt::Uninitialized);
        for (int i = 0; i < expectedPcm.size(); ++i) {
            expectedPcm[i] = static_cast<char>((i * 37 + 11) & 0xFF);
        }

        // Feed in adversarial odd byte sizes (1, 3, 5, 7, 13...) so packets split mid-sample
        const int chunkLens[] = {1, 3, 5, 7, 13, 17, 29, 41};
        int cIdx = 0;
        qsizetype pos = 0;
        while (pos < expectedPcm.size()) {
            const qsizetype n = std::min<qsizetype>(chunkLens[cIdx % 8], expectedPcm.size() - pos);
            ++cIdx;
            player.writePcm(expectedPcm.mid(pos, n));
            pos += n;
        }

        // Drain all remaining frames via sync()
        for (int guard = 0; guard < 1000 && sinkCaptured.size() < expectedPcm.size(); ++guard) {
            player.sync();
        }

        QVERIFY(!writeSizes.isEmpty());
        for (qint64 sz : writeSizes) {
            QCOMPARE(sz % 4, qint64{0});
        }
        QCOMPARE(sinkCaptured.size(), expectedPcm.size());
        QCOMPARE(sinkCaptured, expectedPcm);
    }

    void chaosHighRttClipboardUploadAndSimultaneousTyping()
    {
        GuacClient client;
        client.setOutboundAckPacing(true);
        client.setAckWatchdogMs(1200);

        struct OutMsg {
            QString op;
            QStringList args;
        };
        QVector<OutMsg> wire;
        bool pasteTriggered = false;
        int pasteAtWireIdx = -1;
        int endAtWireIdx = -1;

        client.setSendCallback([&](const QString& op, const QStringList& args) {
            wire.append({op, args});
            if (op == QLatin1String("end")) {
                endAtWireIdx = static_cast<int>(wire.size()) - 1;
            }
        });

        // Trigger Send & Paste Ctrl+V on clipboardStreamFinished (matching SessionManager)
        const QMetaObject::Connection pasteConn = connect(
            &client,
            &GuacClient::clipboardStreamFinished,
            this,
            [&](int, bool acked) {
                QVERIFY(acked);
                pasteTriggered = true;
                pasteAtWireIdx = static_cast<int>(wire.size());
                client.sendKeyEvents(buildChordEvents(true, false, false, false, 0, U'v'));
            });

        // 20 KB clipboard -> 4 chunks (6048 + 6048 + 6048 + remaining)
        const QString bigClip(20000, QLatin1Char('Z'));
        const int streamIdx = client.sendClipboardText(bigClip);

        // Immediately after clipboard header, only header is sent (blobs wait for ACK)
        QCOMPARE(wire.size(), 1);
        QCOMPARE(wire.at(0).op, QStringLiteral("clipboard"));

        // Simultaneous typing during 250 ms RTT MUST bypass all queued clipboard blobs immediately!
        client.sendKeyEvent(true, 0x61);
        client.sendKeyEvent(false, 0x61);
        QCOMPARE(wire.size(), 3);
        QCOMPARE(wire.at(1).op, QStringLiteral("key"));
        QCOMPARE(wire.at(2).op, QStringLiteral("key"));
        QVERIFY(!pasteTriggered);

        // Simulate 250 ms RTT server ACKs for header + 4 blobs (total 5 ACKs)
        for (int ackStep = 0; ackStep < 5; ++ackStep) {
            QTest::qWait(60);
            client.processInstruction({
                QStringLiteral("ack"),
                {QString::number(streamIdx), QStringLiteral("OK"), QStringLiteral("0")},
            });
            if (ackStep < 4) {
                QVERIFY(!pasteTriggered);
            }
        }

        QVERIFY(pasteTriggered);
        QVERIFY(endAtWireIdx > 0);
        QVERIFY(pasteAtWireIdx > endAtWireIdx);
        QCOMPARE(client.activeOutboundStreamCount(), 0);
        disconnect(pasteConn);

        // Also verify unacked server watchdog releases stream index (zero stream leak)
        client.setAckWatchdogMs(80);
        QSignalSpy finishedSpy(&client, &GuacClient::clipboardStreamFinished);
        client.sendClipboardText(QStringLiteral("unacked-server-payload"));
        QCOMPARE(client.activeOutboundStreamCount(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 1000);
        QCOMPARE(finishedSpy.at(0).at(1).toBool(), false);
        QCOMPARE(client.activeOutboundStreamCount(), 0);
    }

    void chaosPasswordSuppressionAndUiNovelDefaults()
    {
        QStandardPaths::setTestModeEnabled(true);
        SessionManager session;

        // Smart-safe defaults ON
        QVERIFY(session.isSmartFollowEnabled());
        QVERIFY(session.isPredictiveEchoEnabled());

        // Simulate high RTT (> 60 ms)
        session.tunnel().syncGovernor().onRttSample(180.0);
        emit session.tunnel().linkQualityChanged(session.tunnel().linkQuality());

        // Typing printable char echoes locally at 180 ms RTT
        session.sendKeyEvent(true, 0x61); // 'a'
        QCOMPARE(session.predictiveEchoText(), QStringLiteral("a"));

        // Server requesting password param hard-suppresses PredictiveEcho immediately
        session.client().processInstruction({QStringLiteral("required"), {QStringLiteral("password")}});
        QCOMPARE(session.predictiveEchoText(), QString());
        session.sendKeyEvent(true, 0x73); // 's'
        session.sendKeyEvent(true, 0x33); // '3'
        QCOMPARE(session.predictiveEchoText(), QString());

        // Submitting parameters re-enables echo WITHOUT leaking dropped password chars
        session.sendRequiredParameters({{QStringLiteral("password"), QStringLiteral("s3")}});
        QCOMPARE(session.predictiveEchoText(), QString());
        session.sendKeyEvent(true, 0x6F); // 'o'
        QCOMPARE(session.predictiveEchoText(), QStringLiteral("o"));

        // Verify Trackpad magnetic precision ON by default & halves sub-4px moves on ResizeH
        TrackpadWidget pad;
        QVERIFY(pad.settings().magneticPrecision);
        pad.setCursorClass(CursorClassifier::CursorClass::Arrow);
        const QPointF arrowDelta = pad.scaleRelativeDelta(QPointF(2.0, 0.0));
        pad.setCursorClass(CursorClassifier::CursorClass::ResizeH);
        const QPointF resizeDelta = pad.scaleRelativeDelta(QPointF(2.0, 0.0));
        QVERIFY(std::abs(resizeDelta.x() - arrowDelta.x() * 0.5) < 1e-6);

        // Verify IBeam click shows non-intrusive 1-tap Type pill without auto-switching tab
        RemoteDisplayWidget disp;
        disp.setDisplay(session.display());
        ControlDeckWidget deck(&session, &disp);
        deck.selectTabByName(QStringLiteral("trackpad"));
        auto* typePill = deck.findChild<QPushButton*>(QStringLiteral("ibeamTypePillButton"));
        QVERIFY(typePill != nullptr);
        QVERIFY(typePill->isHidden());

        emit session.ibeamClicked();
        QVERIFY(!typePill->isHidden());
    }

    void chaosZombieTunnelProbeAndRecovery()
    {
        // Verify default SyncGovernor idle threshold is strictly < 3000 ms (2500 ms)
        SyncGovernor defaultGov;
        QCOMPARE(defaultGov.config().probeIdleThresholdMs, int64_t{2500});
        QVERIFY(defaultGov.config().probeIdleThresholdMs < 3000);

        SilentBlackholeWsServer blackhole;
        QVERIFY(blackhole.start());

        GuacTunnel tunnel;
        // Shorten thresholds for fast deterministic test execution while exercising exact watchdog path
        tunnel.setProbeThresholdsMs(300, 300);
        tunnel.setReceiveTimeoutMs(10000);

        QSignalSpy zombieSpy(&tunnel, &GuacTunnel::zombieDetected);
        ConnectParams params;
        params.authToken = QStringLiteral("tok");
        params.dataSource = QStringLiteral("pg");
        params.identifier = QStringLiteral("1");
        tunnel.connectToServer(QStringLiteral("http://127.0.0.1:%1/guacamole").arg(blackhole.port()), params);

        QTRY_VERIFY_WITH_TIMEOUT(tunnel.isConnected(), 3000);

        // Wait for idle probe ('nop') and subsequent zombie detection
        QTRY_COMPARE_WITH_TIMEOUT(zombieSpy.count(), 1, 3000);

        bool sawNopProbe = false;
        for (const GuacInstruction& instr : blackhole.receivedInstructions) {
            if (instr.opcode == QLatin1String("nop")) {
                sawNopProbe = true;
                break;
            }
        }
        QVERIFY2(sawNopProbe, "Expected proactive 'nop;' liveness probe before zombie transition");
        tunnel.closeSilently();
    }

    void regressionDeferredSyncEarlyWakeupAndLivenessIsolation()
    {
        // 1) pollDeferredAck MUST NOT mutate liveness probe state when idle >= probeIdleThresholdMs
        SyncGovernor gov;
        gov.onInboundActivity(1000);
        gov.setGestureActive(true, 1000);
        const auto d = gov.onSyncPresented(50001, 1010);
        QCOMPARE(d.action, SyncGovernor::SyncAction::Defer);
        QCOMPARE(gov.scheduledAckAtMs(), int64_t{1110});

        // Early wakeup before scheduledAtMs returns nullopt and keeps pending ACK intact
        QVERIFY(!gov.pollDeferredAck(1109).has_value());
        QVERIFY(gov.hasPendingAck());

        // Polling deferred ACK past probeIdleThresholdMs consumes ACK without stealing shouldProbe
        const auto ackTs = gov.pollDeferredAck(4000);
        QVERIFY(ackTs.has_value());
        QCOMPARE(*ackTs, int64_t{50001});
        QVERIFY(!gov.hasPendingAck());

        const auto livePoll = gov.poll(4000);
        QCOMPARE(livePoll.liveness, SyncGovernor::Liveness::Probing);
        QVERIFY(livePoll.shouldProbe);

        // 2) Headless GuacClient (tunnel_ == nullptr) MUST reliably fire deferred gesture sync <= 200ms
        GuacClient client;
        QVector<qint64> sentSyncs;
        client.setSendCallback([&](const QString& op, const QStringList& args) {
            if (op == QLatin1String("sync") && !args.isEmpty()) {
                sentSyncs.append(args.at(0).toLongLong());
            }
        });
        client.setGestureActive(true);
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("77777")}});
        QVERIFY(sentSyncs.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(sentSyncs.size(), 1, 500);
        QCOMPARE(sentSyncs.at(0), qint64{77777});
    }

    void regressionDuplicateImgStreamIndexNeverDeadlocks()
    {
        GuacClient client;
        client.setAsyncImageDecode(true);

        QVector<qint64> synced;
        connect(&client, &GuacClient::synced, this, [&](qint64 ts) { synced.append(ts); });

        client.processInstruction({QStringLiteral("size"), {QStringLiteral("0"), QStringLiteral("32"), QStringLiteral("32")}});

        // Open img stream 5 WITHOUT sending 'end', then flush frame 1
        client.processInstruction({QStringLiteral("img"), {QStringLiteral("5"), QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("image/png"), QStringLiteral("0"), QStringLiteral("0")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("3001")}});
        QVERIFY(synced.isEmpty());

        // Server reuses stream index 5 for a second valid img stream without closing the first
        const QByteArray greenPng = makeSolidPng(8, 8, QColor(20, 230, 80, 255));
        client.processInstruction({QStringLiteral("img"), {QStringLiteral("5"), QStringLiteral("14"), QStringLiteral("0"), QStringLiteral("image/png"), QStringLiteral("4"), QStringLiteral("4")}});
        client.processInstruction({QStringLiteral("blob"), {QStringLiteral("5"), QString::fromLatin1(greenPng.toBase64())}});
        client.processInstruction({QStringLiteral("end"), {QStringLiteral("5")}});
        client.processInstruction({QStringLiteral("sync"), {QStringLiteral("3002")}});

        // Both frames MUST unblock and flush cleanly without deadlock!
        QTRY_COMPARE_WITH_TIMEOUT(synced.size(), 2, 5000);
        QCOMPARE(synced, (QVector<qint64>{3001, 3002}));
        QCOMPARE(client.display().renderComposite().pixelColor(6, 6), QColor(20, 230, 80, 255));
    }

    void regressionUnpacedStreamIndexNeverInterleaves()
    {
        GuacClient client;
        client.setOutboundAckPacing(false);

        QVector<QPair<QString, QString>> opsAndStream;
        client.setSendCallback([&](const QString& op, const QStringList& args) {
            opsAndStream.append({op, args.isEmpty() ? QString() : args.at(0)});
        });

        // Two consecutive multi-blob argv streams in the same tick must receive distinct stream IDs
        const QString bigVal(14000, QLatin1Char('A'));
        client.sendArgumentValue(QStringLiteral("param1"), bigVal);
        client.sendArgumentValue(QStringLiteral("param2"), bigVal);

        QVERIFY(opsAndStream.size() >= 8);
        QCOMPARE(opsAndStream.at(0).first, QStringLiteral("argv"));
        QCOMPARE(opsAndStream.at(0).second, QStringLiteral("0"));

        int secondArgvIdx = -1;
        for (int i = 1; i < opsAndStream.size(); ++i) {
            if (opsAndStream.at(i).first == QLatin1String("argv")) {
                secondArgvIdx = i;
                break;
            }
        }
        QVERIFY(secondArgvIdx > 0);
        QCOMPARE(opsAndStream.at(secondArgvIdx).second, QStringLiteral("1"));
        QCOMPARE(opsAndStream.at(secondArgvIdx - 1).first, QStringLiteral("end"));
        QCOMPARE(opsAndStream.at(secondArgvIdx - 1).second, QStringLiteral("0"));
    }
};

QTEST_MAIN(TestConformance)
#include "test_conformance.moc"
