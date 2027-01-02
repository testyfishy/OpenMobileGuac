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
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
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
        bool speedMode,
        std::string targetType = "c");

    void disconnect() override;
    void sendPointer(int x, int y, uint32_t buttonMask) override;
    void sendKey(uint32_t keysym, bool pressed) override;
    void sendClipboard(const std::string& utf8Text) override;
    void sendResize(int width, int height, int dpi) override;
    void setSpeedMode(bool speedMode) override;
    SessionStats stats() const override;
    Framebuffer& framebuffer() override { return fb_; }

    void submitRequiredParams(const std::vector<std::pair<std::string, std::string>>& values) override;
    void cancelRequiredParams() override;
    bool isUnencrypted() const noexcept override { return unencrypted_.load(); }

    // Allocates outbound Guacamole stream indices starting at 0 (strictly below GUAC_USER_MAX_STREAMS = 64).
    int allocateOutboundStreamId() noexcept;
    bool isConnected() const noexcept { return reachedConnected_.load(); }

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

    struct LayerPath {
        std::vector<RectOp> rects;
        bool pathClosed = false;
    };

    void enqueueSend(std::string wire, bool highPriority);
    void enqueueSendBatch(std::vector<std::string> frames, bool highPriority);
    void readerLoop(std::string wsUrl, std::shared_ptr<std::atomic<bool>> cancelFlag);
    void writerLoop();
    void handleInstruction(GuacInstruction&& instr);
    void stopAllParsers() noexcept;
    void notifyStateEvent(const SessionStateEvent& ev);
    void setTunnelState(const std::string& stateLabel);
    static int64_t nowMs() noexcept;

    HttpClient& http_;
    SessionCallbacks callbacks_;
    Framebuffer fb_;
    GuacParser parser_;
    SyncGovernor syncGov_;

    std::atomic<bool> running_{false};
    std::atomic<bool> reachedConnected_{false};
    std::atomic<bool> submittedRequired_{false};
    std::atomic<bool> speedMode_{true};
    std::atomic<bool> unencrypted_{false};
    std::atomic<uint32_t> nextOutboundStream_{0};
    std::atomic<uint64_t> rxInstructions_{0};
    std::atomic<uint64_t> txInstructions_{0};

    std::mutex cancelMu_;
    std::shared_ptr<std::atomic<bool>> cancelFlag_;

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
    bool sendDisconnectOnExit_ = false;

    std::mutex writerDoneMu_;
    std::condition_variable writerDoneCv_;
    bool writerActive_ = false;

    std::mutex requiredMu_;
    std::vector<std::string> pendingRequiredParams_;

    std::thread readerThread_;
    std::thread writerThread_;

    // Protocol state (accessed only on readerThread_)
    std::unordered_map<int, PendingImageStream> imgStreams_;
    std::unordered_map<int, PendingClipStream> clipStreams_;
    std::unordered_map<int, LayerPath> layerRects_;
    std::unordered_map<int, GuacParser> nestedParsers_;
    int nestDepth_ = 0;
    std::string tunnelUuid_;
    std::optional<int64_t> lastAckedSyncTs_;
    bool terminalErrorEmitted_ = false;
    int preConnectNopCount_ = 0;
    int64_t fpsWindowStartMs_ = 0;
    int fpsFrames_ = 0;

    mutable std::mutex statsMu_;
    SessionStats stats_{};
};

} // namespace omg
