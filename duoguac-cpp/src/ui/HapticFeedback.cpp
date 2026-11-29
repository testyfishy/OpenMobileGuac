#include "ui/HapticFeedback.h"

#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QSettings>

#ifdef Q_OS_LINUX
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace duoguac {

namespace {

constexpr qint64 kMinHapticIntervalMs = 18;
constexpr auto kSettingsKey = "ui/hapticsEnabled";

#ifdef Q_OS_LINUX
void strengthParams(
    HapticStrength strength,
    uint16_t& outDurationMs,
    uint16_t& outStrong,
    uint16_t& outWeak) noexcept
{
    switch (strength) {
    case HapticStrength::Light:
        outDurationMs = 18;
        outStrong = 0x6000;
        outWeak = 0x7000;
        break;
    case HapticStrength::Medium:
        outDurationMs = 26;
        outStrong = 0x9000;
        outWeak = 0xA000;
        break;
    case HapticStrength::Heavy:
        outDurationMs = 36;
        outStrong = 0xC000;
        outWeak = 0xD000;
        break;
    }
}
#endif

} // namespace

HapticFeedback& HapticFeedback::instance()
{
    static HapticFeedback singleton;
    return singleton;
}

HapticFeedback::HapticFeedback()
{
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    enabled_ = settings.value(QLatin1String(kSettingsKey), true).toBool();
    probeDevice();
}

HapticFeedback::~HapticFeedback()
{
#ifdef Q_OS_LINUX
    if (fd_ >= 0) {
        for (int id : effectIds_) {
            if (id >= 0) {
                ::ioctl(fd_, EVIOCRMFF, id);
            }
        }
        if (singleSlotValid_ && singleSlotId_ >= 0) {
            ::ioctl(fd_, EVIOCRMFF, singleSlotId_);
        }
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

void HapticFeedback::setEnabled(bool enabled)
{
    enabled_ = enabled;
    QSettings settings(QStringLiteral("DuoGuac"), QStringLiteral("DuoGuac"));
    settings.setValue(QLatin1String(kSettingsKey), enabled_);
}

int HapticFeedback::uploadRumbleOrPeriodic(int existingId, HapticStrength strength)
{
#ifdef Q_OS_LINUX
    if (fd_ < 0) {
        return -1;
    }

    uint16_t durMs = 12;
    uint16_t strong = 0x3000;
    uint16_t weak = 0x4500;
    strengthParams(strength, durMs, strong, weak);

    struct ff_effect effect;
    std::memset(&effect, 0, sizeof(effect));
    effect.type = FF_RUMBLE;
    effect.id = static_cast<int16_t>(existingId);
    effect.replay.length = durMs;
    effect.replay.delay = 0;
    effect.u.rumble.strong_magnitude = strong;
    effect.u.rumble.weak_magnitude = weak;

    if (::ioctl(fd_, EVIOCSFF, &effect) == 0) {
        return effect.id;
    }

    const int rumbleErr = errno;
    std::memset(&effect, 0, sizeof(effect));
    effect.type = FF_PERIODIC;
    effect.id = static_cast<int16_t>(existingId);
    effect.replay.length = durMs;
    effect.replay.delay = 0;
    effect.u.periodic.waveform = FF_SINE;
    effect.u.periodic.period = 10;
    effect.u.periodic.magnitude = static_cast<int16_t>(strong);

    if (::ioctl(fd_, EVIOCSFF, &effect) == 0) {
        return effect.id;
    }

    qWarning("Haptics EVIOCSFF failed on %s (rumble=%s, periodic=%s)",
        qPrintable(deviceName_),
        std::strerror(rumbleErr),
        std::strerror(errno));
#else
    Q_UNUSED(existingId);
    Q_UNUSED(strength);
#endif
    return -1;
}

void HapticFeedback::probeDevice()
{
    const QString platform = QGuiApplication::platformName().toLower();
    if (platform.contains(QLatin1String("offscreen")) || platform.contains(QLatin1String("minimal"))) {
        return;
    }

#ifdef Q_OS_LINUX
    const QDir sysInputDir(QStringLiteral("/sys/class/input"));
    const QStringList entries = sysInputDir.entryList({QStringLiteral("event*")}, QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString& evEntry : entries) {
        QFile nameFile(sysInputDir.filePath(evEntry + QStringLiteral("/device/name")));
        if (!nameFile.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QString name = QString::fromUtf8(nameFile.readAll()).trimmed();
        if (!name.contains(QLatin1String("haptic"), Qt::CaseInsensitive)
            && !name.contains(QLatin1String("vibrat"), Qt::CaseInsensitive)) {
            continue;
        }

        const QString devPath = QStringLiteral("/dev/input/%1").arg(evEntry);
        const QByteArray devBytes = QFile::encodeName(devPath);
        const int fd = ::open(devBytes.constData(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            qWarning("Found haptic device %s (%s) but failed to open: %s",
                qPrintable(devPath),
                qPrintable(name),
                std::strerror(errno));
            continue;
        }

        int maxEff = 0;
        if (::ioctl(fd, EVIOCGEFFECTS, &maxEff) < 0 || maxEff <= 0) {
            qWarning("Haptic device %s reports no FF effects support (%d)", qPrintable(devPath), maxEff);
            ::close(fd);
            continue;
        }

        fd_ = fd;
        maxEffects_ = maxEff;
        deviceName_ = name;

        struct input_event gainEv;
        std::memset(&gainEv, 0, sizeof(gainEv));
        gainEv.type = EV_FF;
        gainEv.code = FF_GAIN;
        gainEv.value = 0xFFFF;
        const ssize_t gainWritten = ::write(fd_, &gainEv, sizeof(gainEv));
        if (gainWritten < 0) {
            qWarning("Haptics FF_GAIN write failed on %s: %s", qPrintable(devPath), std::strerror(errno));
        }

        if (maxEffects_ >= 3) {
            effectIds_[0] = uploadRumbleOrPeriodic(-1, HapticStrength::Light);
            effectIds_[1] = uploadRumbleOrPeriodic(-1, HapticStrength::Medium);
            effectIds_[2] = uploadRumbleOrPeriodic(-1, HapticStrength::Heavy);
            hasCachedSlots_ = (effectIds_[0] >= 0 && effectIds_[1] >= 0 && effectIds_[2] >= 0);
        }
        if (!hasCachedSlots_) {
            singleSlotId_ = uploadRumbleOrPeriodic(-1, HapticStrength::Light);
            singleSlotValid_ = (singleSlotId_ >= 0);
            lastUploadedStrength_ = HapticStrength::Light;
        }

        qInfo("Hardware haptics enabled: %s (%s, maxEffects=%d, cached=%d)",
            qPrintable(devPath),
            qPrintable(deviceName_),
            maxEffects_,
            hasCachedSlots_ ? 1 : 0);
        return;
    }
#endif
}

void HapticFeedback::trigger(HapticStrength strength)
{
    if (!enabled_ || fd_ < 0) {
        return;
    }
    if (throttleTimer_.isValid() && throttleTimer_.elapsed() < kMinHapticIntervalMs) {
        return;
    }
    throttleTimer_.restart();

#ifdef Q_OS_LINUX
    int effectId = -1;
    if (hasCachedSlots_) {
        switch (strength) {
        case HapticStrength::Light:
            effectId = effectIds_[0];
            break;
        case HapticStrength::Medium:
            effectId = effectIds_[1];
            break;
        case HapticStrength::Heavy:
            effectId = effectIds_[2];
            break;
        }
    } else {
        if (!singleSlotValid_ || lastUploadedStrength_ != strength) {
            singleSlotId_ = uploadRumbleOrPeriodic(singleSlotValid_ ? singleSlotId_ : -1, strength);
            singleSlotValid_ = (singleSlotId_ >= 0);
            lastUploadedStrength_ = strength;
        }
        effectId = singleSlotId_;
    }

    if (effectId < 0) {
        return;
    }

    struct input_event playEv;
    std::memset(&playEv, 0, sizeof(playEv));
    playEv.type = EV_FF;
    playEv.code = static_cast<uint16_t>(effectId);
    playEv.value = 1;
    const ssize_t n = ::write(fd_, &playEv, sizeof(playEv));
    if (n < 0 && !writeErrorLogged_) {
        writeErrorLogged_ = true;
        qWarning("Haptics playback write failed on %s: %s", qPrintable(deviceName_), std::strerror(errno));
    }
#else
    Q_UNUSED(strength);
#endif
}

} // namespace duoguac
