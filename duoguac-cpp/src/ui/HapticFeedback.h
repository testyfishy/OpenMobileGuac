#pragma once

#include <QElapsedTimer>
#include <QString>

namespace duoguac {

enum class HapticStrength {
    Light,
    Medium,
    Heavy,
};

/**
 * Hardware force-feedback (LRA/vibrator) haptic feedback controller.
 * Probes /dev/input/event* for Linux EV_FF haptic devices (e.g. aw86927-haptics)
 * and degrades silently to a no-op when unavailable or running headless/offscreen.
 */
class HapticFeedback {
public:
    static HapticFeedback& instance();

    [[nodiscard]] bool isAvailable() const noexcept { return fd_ >= 0; }
    [[nodiscard]] bool isEnabled() const noexcept { return enabled_; }
    void setEnabled(bool enabled);

    void trigger(HapticStrength strength = HapticStrength::Light);
    [[nodiscard]] QString deviceName() const { return deviceName_; }

private:
    HapticFeedback();
    ~HapticFeedback();
    HapticFeedback(const HapticFeedback&) = delete;
    HapticFeedback& operator=(const HapticFeedback&) = delete;

    void probeDevice();
    int uploadRumbleOrPeriodic(int existingId, HapticStrength strength);

    int fd_ = -1;
    bool enabled_ = true;
    int maxEffects_ = 0;
    int effectIds_[3] = {-1, -1, -1};
    bool hasCachedSlots_ = false;
    int singleSlotId_ = -1;
    HapticStrength lastUploadedStrength_ = HapticStrength::Light;
    bool singleSlotValid_ = false;
    QString deviceName_;
    QElapsedTimer throttleTimer_;
    bool writeErrorLogged_ = false;
};

} // namespace duoguac
