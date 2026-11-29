#pragma once

#include <QByteArray>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>

namespace duoguac {

/**
 * Pure C++ local offline speech-to-text controller for DuoLinux.
 *
 * Streams 16 kHz mono signed 16-bit PCM directly from PipeWire (pw-record --raw,
 * with arecord fallback), computes real-time RMS audio levels for UI feedback,
 * packages a valid RIFF/WAVE file in C++, and invokes native ARM64 whisper.cpp
 * (whisper-cli) completely offline.
 */
class VoiceDictator : public QObject {
    Q_OBJECT

public:
    enum class State {
        Idle,
        Recording,
        Transcribing,
    };
    Q_ENUM(State)

    explicit VoiceDictator(QObject* parent = nullptr);
    ~VoiceDictator() override;

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool isReady() const;
    [[nodiscard]] QString statusSummary() const;

    [[nodiscard]] QString resolvedWhisperBinary() const;
    [[nodiscard]] QString resolvedModelPath() const;
    [[nodiscard]] QString resolvedRecorderBinary() const;

    void setWhisperBinaryOverride(const QString& path);
    void setModelPathOverride(const QString& path);
    void setRecorderOverride(const QString& program, const QStringList& args);
    void setThreadCount(int threads);

    void toggleRecording();
    void startRecording();
    void stopAndTranscribe();
    void cancel();

    // Pure C++ utilities (exposed for unit testing)
    [[nodiscard]] static QByteArray buildWavFromPcm16(
        const QByteArray& pcm,
        uint32_t sampleRate = 16000,
        uint16_t channels = 1);
    [[nodiscard]] static float computeRmsLevel(const QByteArray& pcm16Chunk);
    [[nodiscard]] static QString sanitizeTranscript(const QString& rawOutput);
    [[nodiscard]] static QString findWhisperBinary();
    [[nodiscard]] static QStringList findAvailableModels();
    [[nodiscard]] static QString findRecorderBinary();

signals:
    void stateChanged(duoguac::VoiceDictator::State state, const QString& statusText);
    void inputLevelChanged(float level);
    void transcriptionReady(const QString& text);
    void errorOccurred(const QString& message);

private:
    void setState(State next, const QString& statusText);
    void cancelInternal(bool emitSignals);
    void cleanupTempWav();
    void launchTranscription(const QString& wavPath);

    State state_ = State::Idle;
    QProcess* recorderProc_ = nullptr;
    QProcess* whisperProc_ = nullptr;
    QTimer maxRecordTimer_;
    QTimer transcribeTimeoutTimer_;

    QByteArray pcmBuffer_;
    QString activeWavPath_;
    quint64 wavSeq_ = 0;

    QString whisperBinaryOverride_;
    QString modelPathOverride_;
    QString recorderProgramOverride_;
    QStringList recorderArgsOverride_;
    int threadCount_ = 4;
};

} // namespace duoguac
