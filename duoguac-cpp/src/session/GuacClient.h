#pragma once

#include "core/GuacInstruction.h"
#include "core/GuacKeysyms.h"
#include "core/GuacParser.h"
#include "core/GuacStatus.h"
#include "session/GuacAudioPlayer.h"
#include "session/GuacDisplay.h"
#include "session/SyncGovernor.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>

namespace duoguac {

class GuacTunnel;

/**
 * Guacamole 1.6.0 protocol session client.
 *
 * Bridges GuacTunnel (or injected test instructions) to:
 * - GuacDisplay (layered 2D frame rendering, dirty-region cache & cursor classification)
 * - Off-GUI-thread bounded QThreadPool PNG/JPEG/WebP tile decoding (generation-guarded)
 * - SyncGovernor presentation-gated & gesture-paced sync ACKs
 * - Input-First outbound scheduler & ACK-paced clipboard blob streaming
 * - GuacAudioPlayer (frame-aligned jitter-buffered raw PCM playback)
 * - UTF-8 byte-safe two-way clipboard & `required`/`argv` negotiation
 */
class GuacClient : public QObject {
    Q_OBJECT

public:
    using SendCallback = std::function<void(const QString& opcode, const QStringList& args)>;

    explicit GuacClient(QObject* parent = nullptr);
    ~GuacClient() override;

    void attachTunnel(GuacTunnel* tunnel);
    void setSendCallback(SendCallback callback);

    void setAsyncImageDecode(bool enabled);
    [[nodiscard]] bool isAsyncImageDecodeEnabled() const noexcept { return asyncImageDecode_; }

    void setPresentationGatedSync(bool enabled);
    [[nodiscard]] bool isPresentationGatedSyncEnabled() const noexcept { return presentationGatedSync_; }
    void notifyFramePresented(qint64 timestamp);
    void setGestureActive(bool active);

    void setOutboundAckPacing(bool enabled);
    [[nodiscard]] bool isOutboundAckPacingEnabled() const noexcept { return outboundAckPacing_; }
    void setAckWatchdogMs(int ms);
    [[nodiscard]] int activeOutboundStreamCount() const noexcept { return static_cast<int>(activeOutputStreams_.size()); }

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
    int sendClipboardText(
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
    void clipboardStreamFinished(int streamIndex, bool ackedByServer);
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

    struct OutboundPacedStream {
        int streamIndex = 0;
        std::deque<QString> pendingBase64Blobs;
        bool endSent = false;
        int64_t lastActivityMonoMs = 0;
    };

    void sendInstruction(const QString& opcode, const QStringList& args = {});
    void sendBulkInstruction(const QString& opcode, const QStringList& args = {});
    void emitSyncAckNow(qint64 timestamp);
    void handleSyncDecision(const SyncGovernor::SyncDecision& decision);
    void onDeferredSyncTimeout();
    void onPresentationFallbackTimeout();
    void onAckWatchdogTick();
    void advanceOutboundStreamOnAck(int streamIndex, GuacStatusCode code);
    void flushUnackedStream(int streamIndex);
    [[nodiscard]] SyncGovernor& activeSyncGovernor() noexcept;
    [[nodiscard]] int64_t nowMonotonicMs() const noexcept;

    int allocateStreamIndex();
    void releaseStreamIndex(int index);
    void insertIncomingStream(int streamIdx, IncomingStream stream);
    void sendBlobEncodedText(int streamIndex, const QString& text);

    GuacTunnel* tunnel_ = nullptr;
    SendCallback sendCallback_;
    GuacDisplay display_;
    QString connectionName_;
    bool audioMuted_ = false;
    qint64 lastSyncedTimestamp_ = -1;
    std::optional<qint64> pendingPresentationSyncTs_;

    bool asyncImageDecode_ = false;
    bool presentationGatedSync_ = false;
    bool outboundAckPacing_ = false;
    int ackWatchdogMs_ = 250;
    double lastNetworkJitterMs_ = 10.0;

    QThreadPool decodePool_;
    std::atomic<uint64_t> generation_{0};

    SyncGovernor localSyncGovernor_;
    QElapsedTimer monoClock_;
    QTimer deferredSyncTimer_;
    QTimer presentationFallbackTimer_;
    QTimer ackWatchdogTimer_;

    QHash<int, IncomingStream> incomingStreams_;
    std::unordered_map<int, OutboundPacedStream> outboundStreams_;
    std::unordered_map<int, std::unique_ptr<GuacAudioPlayer>> audioPlayers_;
    std::unordered_map<int, std::shared_ptr<GuacParser>> nestedParsers_;
    QSet<int> activeOutputStreams_;
    int nextStreamIndex_ = 0;
};

} // namespace duoguac
