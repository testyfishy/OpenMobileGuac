#pragma once

#include "core/ZlibInflate.h"
#include "render/Framebuffer.h"
#include "ui/RemoteSession.h"

#ifdef _WIN32
#include <winsock2.h>
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
#endif

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace omg {

// Pure C++20 RFB 3.8 (RFC 6143) state machine (testable in isolation without sockets).
// Supports None (1) + VNCAuth DES (2), Raw (0), CopyRect (1), Tight (7: Fill/JPEG/Copy/Palette/Gradient + 4 zlib streams),
// ZRLE (16: 64x64 tiles), RichCursor (-239), DesktopSize (-223), ExtendedDesktopSize (-308),
// ContinuousUpdates (-313), Fence (-312), DesktopName (-307), ExtendedClipboard (-320), ServerCutText (3).
class RfbDecoder {
public:
    struct Callbacks {
        std::function<void(const uint8_t* data, size_t len)> sendBytes;
        std::function<void(int width, int height, const std::string& name)> onReady;
        std::function<void()> onFrameEnd;
        std::function<void(const std::string& text)> onClipboard;
        std::function<void(const std::string& name)> onDesktopName;
        std::function<void(uint32_t flags, const std::vector<uint8_t>& payload)> onFenceReply;
        std::function<void(const std::string& msg)> onError;
    };

    RfbDecoder(Framebuffer& fb, Callbacks cb, std::string password, bool speedMode);
    ~RfbDecoder();

    void feed(const uint8_t* data, size_t len);

    void sendEncodings(bool speedMode, bool losslessOnly = false);
    void requestFramebufferUpdate(bool incremental, int x = 0, int y = 0, int w = 0, int h = 0);
    void sendPointerEvent(int x, int y, uint32_t buttonMask);
    void sendKeyEvent(uint32_t keysym, bool pressed);
    void sendClipboard(const std::string& utf8Text);
    void sendFence(uint32_t flags, const uint8_t* payload = nullptr, size_t len = 0);

    bool isReady() const noexcept { return state_ == State::Normal; }
    bool continuousUpdatesActive() const noexcept { return continuousUpdatesActive_; }
    bool supportsFence() const noexcept { return supportsFence_; }
    int fbWidth() const noexcept { return fbW_; }
    int fbHeight() const noexcept { return fbH_; }

private:
    enum class State {
        ProtocolVersion,
        SecurityTypes37,
        SecurityType33,
        SecurityFailureLen,
        SecurityFailureMsg,
        VncAuthChallenge,
        SecurityResult,
        ServerInit,
        Normal,
        Error,
    };

    bool step();
    bool handleNormalMessage();
    bool parseFramebufferUpdate();
    bool decodeRawRect(int x, int y, int w, int h);
    bool decodeCopyRect(int x, int y, int w, int h);
    bool decodeTightRect(int x, int y, int w, int h);
    bool decodeZrleRect(int x, int y, int w, int h);
    bool decodeRichCursor(int hx, int hy, int w, int h);
    bool parseCompactLength(size_t& cursor, uint32_t& outLen) const noexcept;
    void emitError(const std::string& msg);
    void sendEnableContinuousUpdates();

    size_t avail() const noexcept { return rxBuf_.size() - rxPos_; }
    const uint8_t* ptr() const noexcept { return rxBuf_.data() + rxPos_; }
    void consume(size_t n);

    Framebuffer& fb_;
    Callbacks cb_;
    std::string password_;
    bool speedMode_ = true;

    State state_ = State::ProtocolVersion;
    int serverMinor_ = 8;
    std::vector<uint8_t> rxBuf_;
    size_t rxPos_ = 0;

    int fbW_ = 0;
    int fbH_ = 0;
    uint32_t pendingFailureLen_ = 0;

    // FramebufferUpdate multi-rect incremental state
    bool inUpdate_ = false;
    uint16_t rectsRemaining_ = 0;
    bool continuousUpdatesActive_ = false;
    bool supportsFence_ = false;
    bool supportsExtClipboard_ = false;

    std::array<ZlibInflater, 4> tightStreams_;
    ZlibInflater zrleStream_;
    std::vector<uint8_t> scratchRgba_;
    std::vector<uint8_t> scratchInflate_;
};

// Live Direct VNC (RFB 3.8) TCP session over WinSock2 with TCP_NODELAY & Speed/Quality switching.
class DirectVncSession final : public IRemoteSession {
public:
    explicit DirectVncSession(SessionCallbacks callbacks);
    ~DirectVncSession() override;

    bool connect(const std::string& hostPort, const std::string& password, bool speedMode);

    void disconnect() override;
    void sendPointer(int x, int y, uint32_t buttonMask) override;
    void sendKey(uint32_t keysym, bool pressed) override;
    void sendClipboard(const std::string& utf8Text) override;
    void sendResize(int width, int height, int dpi) override;
    void setSpeedMode(bool speedMode) override;
    SessionStats stats() const override;
    Framebuffer& framebuffer() override { return fb_; }
    bool isUnencrypted() const noexcept override { return true; }

private:
    static bool parseHostPort(std::string_view input, std::string& outHost, uint16_t& outPort);
    void ioLoop(std::string host, uint16_t port, std::string password);
    void sendRaw(const uint8_t* data, size_t len);
    void notifyStateEvent(const SessionStateEvent& ev);
    void setTunnelState(const std::string& stateLabel);
    static int64_t nowMs() noexcept;

    SessionCallbacks callbacks_;
    Framebuffer fb_;
    std::atomic<bool> running_{false};
    std::atomic<bool> speedMode_{true};

    mutable std::mutex sockMu_;
    NativeSocket sock_ = kInvalidSocket;
    std::unique_ptr<RfbDecoder> decoder_;
    std::thread ioThread_;

    int64_t lastFenceSentMs_ = 0;
    int64_t lastFrameActivityMs_ = 0;
    int64_t fpsWindowStartMs_ = 0;
    int fpsFrames_ = 0;
    bool losslessSettled_ = false;

    mutable std::mutex statsMu_;
    SessionStats stats_{};
};

} // namespace omg
