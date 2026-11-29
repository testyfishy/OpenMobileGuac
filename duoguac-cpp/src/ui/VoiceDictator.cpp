#include "ui/VoiceDictator.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThread>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef Q_OS_UNIX
#include <sys/resource.h>
#endif

namespace duoguac {

namespace {

constexpr uint32_t kSampleRate = 16000;
constexpr uint16_t kChannels = 1;
constexpr uint16_t kBitsPerSample = 16;
constexpr qsizetype kBytesPerSecond = kSampleRate * kChannels * (kBitsPerSample / 8);
constexpr qsizetype kMinPcmBytes = kBytesPerSecond / 10;     // 100 ms
constexpr qsizetype kDraftMaxWindowBytes = kBytesPerSecond * 10; // Cap rolling draft window to 10s
constexpr qsizetype kDraftMinNewBytes = kBytesPerSecond / 2; // 0.5s new audio before re-drafting
constexpr int kMinSafeAudioCtx = 384;                        // Prevents Whisper repetition loops on short clips
constexpr int kMaxAudioCtx = 1500;                           // Full 30s encoder context
constexpr int kWhisperChildNice = 10;                        // Final pass priority
constexpr int kDraftChildNice = 12;                          // Even lighter priority while recording

void appendLe16(QByteArray& out, uint16_t value)
{
    const uint16_t le = qToLittleEndian(value);
    out.append(reinterpret_cast<const char*>(&le), sizeof(le));
}

void appendLe32(QByteArray& out, uint32_t value)
{
    const uint32_t le = qToLittleEndian(value);
    out.append(reinterpret_cast<const char*>(&le), sizeof(le));
}

int fastModelRank(const QString& fileName)
{
    // Duo ARMv8-A NEON 5-model x 12-clip benchmark winner:
    // ggml-tiny.en-q8_0 (4.30x RT, 5.2% WER, 95.7 MB RSS) beats both q5_1
    // (byte-aligned 8-bit NEON avoids 5-bit unpack overhead) and base models
    // on overall speed-to-accuracy cost-performance.
    const QString lower = fileName.toLower();
    if (lower.contains(QLatin1String("tiny.en-q8"))) {
        return 0;
    }
    if (lower.contains(QLatin1String("tiny.en-q5"))) {
        return 1;
    }
    if (lower.contains(QLatin1String("tiny.en"))) {
        return 2;
    }
    if (lower.contains(QLatin1String("base.en-q8"))) {
        return 3;
    }
    if (lower.contains(QLatin1String("base.en-q5"))) {
        return 4;
    }
    if (lower.contains(QLatin1String("base.en"))) {
        return 5;
    }
    if (lower.contains(QLatin1String("tiny"))) {
        return 6;
    }
    if (lower.contains(QLatin1String("base"))) {
        return 7;
    }
    return 10;
}

int polishModelRank(const QString& fileName)
{
    // Optional prose-polish final model: base.en-q8_0 runs 23% faster than
    // base.en-q5_1 on Duo ARMv8 NEON (2.82x vs 2.29x RT).
    const QString lower = fileName.toLower();
    if (lower.contains(QLatin1String("base.en-q8"))) {
        return 0;
    }
    if (lower.contains(QLatin1String("base.en-q5"))) {
        return 1;
    }
    if (lower.contains(QLatin1String("base.en"))) {
        return 2;
    }
    if (lower.contains(QLatin1String("base"))) {
        return 3;
    }
    if (lower.contains(QLatin1String("tiny.en-q8"))) {
        return 4;
    }
    if (lower.contains(QLatin1String("tiny.en-q5"))) {
        return 5;
    }
    return 10;
}

QString pickBestModelByRank(const QStringList& models, int (*rankFn)(const QString&))
{
    if (models.isEmpty()) {
        return {};
    }
    QString best = models.first();
    int bestRank = rankFn(QFileInfo(best).fileName());
    for (int i = 1; i < models.size(); ++i) {
        const QString& candidate = models.at(i);
        const int r = rankFn(QFileInfo(candidate).fileName());
        if (r < bestRank) {
            bestRank = r;
            best = candidate;
        }
    }
    return best;
}

} // namespace

VoiceDictator::VoiceDictator(QObject* parent)
    : QObject(parent)
{
    const int ideal = QThread::idealThreadCount();
    if (ideal >= 2) {
        threadCount_ = std::clamp(ideal / 2, 2, 4);
    }

    maxRecordTimer_.setSingleShot(true);
    connect(&maxRecordTimer_, &QTimer::timeout, this, [this]() {
        if (state_ == State::Recording) {
            stopAndTranscribe();
        }
    });

    recordProgressTimer_.setSingleShot(false);
    connect(&recordProgressTimer_, &QTimer::timeout, this, [this]() {
        if (state_ != State::Recording) {
            recordProgressTimer_.stop();
            return;
        }
        const int elapsedSec = std::clamp(
            static_cast<int>(recordElapsed_.elapsed() / 1000),
            0,
            maxRecordSeconds_);
        emit stateChanged(
            State::Recording,
            QStringLiteral("Listening %1s / %2s • tap to stop & polish")
                .arg(elapsedSec)
                .arg(maxRecordSeconds_));
    });

    draftTimer_.setSingleShot(false);
    connect(&draftTimer_, &QTimer::timeout, this, &VoiceDictator::maybeLaunchDraftPass);

    transcribeTimeoutTimer_.setSingleShot(true);
    connect(&transcribeTimeoutTimer_, &QTimer::timeout, this, [this]() {
        if (state_ == State::Transcribing) {
            cancel();
            emit errorOccurred(QStringLiteral("Voice transcription timed out."));
        }
    });
}

VoiceDictator::~VoiceDictator()
{
    cancelInternal(false);
}

QByteArray VoiceDictator::buildWavFromPcm16(
    const QByteArray& pcm,
    uint32_t sampleRate,
    uint16_t channels)
{
    const uint16_t bitsPerSample = 16;
    const uint16_t blockAlign = static_cast<uint16_t>(channels * (bitsPerSample / 8));
    const uint32_t byteRate = sampleRate * blockAlign;
    const uint32_t dataBytes = static_cast<uint32_t>(pcm.size() - (pcm.size() % blockAlign));
    const uint32_t riffSize = 36u + dataBytes;

    QByteArray wav;
    wav.reserve(44 + static_cast<qsizetype>(dataBytes));
    wav.append("RIFF", 4);
    appendLe32(wav, riffSize);
    wav.append("WAVE", 4);

    wav.append("fmt ", 4);
    appendLe32(wav, 16u);
    appendLe16(wav, 1u); // PCM
    appendLe16(wav, channels);
    appendLe32(wav, sampleRate);
    appendLe32(wav, byteRate);
    appendLe16(wav, blockAlign);
    appendLe16(wav, bitsPerSample);

    wav.append("data", 4);
    appendLe32(wav, dataBytes);
    if (dataBytes > 0) {
        wav.append(pcm.constData(), static_cast<qsizetype>(dataBytes));
    }
    return wav;
}

float VoiceDictator::computeRmsLevel(const QByteArray& pcm16Chunk)
{
    const qsizetype sampleCount = pcm16Chunk.size() / 2;
    if (sampleCount <= 0) {
        return 0.0f;
    }
    double sumSq = 0.0;
    const char* raw = pcm16Chunk.constData();
    for (qsizetype i = 0; i < sampleCount; ++i) {
        int16_t s = 0;
        std::memcpy(&s, raw + i * 2, sizeof(s));
        const double norm = static_cast<double>(qFromLittleEndian(s)) / 32768.0;
        sumSq += norm * norm;
    }
    const double rms = std::sqrt(sumSq / static_cast<double>(sampleCount));
    if (rms <= 1e-6) {
        return 0.0f;
    }
    // Logarithmic dBFS VU meter tuned for the Duo's built-in MEMS microphone:
    // -52 dBFS (ambient floor) -> 0.0, -34 dBFS (normal speech) -> ~0.45,
    // -12 dBFS (loud speech) -> 1.0.
    constexpr double kFloorDb = -52.0;
    constexpr double kCeilDb = -12.0;
    const double dbfs = 20.0 * std::log10(rms);
    const double scaled = (dbfs - kFloorDb) / (kCeilDb - kFloorDb);
    return static_cast<float>(std::clamp(scaled, 0.0, 1.0));
}

int VoiceDictator::computeAudioContext(double durationSec) noexcept
{
    if (!std::isfinite(durationSec) || durationSec <= 0.0) {
        return kMinSafeAudioCtx;
    }
    const int needed = static_cast<int>(std::ceil(durationSec * 50.0)) + 64;
    const int aligned = ((needed + 63) / 64) * 64;
    return std::clamp(aligned, kMinSafeAudioCtx, kMaxAudioCtx);
}

QString VoiceDictator::sanitizeTranscript(const QString& rawOutput)
{
    QString text = rawOutput;
    static const QRegularExpression tsRe(
        QStringLiteral(R"(\[\d{2}:\d{2}:\d{2}\.\d{3}\s*-->\s*\d{2}:\d{2}:\d{2}\.\d{3}\])"));
    text.remove(tsRe);

    static const QRegularExpression bracketTagRe(
        QStringLiteral(R"(\[(?:BLANK_AUDIO|INAUDIBLE|SILENCE|NOISE|MUSIC|APPLAUSE|LAUGHTER|[^\]]*silence[^\]]*)\])"),
        QRegularExpression::CaseInsensitiveOption);
    text.remove(bracketTagRe);

    static const QRegularExpression parenTagRe(
        QStringLiteral(R"(\((?:blank audio|inaudible|silence|noise|music|applause|laughter|sighs|clears throat)\))"),
        QRegularExpression::CaseInsensitiveOption);
    text.remove(parenTagRe);

    static const QRegularExpression wsRe(QStringLiteral(R"(\s+)"));
    text.replace(wsRe, QStringLiteral(" "));
    return text.trimmed();
}

QString VoiceDictator::findWhisperBinary()
{
    const QString home = QDir::homePath();
    const QStringList candidates = {
        home + QStringLiteral("/.local/bin/whisper-cli"),
        QStringLiteral("/usr/local/bin/whisper-cli"),
        QStringLiteral("/usr/bin/whisper-cli"),
        home + QStringLiteral("/.local/bin/whisper-cpp"),
        QStringLiteral("/usr/local/bin/whisper-cpp"),
    };
    for (const QString& path : candidates) {
        const QFileInfo fi(path);
        if (fi.exists() && fi.isExecutable()) {
            return fi.absoluteFilePath();
        }
    }
    QString found = QStandardPaths::findExecutable(QStringLiteral("whisper-cli"));
    if (!found.isEmpty()) {
        return found;
    }
    return QStandardPaths::findExecutable(QStringLiteral("whisper-cpp"));
}

QStringList VoiceDictator::findAvailableModels()
{
    const QString home = QDir::homePath();
    const QStringList dirs = {
        home + QStringLiteral("/.local/share/DuoGuac/models"),
        QStringLiteral("/usr/local/share/DuoGuac/models"),
        QStringLiteral("/usr/share/whisper.cpp"),
        home + QStringLiteral("/.cache/whisper"),
    };

    QStringList models;
    for (const QString& dirPath : dirs) {
        const QDir dir(dirPath);
        if (!dir.exists()) {
            continue;
        }
        const QStringList entries = dir.entryList({QStringLiteral("ggml-*.bin")}, QDir::Files | QDir::Readable);
        for (const QString& entry : entries) {
            const QString fullPath = dir.absoluteFilePath(entry);
            if (!models.contains(fullPath)) {
                models.append(fullPath);
            }
        }
    }

    std::sort(models.begin(), models.end(), [](const QString& a, const QString& b) {
        const QString fa = QFileInfo(a).fileName();
        const QString fb = QFileInfo(b).fileName();
        const int ra = fastModelRank(fa);
        const int rb = fastModelRank(fb);
        if (ra != rb) {
            return ra < rb;
        }
        return fa < fb;
    });
    return models;
}

QString VoiceDictator::findRecorderBinary()
{
    QString pw = QStandardPaths::findExecutable(QStringLiteral("pw-record"));
    if (!pw.isEmpty()) {
        return pw;
    }
    return QStandardPaths::findExecutable(QStringLiteral("arecord"));
}

QString VoiceDictator::resolvedWhisperBinary() const
{
    if (!whisperBinaryOverride_.trimmed().isEmpty()) {
        return whisperBinaryOverride_.trimmed();
    }
    return findWhisperBinary();
}

QString VoiceDictator::resolvedModelPath() const
{
    return resolvedFinalModelPath();
}

QString VoiceDictator::resolvedDraftModelPath() const
{
    if (!modelPathOverride_.trimmed().isEmpty()) {
        return modelPathOverride_.trimmed();
    }
    return pickBestModelByRank(findAvailableModels(), &fastModelRank);
}

QString VoiceDictator::resolvedFinalModelPath() const
{
    if (!modelPathOverride_.trimmed().isEmpty()) {
        return modelPathOverride_.trimmed();
    }
    const QStringList models = findAvailableModels();
    if (twoPassPolishEnabled_) {
        return pickBestModelByRank(models, &polishModelRank);
    }
    return pickBestModelByRank(models, &fastModelRank);
}

QString VoiceDictator::resolvedRecorderBinary() const
{
    if (!recorderProgramOverride_.trimmed().isEmpty()) {
        return recorderProgramOverride_.trimmed();
    }
    return findRecorderBinary();
}

bool VoiceDictator::isReady() const
{
    return !resolvedWhisperBinary().isEmpty()
        && !resolvedFinalModelPath().isEmpty()
        && !resolvedRecorderBinary().isEmpty();
}

QString VoiceDictator::statusSummary() const
{
    const QString bin = resolvedWhisperBinary();
    const QString draftModel = resolvedDraftModelPath();
    const QString finalModel = resolvedFinalModelPath();
    const QString rec = resolvedRecorderBinary();
    if (rec.isEmpty()) {
        return QStringLiteral("No audio recorder (pw-record / arecord) found");
    }
    if (bin.isEmpty()) {
        return QStringLiteral("whisper-cli not installed (~/.local/bin/whisper-cli)");
    }
    if (finalModel.isEmpty()) {
        return QStringLiteral("No whisper model in ~/.local/share/DuoGuac/models/");
    }
    const QString draftName = QFileInfo(draftModel).fileName();
    const QString finalName = QFileInfo(finalModel).fileName();
    if (liveDraftEnabled_ && draftName != finalName) {
        return QStringLiteral("Ready • Live: %1 → Final: %2 • max %3s")
            .arg(draftName, finalName)
            .arg(maxRecordSeconds_);
    }
    return QStringLiteral("Ready • %1 • max %2s (%3 threads, nice +10)")
        .arg(finalName)
        .arg(maxRecordSeconds_)
        .arg(threadCount_);
}

void VoiceDictator::setWhisperBinaryOverride(const QString& path)
{
    whisperBinaryOverride_ = path.trimmed();
}

void VoiceDictator::setModelPathOverride(const QString& path)
{
    modelPathOverride_ = path.trimmed();
}

void VoiceDictator::setRecorderOverride(const QString& program, const QStringList& args)
{
    recorderProgramOverride_ = program.trimmed();
    recorderArgsOverride_ = args;
}

void VoiceDictator::setThreadCount(int threads)
{
    threadCount_ = std::clamp(threads, 1, 6);
}

void VoiceDictator::setMaxRecordingSeconds(int seconds)
{
    maxRecordSeconds_ = std::clamp(seconds, kMinMaxRecordSeconds, kMaxMaxRecordSeconds);
}

void VoiceDictator::setLiveDraftEnabled(bool enabled)
{
    liveDraftEnabled_ = enabled;
    if (!enabled) {
        draftTimer_.stop();
        cancelDraft();
    }
}

void VoiceDictator::setTwoPassPolishEnabled(bool enabled)
{
    twoPassPolishEnabled_ = enabled;
}

void VoiceDictator::setDraftIntervalMs(int ms)
{
    draftIntervalMs_ = std::clamp(ms, 100, 5000);
}

void VoiceDictator::setDraftMinAudioBytes(qsizetype bytes)
{
    draftMinAudioBytes_ = std::max<qsizetype>(kMinPcmBytes, bytes);
}

double VoiceDictator::lastRealtimeFactor() const noexcept
{
    if (lastTranscribeMs_ <= 0 || lastAudioDurationSec_ <= 0.0) {
        return 0.0;
    }
    return (lastAudioDurationSec_ * 1000.0) / static_cast<double>(lastTranscribeMs_);
}

void VoiceDictator::toggleRecording()
{
    switch (state_) {
    case State::Idle:
        startRecording();
        break;
    case State::Recording:
        stopAndTranscribe();
        break;
    case State::Transcribing:
        cancel();
        break;
    }
}

void VoiceDictator::startRecording()
{
    if (state_ != State::Idle) {
        return;
    }

    const QString recBin = resolvedRecorderBinary();
    if (recBin.isEmpty()) {
        emit errorOccurred(QStringLiteral("No microphone recorder found (install pipewire or alsa-utils)."));
        return;
    }
    const QString whisperBin = resolvedWhisperBinary();
    if (whisperBin.isEmpty()) {
        emit errorOccurred(QStringLiteral("Local C++ whisper-cli not found in ~/.local/bin/."));
        return;
    }
    const QString modelPath = resolvedFinalModelPath();
    if (modelPath.isEmpty()) {
        emit errorOccurred(QStringLiteral("No offline Whisper model found in ~/.local/share/DuoGuac/models/."));
        return;
    }

    const qsizetype maxPcmBytes = kBytesPerSecond * static_cast<qsizetype>(maxRecordSeconds_);
    pcmBuffer_.clear();
    pcmBuffer_.reserve(std::min<qsizetype>(maxPcmBytes, kBytesPerSecond * 6));
    lastDraftPcmBytes_ = 0;
    currentDraftText_.clear();

    recorderProc_ = new QProcess(this);
    QProcess* proc = recorderProc_;
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc, maxPcmBytes]() {
        if (proc != recorderProc_ || state_ != State::Recording) {
            return;
        }
        const QByteArray chunk = proc->readAllStandardOutput();
        if (chunk.isEmpty()) {
            return;
        }
        const qsizetype room = maxPcmBytes - pcmBuffer_.size();
        if (room > 0) {
            pcmBuffer_.append(chunk.constData(), std::min(room, chunk.size()));
        }
        emit inputLevelChanged(computeRmsLevel(chunk));
        if (pcmBuffer_.size() >= maxPcmBytes) {
            stopAndTranscribe();
        }
    });
    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
        if (proc != recorderProc_ || state_ != State::Recording) {
            return;
        }
        const QString msg = QStringLiteral("Mic capture error: %1").arg(proc->errorString());
        cancel();
        emit errorOccurred(msg);
    });

    QStringList args;
    if (!recorderProgramOverride_.isEmpty()) {
        args = recorderArgsOverride_;
    } else if (QFileInfo(recBin).fileName().contains(QLatin1String("pw-record"))) {
        args = {
            QStringLiteral("--raw"),
            QStringLiteral("--rate=16000"),
            QStringLiteral("--channels=1"),
            QStringLiteral("--format=s16"),
            QStringLiteral("-"),
        };
    } else {
        args = {
            QStringLiteral("-q"),
            QStringLiteral("-f"),
            QStringLiteral("S16_LE"),
            QStringLiteral("-r"),
            QStringLiteral("16000"),
            QStringLiteral("-c"),
            QStringLiteral("1"),
            QStringLiteral("-t"),
            QStringLiteral("raw"),
        };
    }

    proc->start(recBin, args, QIODevice::ReadOnly);
    if (!proc->waitForStarted(1500)) {
        const QString err = proc->errorString();
        proc->deleteLater();
        recorderProc_ = nullptr;
        emit errorOccurred(QStringLiteral("Failed to start microphone recorder: %1").arg(err));
        return;
    }

    recordElapsed_.restart();
    maxRecordTimer_.start(maxRecordSeconds_ * 1000);
    recordProgressTimer_.start(250);
    if (liveDraftEnabled_) {
        draftTimer_.start(draftIntervalMs_);
    }
    setState(
        State::Recording,
        QStringLiteral("Listening 0s / %1s • tap to stop & polish").arg(maxRecordSeconds_));
}

void VoiceDictator::maybeLaunchDraftPass()
{
    if (state_ != State::Recording || !liveDraftEnabled_ || draftProc_ != nullptr) {
        return;
    }
    const qsizetype currentBytes = pcmBuffer_.size();
    if (currentBytes < draftMinAudioBytes_) {
        return;
    }
    if (lastDraftPcmBytes_ > 0 && (currentBytes - lastDraftPcmBytes_) < kDraftMinNewBytes) {
        return;
    }

    const QString whisperBin = resolvedWhisperBinary();
    const QString draftModel = resolvedDraftModelPath();
    if (whisperBin.isEmpty() || draftModel.isEmpty()) {
        return;
    }

    lastDraftPcmBytes_ = currentBytes;

    // Keep rolling draft window <= 10s so each live preview completes quickly (~1.5-2.0s)
    // on 2 low-priority threads while leaving 6 cores free.
    const qsizetype windowBytes = std::min(currentBytes, kDraftMaxWindowBytes);
    const qsizetype offset = currentBytes - windowBytes;
    const QByteArray slice(pcmBuffer_.constData() + offset, windowBytes);
    const double sliceDur = static_cast<double>(slice.size()) / static_cast<double>(kBytesPerSecond);
    const QByteArray wavData = buildWavFromPcm16(slice, kSampleRate, kChannels);

    cleanupDraftWav();
    ++wavSeq_;
    const QString draftPath = QDir::tempPath()
        + QStringLiteral("/duoguac_draft_%1_%2.wav")
              .arg(QCoreApplication::applicationPid())
              .arg(wavSeq_);

    QFile wf(draftPath);
    if (!wf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return;
    }
    wf.write(wavData);
    wf.close();
    activeDraftWavPath_ = draftPath;

    draftProc_ = new QProcess(this);
    QProcess* proc = draftProc_;

#ifdef Q_OS_UNIX
    proc->setChildProcessModifier([]() {
        (void)::setpriority(PRIO_PROCESS, 0, kDraftChildNice);
    });
#endif

    connect(
        proc,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this,
        [this, proc](int exitCode, QProcess::ExitStatus exitStatus) {
            if (proc != draftProc_) {
                proc->deleteLater();
                return;
            }
            draftProc_ = nullptr;
            const QString rawStdout = QString::fromUtf8(proc->readAllStandardOutput());
            proc->deleteLater();
            cleanupDraftWav();

            if (state_ != State::Recording || exitStatus != QProcess::NormalExit || exitCode != 0) {
                return;
            }
            const QString cleaned = sanitizeTranscript(rawStdout);
            if (!cleaned.isEmpty() && cleaned != currentDraftText_) {
                currentDraftText_ = cleaned;
                emit partialTranscriptionReady(cleaned);
            }
        });

    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
        if (proc != draftProc_) {
            return;
        }
        draftProc_ = nullptr;
        proc->deleteLater();
        cleanupDraftWav();
    });

    const int draftThreads = std::min(2, threadCount_);
    const int audioCtx = computeAudioContext(sliceDur);
    const QStringList args = {
        QStringLiteral("-m"),
        draftModel,
        QStringLiteral("-f"),
        draftPath,
        QStringLiteral("-l"),
        QStringLiteral("en"),
        QStringLiteral("-t"),
        QString::number(draftThreads),
        QStringLiteral("-bo"),
        QStringLiteral("1"),
        QStringLiteral("-bs"),
        QStringLiteral("1"),
        QStringLiteral("-nf"),
        QStringLiteral("-ac"),
        QString::number(audioCtx),
        QStringLiteral("--no-timestamps"),
        QStringLiteral("--no-prints"),
    };
    proc->start(whisperBin, args, QIODevice::ReadOnly);
}

void VoiceDictator::stopAndTranscribe()
{
    if (state_ != State::Recording) {
        return;
    }
    maxRecordTimer_.stop();
    recordProgressTimer_.stop();
    draftTimer_.stop();
    cancelDraft();

    const qsizetype maxPcmBytes = kBytesPerSecond * static_cast<qsizetype>(maxRecordSeconds_);
    if (recorderProc_ != nullptr) {
        QProcess* proc = recorderProc_;
        recorderProc_ = nullptr;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->terminate();
            if (!proc->waitForFinished(400)) {
                proc->kill();
                proc->waitForFinished(300);
            }
        }
        const QByteArray tail = proc->readAllStandardOutput();
        if (!tail.isEmpty() && pcmBuffer_.size() < maxPcmBytes) {
            const qsizetype room = maxPcmBytes - pcmBuffer_.size();
            pcmBuffer_.append(tail.constData(), std::min(room, tail.size()));
        }
        proc->deleteLater();
    }

    emit inputLevelChanged(0.0f);

    if (pcmBuffer_.size() < kMinPcmBytes) {
        pcmBuffer_.clear();
        currentDraftText_.clear();
        setState(State::Idle, QStringLiteral("Tap mic to dictate"));
        emit errorOccurred(QStringLiteral("Recording was too short — speak for a moment before stopping."));
        return;
    }

    const double durationSec = static_cast<double>(pcmBuffer_.size()) / static_cast<double>(kBytesPerSecond);
    const QByteArray wavData = buildWavFromPcm16(pcmBuffer_, kSampleRate, kChannels);
    pcmBuffer_.clear();

    cleanupTempWav();
    ++wavSeq_;
    const QString wavPath = QDir::tempPath()
        + QStringLiteral("/duoguac_voice_%1_%2.wav")
              .arg(QCoreApplication::applicationPid())
              .arg(wavSeq_);

    QFile wavFile(wavPath);
    if (!wavFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        setState(State::Idle, QStringLiteral("Tap mic to dictate"));
        emit errorOccurred(QStringLiteral("Unable to write temporary audio buffer."));
        return;
    }
    wavFile.write(wavData);
    wavFile.close();
    activeWavPath_ = wavPath;

    launchTranscription(wavPath, durationSec);
}

void VoiceDictator::launchTranscription(const QString& wavPath, double durationSec)
{
    const QString whisperBin = resolvedWhisperBinary();
    const QString modelPath = resolvedFinalModelPath();
    if (whisperBin.isEmpty() || modelPath.isEmpty()) {
        cleanupTempWav();
        setState(State::Idle, QStringLiteral("Tap mic to dictate"));
        emit errorOccurred(QStringLiteral("Local whisper.cpp engine or model unavailable."));
        return;
    }

    lastAudioDurationSec_ = durationSec;
    lastTranscribeMs_ = 0;
    transcribeElapsed_.restart();

    const int audioCtx = computeAudioContext(durationSec);
    const int timeoutMs = std::clamp(
        static_cast<int>(std::ceil(durationSec * 2500.0)) + 6000,
        10000,
        30000);

    const QString statusMsg = !currentDraftText_.isEmpty()
        ? QStringLiteral("Refining full %1s context...").arg(durationSec, 0, 'f', 1)
        : QStringLiteral("Transcribing %1s clip locally...").arg(durationSec, 0, 'f', 1);
    setState(State::Transcribing, statusMsg);
    transcribeTimeoutTimer_.start(timeoutMs);

    whisperProc_ = new QProcess(this);
    QProcess* proc = whisperProc_;

#ifdef Q_OS_UNIX
    proc->setChildProcessModifier([]() {
        (void)::setpriority(PRIO_PROCESS, 0, kWhisperChildNice);
    });
#endif

    connect(
        proc,
        QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this,
        [this, proc](int exitCode, QProcess::ExitStatus exitStatus) {
            if (proc != whisperProc_) {
                proc->deleteLater();
                return;
            }
            transcribeTimeoutTimer_.stop();
            whisperProc_ = nullptr;
            lastTranscribeMs_ = std::max<qint64>(1, transcribeElapsed_.elapsed());
            const QString rawStdout = QString::fromUtf8(proc->readAllStandardOutput());
            const QString rawStderr = QString::fromUtf8(proc->readAllStandardError()).trimmed();
            proc->deleteLater();
            cleanupTempWav();

            setState(State::Idle, QStringLiteral("Tap mic to dictate"));
            if (exitStatus != QProcess::NormalExit || exitCode != 0) {
                const QString detail = rawStderr.isEmpty()
                    ? QStringLiteral("exit code %1").arg(exitCode)
                    : rawStderr.left(140);
                emit errorOccurred(QStringLiteral("Local STT failed: %1").arg(detail));
                return;
            }

            const QString cleaned = sanitizeTranscript(rawStdout);
            if (cleaned.isEmpty()) {
                emit errorOccurred(QStringLiteral("No speech detected."));
                return;
            }
            currentDraftText_ = cleaned;
            emit transcriptionReady(cleaned);
        });

    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
        if (proc != whisperProc_) {
            return;
        }
        const QString err = proc->errorString();
        transcribeTimeoutTimer_.stop();
        whisperProc_ = nullptr;
        proc->deleteLater();
        cleanupTempWav();
        setState(State::Idle, QStringLiteral("Tap mic to dictate"));
        emit errorOccurred(QStringLiteral("Unable to run whisper-cli: %1").arg(err));
    });

    const QStringList args = {
        QStringLiteral("-m"),
        modelPath,
        QStringLiteral("-f"),
        wavPath,
        QStringLiteral("-l"),
        QStringLiteral("en"),
        QStringLiteral("-t"),
        QString::number(threadCount_),
        QStringLiteral("-bo"),
        QStringLiteral("1"),
        QStringLiteral("-bs"),
        QStringLiteral("1"),
        QStringLiteral("-nf"),
        QStringLiteral("-ac"),
        QString::number(audioCtx),
        QStringLiteral("--no-timestamps"),
        QStringLiteral("--no-prints"),
    };
    proc->start(whisperBin, args, QIODevice::ReadOnly);
}

void VoiceDictator::cancel()
{
    cancelInternal(true);
}

void VoiceDictator::cancelDraft()
{
    if (draftProc_ != nullptr) {
        QProcess* proc = draftProc_;
        draftProc_ = nullptr;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
            proc->waitForFinished(300);
        }
        proc->deleteLater();
    }
    cleanupDraftWav();
}

void VoiceDictator::cancelInternal(bool emitSignals)
{
    maxRecordTimer_.stop();
    recordProgressTimer_.stop();
    draftTimer_.stop();
    transcribeTimeoutTimer_.stop();
    cancelDraft();

    if (recorderProc_ != nullptr) {
        QProcess* proc = recorderProc_;
        recorderProc_ = nullptr;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
            proc->waitForFinished(300);
        }
        proc->deleteLater();
    }

    if (whisperProc_ != nullptr) {
        QProcess* proc = whisperProc_;
        whisperProc_ = nullptr;
        proc->disconnect(this);
        if (proc->state() != QProcess::NotRunning) {
            proc->kill();
            proc->waitForFinished(300);
        }
        proc->deleteLater();
    }

    pcmBuffer_.clear();
    lastDraftPcmBytes_ = 0;
    currentDraftText_.clear();
    cleanupTempWav();
    if (emitSignals) {
        emit inputLevelChanged(0.0f);
        if (state_ != State::Idle) {
            setState(State::Idle, QStringLiteral("Tap mic to dictate"));
        }
    } else {
        state_ = State::Idle;
    }
}

void VoiceDictator::setState(State next, const QString& statusText)
{
    state_ = next;
    emit stateChanged(state_, statusText);
}

void VoiceDictator::cleanupTempWav()
{
    if (!activeWavPath_.isEmpty()) {
        QFile::remove(activeWavPath_);
        activeWavPath_.clear();
    }
}

void VoiceDictator::cleanupDraftWav()
{
    if (!activeDraftWavPath_.isEmpty()) {
        QFile::remove(activeDraftWavPath_);
        activeDraftWavPath_.clear();
    }
}

} // namespace duoguac
