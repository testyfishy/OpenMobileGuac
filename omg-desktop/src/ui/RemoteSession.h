#pragma once

#include "render/Framebuffer.h"

#include <cstdint>
#include <functional>
#include <string>

namespace omg {

enum class SessionState {
    Disconnected,
    Connecting,
    Connected,
    Error,
};

struct SessionStats {
    double rttMs = 0.0;
    double fps = 0.0;
    int remoteWidth = 0;
    int remoteHeight = 0;
    std::string codecLabel; // e.g. "Guac" or "VNC Tight/CU"
};

struct SessionCallbacks {
    std::function<void(SessionState state, const std::string& message)> onStateChanged;
    std::function<void()> onFrameReady;
    std::function<void(const std::string& utf8Text)> onClipboard;
    std::function<void(const std::string& title)> onDesktopName;
};

class IRemoteSession {
public:
    virtual ~IRemoteSession() = default;

    virtual void disconnect() = 0;
    virtual void sendPointer(int x, int y, uint32_t buttonMask) = 0;
    virtual void sendKey(uint32_t keysym, bool pressed) = 0;
    virtual void sendClipboard(const std::string& utf8Text) = 0;
    virtual void sendResize(int width, int height, int dpi) = 0;
    virtual void setSpeedMode(bool speedMode) = 0;
    virtual SessionStats stats() const = 0;
    virtual Framebuffer& framebuffer() = 0;
};

} // namespace omg
