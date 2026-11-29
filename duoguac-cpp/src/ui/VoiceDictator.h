#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <cstdint>

namespace duoguac {

/**
 * Pure C++ two-pass local offline speech-to-text controller for DuoLinux.
 *
 * Pass 1 (Live Draft while speaking):
 *   Streams 16 kHz mono signed 16-bit PCM from PipeWire (pw-record --raw,
 *   arecord fallback), computes real-time RMS audio levels, and periodically
 *   runs a single-flight low-priority (nice +12, 2 threads) fast draft pass
 *   (ggml-tiny.en-q5_1) on a rolling snapshot so the user sees live text as
 *   they speak without bogging down remote desktop rendering.
 *
 * Pass 2 (Final Full-Context Revision on Stop):
 *   Immediately cancels any in-flight draft, packages the complete uncut
 *   recording into a RIFF/WAVE file in C++, and runs a full-context cleanup
 *   pass (ggml-base.en-q5_1 when two-pass polish is enabled, or selected model;
 *   nice +10, max 4 threads, dynamic --audio-ctx) to revise punctuation and
 *   multi-clause context before sending to the remote desktop.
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

    static constexpr int kDefaultMaxRecordSeconds = 15;
    static constexpr int kMinMaxRecordSeconds = 5;
    static constexpr int kMaxMaxRecordSeconds = 30;
    static constexpr int kDefaultDraftIntervalMs = 1500;

    explicit VoiceDictator(QObject* parent = nullptr);
    ~VoiceDictator() override;

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool isReady() const;
    [[nodiscard]] QString statusSummary() const;

    [[nodiscard]] QString resolvedWhisperBinary() const;
    [[nodiscard]] QString resolvedModelPath() const;
    [[nodiscard]] QString resolvedDraftModelPath() const;
    [[nodiscard]] QString resolvedFinalModelPath() const;
    [[nodiscard]] QString resolvedRecorderBinary() const;

    void setWhisperBinaryOverride(const QString& path);
    void setModelPathOverride(const QString& path);
    void setRecorderOverride(const QString& program, const QStringList& args);
    void setThreadCount(int threads);
    [[nodiscard]] int threadCount() const noexcept { return threadCount_; }

    void setMaxRecordingSeconds(int seconds);
    [[nodiscard]] int maxRecordingSeconds() const noexcept { return maxRecordSeconds_; }

    void setLiveDraftEnabled(bool enabled);
    [[nodiscard]] bool isLiveDraftEnabled() const noexcept { return liveDraftEnabled_; }

    void setTwoPassPolishEnabled(bool enabled);
    [[nodiscard]] bool isTwoPassPolishEnabled() const noexcept { return twoPassPolishEnabled_; }

    // Exposed for deterministic testing (default 1500ms, min 100ms).
    void setDraftIntervalMs(int ms);
    void setDraftMinAudioBytes(qsizetype bytes);

    [[nodiscard]] qint64 lastTranscriptionMs() const noexcept { return lastTranscribeMs_; }
    [[nodiscard]] double lastAudioDurationSec() const noexcept { return lastAudioDurationSec_; }
    [[nodiscard]] double lastRealtimeFactor() const noexcept;
    [[nodiscard]] QString currentDraftText() const { return currentDraftText_; }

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
    [[nodiscard]] static int computeAudioContext(double durationSec) noexcept;
    [[nodiscard]] static QString sanitizeTranscript(const QString& rawOutput);
    [[nodiscard]] static QString findWhisperBinary();
    [[nodiscard]] static QStringList findAvailableModels();
    [[nodiscard]] static QString findRecorderBinary();

signals:
    void stateChanged(duoguac::VoiceDictator::State state, const QString& statusText);
    void inputLevelChanged(float level);
    void partialTranscriptionReady(const QString& draftText);
    void transcriptionReady(const QString& text);
    void errorOccurred(const QString& message);

private:
    void setState(State next, const QString& statusText);
    void cancelInternal(bool emitSignals);
    void cancelDraft();
    void cleanupTempWav();
    void cleanupDraftWav();
    void maybeLaunchDraftPass();
    void launchTranscription(const QString& wavPath, double durationSec);

    State state_ = State::Idle;
    QProcess* recorderProc_ = nullptr;
    QProcess* draftProc_ = nullptr;
    QProcess* whisperProc_ = nullptr;
    QTimer maxRecordTimer_;
    QTimer recordProgressTimer_;
    QTimer draftTimer_;
    QTimer transcribeTimeoutTimer_;
    QElapsedTimer recordElapsed_;
    QElapsedTimer transcribeElapsed_;

    QByteArray pcmBuffer_;
    qsizetype lastDraftPcmBytes_ = 0;
    QString currentDraftText_;
    QString activeWavPath_;
    QString activeDraftWavPath_;
    quint64 wavSeq_ = 0;

    QString whisperBinaryOverride_;
    QString modelPathOverride_;
    QString recorderProgramOverride_;
    QStringList recorderArgsOverride_;
    int threadCount_ = 4;
    int maxRecordSeconds_ = kDefaultMaxRecordSeconds;
    bool liveDraftEnabled_ = true;
    bool twoPassPolishEnabled_ = false;
    int draftIntervalMs_ = kDefaultDraftIntervalMs;
    qsizetype draftMinAudioBytes_ = 38400; // 1.2s @ 16kHz mono s16
    qint64 lastTranscribeMs_ = 0;
    double lastAudioDurationSec_ = 0.0;
};

} // namespace duoguac
