#pragma once

#include "render/Framebuffer.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace omg {

enum class SessionState {
    Disconnected,
    Connecting,
    Waiting,
    Prompting,
    Connected,
    Error,
};

struct SessionStateEvent {
    SessionState state = SessionState::Disconnected;
    std::string message;
    std::string detail;
    int statusCode = 0;
    bool isAuthError = false;
    bool isTokenExpired = false;
    bool isRetryable = true;
};

struct SessionStats {
    double rttMs = 0.0;
    double fps = 0.0;
    int remoteWidth = 0;
    int remoteHeight = 0;
    std::string codecLabel; // e.g. "Guac · Speed" or "VNC · Speed"
    uint64_t rxInstructions = 0;
    uint64_t txInstructions = 0;
    bool unencrypted = false;
    std::string tunnelState;
};

struct SessionCallbacks {
    std::function<void(const SessionStateEvent& ev)> onStateEvent;
    std::function<void(const std::vector<std::string>& paramNames)> onRequired;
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

    virtual void submitRequiredParams(const std::vector<std::pair<std::string, std::string>>& /*values*/) {}
    virtual void cancelRequiredParams() { disconnect(); }
    virtual bool isUnencrypted() const noexcept { return false; }
};

} // namespace omg
