#pragma once

#include "core/SyncGovernor.h"
#include "net/GuacParser.h"
#include "net/HttpClient.h"
#include "render/Framebuffer.h"
#include "ui/RemoteSession.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace omg {

class GuacSession final : public IRemoteSession {
public:
    GuacSession(HttpClient& http, SessionCallbacks callbacks);
    ~GuacSession() override;

    bool connect(
        const std::string& baseUrl,
        const std::string& authToken,
        const std::string& connectionId,
        const std::string& dataSource,
        int width,
        int height,
        int dpi,
        bool speedMode);

    void disconnect() override;
    void sendPointer(int x, int y, uint32_t buttonMask) override;
    void sendKey(uint32_t keysym, bool pressed) override;
    void sendClipboard(const std::string& utf8Text) override;
    void sendResize(int width, int height, int dpi) override;
    void setSpeedMode(bool speedMode) override;
    SessionStats stats() const override;
    Framebuffer& framebuffer() override { return fb_; }

private:
    struct PendingImageStream {
        int layer = 0;
        int x = 0;
        int y = 0;
        int channelMask = 14; // GUAC_COMP_OVER (0x0E)
        std::string mimetype;
        std::vector<uint8_t> encoded;
    };

    struct PendingClipStream {
        std::string mimetype;
        std::vector<uint8_t> bytes;
    };

    struct RectOp {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
    };

    void enqueueSend(std::string wire, bool highPriority);
    void readerLoop(std::string wsUrl);
    void writerLoop();
    void handleInstruction(GuacInstruction&& instr);
    void notifyState(SessionState state, const std::string& msg);
    static int64_t nowMs() noexcept;

    HttpClient& http_;
    SessionCallbacks callbacks_;
    Framebuffer fb_;
    GuacParser parser_;
    SyncGovernor syncGov_;

    std::atomic<bool> running_{false};
    std::atomic<bool> speedMode_{true};

    std::mutex wsMu_;
    std::shared_ptr<IWebSocket> ws_;
    std::mutex threadMu_;

    std::mutex sendMu_;
    std::condition_variable sendCv_;
    std::deque<std::string> highQueue_;
    std::deque<std::string> bulkQueue_;
    bool hasPendingMove_ = false;
    int pendingMoveX_ = 0;
    int pendingMoveY_ = 0;
    uint32_t pendingMoveMask_ = 0;

    std::thread readerThread_;
    std::thread writerThread_;

    // Protocol state (accessed only on readerThread_)
    std::unordered_map<int, PendingImageStream> imgStreams_;
    std::unordered_map<int, PendingClipStream> clipStreams_;
    std::unordered_map<int, RectOp> layerRects_;
    int nextOutboundStream_ = 1;
    int64_t lastPingSentMs_ = 0;
    int64_t fpsWindowStartMs_ = 0;
    int fpsFrames_ = 0;

    mutable std::mutex statsMu_;
    SessionStats stats_{};
};

} // namespace omg
