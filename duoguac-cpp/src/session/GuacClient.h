#pragma once

#include "core/GuacInstruction.h"
#include "core/GuacKeysyms.h"
#include "core/GuacParser.h"
#include "core/GuacStatus.h"
#include "session/GuacAudioPlayer.h"
#include "session/GuacDisplay.h"

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>

namespace duoguac {

class GuacTunnel;

/**
 * Guacamole 1.6.0 protocol session client.
 *
 * Bridges GuacTunnel (or injected test instructions) to:
 * - GuacDisplay (layered 2D frame rendering & cursor)
 * - GuacAudioPlayer (raw PCM playback)
 * - UTF-8 byte-safe two-way clipboard
 * - `required` / `argv` parameter negotiation
 * - Mouse, keyboard, and viewport resize outgoing instructions
 */
class GuacClient : public QObject {
    Q_OBJECT

public:
    using SendCallback = std::function<void(const QString& opcode, const QStringList& args)>;

    explicit GuacClient(QObject* parent = nullptr);
    ~GuacClient() override;

    void attachTunnel(GuacTunnel* tunnel);
    void setSendCallback(SendCallback callback);

    [[nodiscard]] GuacDisplay& display() noexcept { return display_; }
    [[nodiscard]] const GuacDisplay& display() const noexcept { return display_; }

    [[nodiscard]] const QString& connectionName() const noexcept { return connectionName_; }
    [[nodiscard]] bool isAudioMuted() const noexcept { return audioMuted_; }
    void setAudioMuted(bool muted);

    void reset();

    // Incoming protocol instruction dispatcher (connected to tunnel or driven by tests)
    void processInstruction(const GuacInstruction& instruction);

    // Outgoing input & session instructions
    void sendSize(int width, int height);
    void sendMouseState(int x, int y, int buttonMask);
    void sendKeyEvent(bool pressed, uint32_t keysym);
    void sendKeyEvents(const QVector<KeyEvent>& events);
    void sendClipboardText(
        const QString& text,
        const QString& mimetype = QStringLiteral("text/plain"));
    void sendArgumentValue(const QString& name, const QString& value);
    void sendAck(int streamIndex, const QString& message, GuacStatusCode code);

    [[nodiscard]] static QStringList supportedImageMimetypes();

signals:
    void connectionNameChanged(const QString& name);
    void synced(qint64 timestamp);
    void clipboardReceived(const QString& mimetype, const QByteArray& data);
    void clipboardTextReceived(const QString& text);
    void parametersRequired(const QStringList& parameterNames);
    void argumentValueReceived(const QString& name, const QString& value);
    void multiTouchSupported(int layerIndex, int maxTouches);
    void streamAckReceived(int streamIndex, duoguac::GuacStatusCode code, const QString& reason);
    void protocolError(duoguac::GuacStatusCode code, const QString& message);
    void disconnectedByServer();

private:
    struct IncomingStream {
        enum class Kind {
            Image,
            Clipboard,
            Audio,
            Argv,
        };

        Kind kind = Kind::Image;
        QString mimetype;
        QString name;
        QByteArray buffer;
        std::shared_ptr<QImage> decodedImage;
        std::shared_ptr<std::atomic<bool>> blockedFlag;
    };

    void sendInstruction(const QString& opcode, const QStringList& args = {});
    int allocateStreamIndex();
    void releaseStreamIndex(int index);
    void sendBlobEncodedText(int streamIndex, const QString& text);

    GuacTunnel* tunnel_ = nullptr;
    SendCallback sendCallback_;
    GuacDisplay display_;
    QString connectionName_;
    bool audioMuted_ = false;
    qint64 lastSyncedTimestamp_ = -1;

    QHash<int, IncomingStream> incomingStreams_;
    std::unordered_map<int, std::unique_ptr<GuacAudioPlayer>> audioPlayers_;
    std::unordered_map<int, std::shared_ptr<GuacParser>> nestedParsers_;
    QSet<int> activeOutputStreams_;
    uint64_t resetGen_ = 0;
};

} // namespace duoguac
