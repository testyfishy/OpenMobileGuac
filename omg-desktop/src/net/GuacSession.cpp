#include "net/GuacSession.h"

#include "core/DiagnosticLog.h"
#include "core/GuacStatus.h"
#include "core/SecureString.h"
#include "core/Utf8.h"
#include "net/GuacApi.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <unordered_map>

namespace omg {

namespace {

int parseIntArg(const std::vector<std::string>& args, size_t idx, int fallback = 0)
{
    if (idx >= args.size() || args[idx].empty()) return fallback;
    char* end = nullptr;
    const long v = std::strtol(args[idx].c_str(), &end, 10);
    return (end && end != args[idx].c_str()) ? static_cast<int>(v) : fallback;
}

int64_t parseInt64Arg(const std::vector<std::string>& args, size_t idx, int64_t fallback = 0)
{
    if (idx >= args.size() || args[idx].empty()) return fallback;
    char* end = nullptr;
    const long long v = std::strtoll(args[idx].c_str(), &end, 10);
    return (end && end != args[idx].c_str()) ? static_cast<int64_t>(v) : fallback;
}

constexpr size_t kMaxClipBytes = 512u * 1024u;
constexpr size_t kClipChunkBytes = 4096u;
constexpr size_t kArgvChunkBytes = 6048u; // Divisible by 3 (8064 base64 chars), matches Guacamole ArrayBufferWriter
constexpr size_t kMaxImageStreamBytes = 32u * 1024u * 1024u;
constexpr size_t kMaxImageStreams = 64u;
constexpr size_t kMaxClipStreams = 16u;
constexpr size_t kMaxLayerRectPaths = 64u;
constexpr size_t kMaxRectsPerPath = 1024u;
constexpr size_t kMaxNestedParsers = 16u;
constexpr int kMaxNestDepth = 4;
constexpr int64_t kClientNopIntervalMs = 5000;
constexpr int64_t kTunnelPingIntervalMs = 2000;
// libguac protocol-types.h: GUAC_COMP_SRC = 0x0C (12, overwrite), GUAC_COMP_OVER = 0x0E (14, alpha blend)
constexpr int kGuacCompSrc = 0x0C;
constexpr int kGuacCompOver = 0x0E;

} // namespace

GuacSession::GuacSession(HttpClient& http, SessionCallbacks callbacks)
    : http_(http)
    , callbacks_(std::move(callbacks))
{
    stats_.codecLabel = "Guacamole";
}

GuacSession::~GuacSession()
{
    disconnect();
}

int64_t GuacSession::nowMs() noexcept
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void GuacSession::notifyStateEvent(const SessionStateEvent& ev)
{
    if (callbacks_.onStateEvent) {
        callbacks_.onStateEvent(ev);
    }
}

void GuacSession::setTunnelState(const std::string& stateLabel)
{
    std::lock_guard<std::mutex> lock(statsMu_);
    stats_.tunnelState = stateLabel;
}

void GuacSession::stopAllParsers() noexcept
{
    parser_.stop();
    for (auto& kv : nestedParsers_) {
        kv.second.stop();
    }
}

bool GuacSession::connect(
    const std::string& baseUrl,
    const std::string& authToken,
    const std::string& connectionId,
    const std::string& dataSource,
    int width,
    int height,
    int dpi,
    bool speedMode,
    std::string targetType)
{
    disconnect();
    speedMode_.store(speedMode);
    nextOutboundStream_.store(0, std::memory_order_relaxed);
    rxInstructions_.store(0);
    txInstructions_.store(0);

    fb_.clear();
    syncGov_.reset();
    imgStreams_.clear();
    clipStreams_.clear();
    layerRects_.clear();
    nestedParsers_.clear();
    nestDepth_ = 0;
    tunnelUuid_.clear();
    lastAckedSyncTs_.reset();
    reachedConnected_.store(false);
    submittedRequired_.store(false);
    terminalErrorEmitted_ = false;
    preConnectNopCount_ = 0;
    fpsWindowStartMs_ = nowMs();
    fpsFrames_ = 0;

    {
        std::lock_guard<std::mutex> lock(requiredMu_);
        pendingRequiredParams_.clear();
    }

    const bool allowWebp = supportsWebpDecode();
    std::string wsUrl = buildGuacWebSocketUrl(
        baseUrl, authToken, connectionId, dataSource, width, height, dpi, speedMode, targetType, allowWebp);
    if (wsUrl.empty()) {
        SessionStateEvent ev;
        ev.state = SessionState::Error;
        ev.message = "Invalid connection URL";
        ev.detail = "Could not build a valid Guacamole WebSocket URL.";
        ev.isRetryable = false;
        notifyStateEvent(ev);
        return false;
    }

    const bool isPlainWs = (toLowerAscii(wsUrl.substr(0, std::min<size_t>(5, wsUrl.size()))) == "ws://");
    unencrypted_.store(isPlainWs);

    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(cancelMu_);
        cancelFlag_ = cancelFlag;
    }

    {
        std::lock_guard<std::mutex> lock(statsMu_);
        stats_ = SessionStats{};
        stats_.codecLabel = speedMode ? "Guac · Speed" : "Guac · Quality";
        stats_.unencrypted = isPlainWs;
        stats_.tunnelState = "connecting";
    }

    diagLog().info(
        "guac",
        "Opening Guacamole tunnel (type=" + (targetType.empty() ? std::string("c") : targetType)
            + ", webp=" + (allowWebp && !speedMode ? "on" : "off")
            + (isPlainWs ? ", unencrypted" : ", tls") + ")");

    running_.store(true);
    {
        SessionStateEvent ev;
        ev.state = SessionState::Connecting;
        ev.message = "Connecting...";
        ev.detail = "Opening Guacamole WebSocket tunnel...";
        notifyStateEvent(ev);
    }

    readerThread_ = std::thread(&GuacSession::readerLoop, this, std::move(wsUrl), std::move(cancelFlag));
    secureWipeString(wsUrl);
    return true;
}

void GuacSession::disconnect()
{
    {
        std::lock_guard<std::mutex> lock(cancelMu_);
        if (cancelFlag_) {
            cancelFlag_->store(true);
        }
    }

    const bool wasRunning = running_.exchange(false);
    if (wasRunning) {
        std::lock_guard<std::mutex> lock(sendMu_);
        sendDisconnectOnExit_ = true;
    }
    sendCv_.notify_all();

    // Give writerThread_ a brief window to flush `10.disconnect;` cleanly without concurrent sendText()
    {
        std::unique_lock<std::mutex> lock(writerDoneMu_);
        writerDoneCv_.wait_for(lock, std::chrono::milliseconds(50), [&] {
            return !writerActive_;
        });
    }

    std::shared_ptr<IWebSocket> wsCopy;
    {
        std::lock_guard<std::mutex> lock(wsMu_);
        wsCopy = ws_;
        ws_.reset();
    }
    if (wsCopy) {
        wsCopy->close();
    }

    // Join readerThread_ FIRST so it cannot spawn writerThread_ after we check writerThread_.joinable()
    if (readerThread_.joinable()) {
        readerThread_.join();
    }
    std::thread writerToJoin;
    {
        std::lock_guard<std::mutex> lock(threadMu_);
        writerToJoin = std::move(writerThread_);
    }
    if (writerToJoin.joinable()) {
        writerToJoin.join();
    }

    {
        std::lock_guard<std::mutex> lock(sendMu_);
        for (std::string& f : highQueue_) secureWipeString(f);
        for (std::string& f : bulkQueue_) secureWipeString(f);
        highQueue_.clear();
        bulkQueue_.clear();
        hasPendingMove_ = false;
        sendDisconnectOnExit_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(requiredMu_);
        pendingRequiredParams_.clear();
    }
    reachedConnected_.store(false);
    submittedRequired_.store(false);
}

void GuacSession::enqueueSend(std::string wire, bool highPriority)
{
    if (!running_.load()) {
        secureWipeString(wire);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(sendMu_);
        if (highPriority) {
            if (highQueue_.size() < 2048) {
                highQueue_.push_back(std::move(wire));
            } else {
                secureWipeString(wire);
            }
        } else {
            if (bulkQueue_.size() < 512) {
                bulkQueue_.push_back(std::move(wire));
            } else {
                secureWipeString(wire);
            }
        }
    }
    sendCv_.notify_one();
}

void GuacSession::enqueueSendBatch(std::vector<std::string> frames, bool highPriority)
{
    if (!running_.load()) {
        for (std::string& f : frames) {
            secureWipeString(f);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(sendMu_);
        auto& q = highPriority ? highQueue_ : bulkQueue_;
        const size_t limit = highPriority ? 2048u : 512u;
        for (std::string& f : frames) {
            if (q.size() < limit) {
                q.push_back(std::move(f));
            } else {
                secureWipeString(f);
            }
        }
    }
    sendCv_.notify_one();
}

void GuacSession::sendPointer(int x, int y, uint32_t buttonMask)
{
    if (!running_.load() || !reachedConnected_.load()) return;
    fb_.setCursorPosition(x, y);

    // Coalesce pure pointer movement (buttonMask == previous) while flushing clicks immediately
    bool immediate = false;
    {
        std::lock_guard<std::mutex> lock(sendMu_);
        if (!hasPendingMove_ || pendingMoveMask_ != buttonMask) {
            immediate = (buttonMask != pendingMoveMask_);
        }
        if (immediate) {
            hasPendingMove_ = false;
            pendingMoveMask_ = buttonMask;
            highQueue_.push_back(serializeGuacInstruction(
                "mouse", {std::to_string(x), std::to_string(y), std::to_string(buttonMask)}));
        } else {
            hasPendingMove_ = true;
            pendingMoveX_ = x;
            pendingMoveY_ = y;
            pendingMoveMask_ = buttonMask;
        }
    }
    sendCv_.notify_one();
}

void GuacSession::sendKey(uint32_t keysym, bool pressed)
{
    if (!running_.load() || !reachedConnected_.load() || keysym == 0) return;
    enqueueSend(
        serializeGuacInstruction("key", {std::to_string(keysym), pressed ? "1" : "0"}),
        true);
}

int GuacSession::allocateOutboundStreamId() noexcept
{
    // Matches guacamole-common-js Client.js (0, 1, 2, ...) while staying strictly below GUAC_USER_MAX_STREAMS = 64.
    const uint32_t id = nextOutboundStream_.fetch_add(1, std::memory_order_relaxed);
    return static_cast<int>(id % 63u);
}

void GuacSession::sendClipboard(const std::string& utf8Text)
{
    if (!running_.load() || !reachedConnected_.load()) return;
    const size_t len = std::min(utf8Text.size(), kMaxClipBytes);
    const int streamId = allocateOutboundStreamId();
    const std::string sid = std::to_string(streamId);

    enqueueSend(serializeGuacInstruction("clipboard", {sid, "text/plain"}), false);
    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = std::min(kClipChunkBytes, len - offset);
        const std::string b64 = base64Encode(
            reinterpret_cast<const uint8_t*>(utf8Text.data() + offset), chunk);
        enqueueSend(serializeGuacInstruction("blob", {sid, b64}), false);
        offset += chunk;
    }
    enqueueSend(serializeGuacInstruction("end", {sid}), false);
}

void GuacSession::sendResize(int width, int height, int /*dpi*/)
{
    if (!running_.load() || !reachedConnected_.load() || width < 320 || height < 240) return;
    // Guacamole client-to-server `size` instruction takes 2 args: width, height
    enqueueSend(
        serializeGuacInstruction("size", {std::to_string(width), std::to_string(height)}),
        true);
}

void GuacSession::submitRequiredParams(const std::vector<std::pair<std::string, std::string>>& values)
{
    if (!running_.load()) return;

    std::vector<std::string> requested;
    {
        std::lock_guard<std::mutex> lock(requiredMu_);
        requested = pendingRequiredParams_;
        pendingRequiredParams_.clear();
    }

    std::unordered_map<std::string, std::string> lookup;
    lookup.reserve(values.size());
    const bool fallbackToValueKeys = requested.empty();
    for (const auto& kv : values) {
        lookup[kv.first] = kv.second;
        if (fallbackToValueKeys && !kv.first.empty()) {
            requested.push_back(kv.first);
        }
    }

    // Mark submitted BEFORE enqueuing so readerLoop() always observes it if guacd closes immediately.
    submittedRequired_.store(true);

    std::vector<std::string> batchFrames;
    size_t submittedCount = 0;

    // Answer EVERY requested parameter (including empty strings such as blank domain)
    for (const std::string& paramName : requested) {
        if (paramName.empty()) continue;
        std::string val;
        if (auto it = lookup.find(paramName); it != lookup.end()) {
            val = it->second;
        }

        const int streamId = allocateOutboundStreamId();
        const std::string sid = std::to_string(streamId);

        batchFrames.push_back(serializeGuacInstruction("argv", {sid, "text/plain", paramName}));

        size_t offset = 0;
        size_t blobCount = 0;
        while (offset < val.size()) {
            const size_t chunk = std::min(kArgvChunkBytes, val.size() - offset);
            std::string b64 = base64Encode(
                reinterpret_cast<const uint8_t*>(val.data() + offset), chunk);
            std::string blobWire = serializeGuacInstruction("blob", {sid, b64});
            secureWipeString(b64);
            batchFrames.push_back(std::move(blobWire));
            offset += chunk;
            ++blobCount;
        }

        batchFrames.push_back(serializeGuacInstruction("end", {sid}));

        const size_t valBytes = val.size();
        secureWipeString(val);
        ++submittedCount;

        diagLog().info(
            "guac",
            "Submitted required param '" + paramName + "' (stream=" + sid
                + ", bytes=" + std::to_string(valBytes)
                + ", blobs=" + std::to_string(blobCount) + ")");
    }

    for (auto& kv : lookup) {
        secureWipeString(kv.second);
    }

    if (!batchFrames.empty()) {
        enqueueSendBatch(std::move(batchFrames), true);
    }

    diagLog().info("guac", "Submitted " + std::to_string(submittedCount) + " required parameter stream(s)");
    setTunnelState("authenticating");
    SessionStateEvent ev;
    ev.state = SessionState::Waiting;
    ev.message = "Authenticating...";
    ev.detail = "Sending credentials to remote host...";
    notifyStateEvent(ev);
}

void GuacSession::cancelRequiredParams()
{
    diagLog().info("guac", "User cancelled required credential prompt");
    disconnect();
}

void GuacSession::setSpeedMode(bool speedMode)
{
    speedMode_.store(speedMode);
    std::lock_guard<std::mutex> lock(statsMu_);
    stats_.codecLabel = speedMode ? "Guac · Speed" : "Guac · Quality";
}

SessionStats GuacSession::stats() const
{
    std::lock_guard<std::mutex> lock(statsMu_);
    SessionStats out = stats_;
    out.rxInstructions = rxInstructions_.load(std::memory_order_relaxed);
    out.txInstructions = txInstructions_.load(std::memory_order_relaxed);
    return out;
}

void GuacSession::writerLoop()
{
    int64_t lastNopSentMs = nowMs();
    int64_t lastTunnelPingMs = nowMs();

    auto sendFrame = [&](std::string& frame) -> bool {
        if (frame.empty()) return true;
        std::shared_ptr<IWebSocket> wsCopy;
        {
            std::lock_guard<std::mutex> lock(wsMu_);
            wsCopy = ws_;
        }
        if (!wsCopy) {
            secureWipeString(frame);
            return false;
        }
        const bool ok = wsCopy->sendText(frame);
        secureWipeString(frame);
        if (ok) {
            txInstructions_.fetch_add(1, std::memory_order_relaxed);
        }
        return ok;
    };

    while (running_.load()) {
        std::deque<std::string> highBatch;
        std::string frame;
        {
            std::unique_lock<std::mutex> lock(sendMu_);
            sendCv_.wait_for(lock, std::chrono::milliseconds(50), [&] {
                return !running_.load() || !highQueue_.empty() || hasPendingMove_ || !bulkQueue_.empty();
            });
            if (!running_.load()) break;

            if (!highQueue_.empty()) {
                highBatch.swap(highQueue_);
            } else if (hasPendingMove_) {
                hasPendingMove_ = false;
                frame = serializeGuacInstruction(
                    "mouse",
                    {std::to_string(pendingMoveX_),
                     std::to_string(pendingMoveY_),
                     std::to_string(pendingMoveMask_)});
            } else if (!bulkQueue_.empty()) {
                frame = std::move(bulkQueue_.front());
                bulkQueue_.pop_front();
            }
        }

        if (!highBatch.empty()) {
            bool sendOk = true;
            for (std::string& f : highBatch) {
                if (!sendOk || !running_.load()) {
                    secureWipeString(f);
                    sendOk = false;
                    continue;
                }
                if (!sendFrame(f)) {
                    sendOk = false;
                }
            }
            if (!sendOk) {
                break;
            }
        } else if (!frame.empty()) {
            if (!sendFrame(frame)) {
                break;
            }
        }

        const int64_t now = nowMs();
        if (now - lastNopSentMs >= kClientNopIntervalMs) {
            lastNopSentMs = now;
            std::string nopWire = serializeGuacInstruction("nop");
            if (!sendFrame(nopWire)) {
                break;
            }
        }
        if (now - lastTunnelPingMs >= kTunnelPingIntervalMs) {
            lastTunnelPingMs = now;
            std::string pingWire = serializeGuacInstruction("", {"ping", std::to_string(now)});
            if (!sendFrame(pingWire)) {
                break;
            }
        }
    }

    // Best-effort wire `disconnect;` on intentional disconnect (serialized solely on writerThread_)
    bool shouldSendDisconnect = false;
    {
        std::lock_guard<std::mutex> lock(sendMu_);
        shouldSendDisconnect = sendDisconnectOnExit_;
        sendDisconnectOnExit_ = false;
    }
    if (shouldSendDisconnect) {
        std::string discWire = serializeGuacInstruction("disconnect");
        sendFrame(discWire);
    }

    {
        std::lock_guard<std::mutex> lock(writerDoneMu_);
        writerActive_ = false;
    }
    writerDoneCv_.notify_all();
}

void GuacSession::readerLoop(std::string wsUrl, std::shared_ptr<std::atomic<bool>> cancelFlag)
{
    std::string openErr;
    std::shared_ptr<IWebSocket> sock = http_.openWebSocket(wsUrl, "guacamole", 10000, openErr, cancelFlag);
    secureWipeString(wsUrl);

    if (!sock || !running_.load()) {
        if (sock) sock->close();
        const bool wasRunning = running_.exchange(false);
        if (wasRunning) {
            setTunnelState("error");
            diagLog().error("guac", "WebSocket open failed: " + (openErr.empty() ? std::string("unknown error") : openErr));
            SessionStateEvent ev;
            ev.state = SessionState::Error;
            ev.message = "Could not connect";
            ev.detail = openErr.empty() ? "Failed to open Guacamole WebSocket tunnel." : openErr;
            ev.isRetryable = true;
            notifyStateEvent(ev);
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(wsMu_);
        ws_ = sock;
    }

    setTunnelState("open");
    diagLog().info("guac", "WebSocket tunnel open; waiting for Guacamole handshake");

    {
        SessionStateEvent ev;
        ev.state = SessionState::Waiting;
        ev.message = "Waiting for remote host...";
        ev.detail = "Tunnel open — waiting for remote display or credentials...";
        notifyStateEvent(ev);
    }

    {
        std::lock_guard<std::mutex> lock(threadMu_);
        if (running_.load()) {
            {
                std::lock_guard<std::mutex> wlock(writerDoneMu_);
                writerActive_ = true;
            }
            writerThread_ = std::thread(&GuacSession::writerLoop, this);
        }
    }

    parser_.reset();
    parser_.onInstruction = [this](GuacInstruction&& instr) {
        handleInstruction(std::move(instr));
    };
    parser_.onError = [this](const std::string& err) {
        stopAllParsers();
        terminalErrorEmitted_ = true;
        running_.store(false);
        setTunnelState("error");
        diagLog().error("guac", "Guacamole protocol parse error: " + err);
        SessionStateEvent ev;
        ev.state = SessionState::Error;
        ev.message = "Protocol error";
        ev.detail = "Guacamole protocol error: " + err;
        ev.isRetryable = true;
        notifyStateEvent(ev);
    };

    std::string chunk;
    WsCloseInfo closeInfo;
    while (running_.load()) {
        closeInfo = WsCloseInfo{};
        if (!sock->receiveText(chunk, &closeInfo)) {
            break;
        }
        if (!chunk.empty()) {
            syncGov_.onInboundActivity(nowMs());
            parser_.receive(chunk);
        }
    }

    const bool wasRunning = running_.exchange(false);
    sendCv_.notify_all();
    sock->close();
    {
        std::lock_guard<std::mutex> lock(wsMu_);
        if (ws_ == sock) ws_.reset();
    }

    if (wasRunning && !terminalErrorEmitted_) {
        const bool connected = reachedConnected_.load();
        const auto reasonCode = parseGuacCloseReasonCode(closeInfo.closeReason);
        if (reasonCode.has_value()) {
            if (*reasonCode == guac_status::kSuccess && connected) {
                setTunnelState("closed");
                diagLog().info("guac", "Guacamole tunnel closed cleanly (status 0)");
                SessionStateEvent ev;
                ev.state = SessionState::Disconnected;
                ev.message = "Disconnected";
                ev.detail = "The remote session ended cleanly.";
                ev.statusCode = 0;
                ev.isRetryable = false;
                notifyStateEvent(ev);
            } else if (*reasonCode == guac_status::kSuccess && !connected) {
                setTunnelState("error");
                SessionStateEvent ev;
                ev.state = SessionState::Error;
                ev.statusCode = guac_status::kSuccess;
                ev.isRetryable = true;
                if (submittedRequired_.load()) {
                    diagLog().error(
                        "guac",
                        "Tunnel closed with status 0 immediately after submitting required credentials "
                        "(ws close " + std::to_string(closeInfo.closeCode) + ")");
                    ev.message = "Authentication failed or host closed";
                    ev.detail = "The Guacamole server closed the session right after receiving your credentials. "
                                "Verify the remote VNC/RDP password or check guacd logs.";
                    ev.isAuthError = true;
                } else {
                    diagLog().error(
                        "guac",
                        "Tunnel closed with status 0 before remote display started "
                        "(ws close " + std::to_string(closeInfo.closeCode) + ")");
                    ev.message = "Connection closed by server";
                    ev.detail = "The Guacamole server closed the tunnel before the remote display started.";
                }
                notifyStateEvent(ev);
            } else {
                const GuacStatusInfo info = describeGuacStatus(*reasonCode, GuacErrorSource::Tunnel, closeInfo.closeReason);
                setTunnelState("error");
                diagLog().error(
                    "guac",
                    "Tunnel closed with Guacamole status " + std::to_string(*reasonCode) + ": " + info.heading);
                SessionStateEvent ev;
                ev.state = SessionState::Error;
                ev.message = info.heading;
                ev.detail = info.detail;
                ev.statusCode = info.code;
                ev.isAuthError = info.isAuthError;
                ev.isTokenExpired = info.isTokenExpired;
                ev.isRetryable = info.isRetryable;
                notifyStateEvent(ev);
            }
        } else if (!closeInfo.errorMessage.empty()) {
            setTunnelState("error");
            diagLog().error("guac", "WebSocket transport error: " + closeInfo.errorMessage);
            SessionStateEvent ev;
            ev.state = SessionState::Error;
            ev.message = connected ? "Connection lost" : "Could not connect";
            ev.detail = closeInfo.errorMessage;
            ev.isRetryable = true;
            notifyStateEvent(ev);
        } else if (!closeInfo.closedCleanly || !connected) {
            setTunnelState("error");
            if (closeInfo.closeCode == 1008) {
                const GuacStatusInfo info = describeGuacStatus(
                    guac_status::kClientUnauthorized, GuacErrorSource::Tunnel, closeInfo.closeReason);
                diagLog().warn("guac", "WebSocket closed with policy violation (1008)");
                SessionStateEvent ev;
                ev.state = SessionState::Error;
                ev.message = info.heading;
                ev.detail = info.detail;
                ev.statusCode = info.code;
                ev.isAuthError = info.isAuthError;
                ev.isTokenExpired = info.isTokenExpired;
                ev.isRetryable = false;
                notifyStateEvent(ev);
            } else {
                std::string detail = connected
                    ? "The connection to the Guacamole server was interrupted."
                    : "The Guacamole server closed the tunnel before the remote display started.";
                if (closeInfo.closeCode != 0) {
                    detail += " (WebSocket close " + std::to_string(closeInfo.closeCode);
                    if (!closeInfo.closeReason.empty()) {
                        detail += ": " + closeInfo.closeReason;
                    }
                    detail += ")";
                }
                diagLog().error("guac", detail);
                SessionStateEvent ev;
                ev.state = SessionState::Error;
                ev.message = connected ? "Connection lost" : "Could not connect";
                ev.detail = std::move(detail);
                ev.statusCode = guac_status::kUpstreamNotFound;
                ev.isRetryable = true;
                notifyStateEvent(ev);
            }
        } else {
            setTunnelState("closed");
            diagLog().info("guac", "Guacamole tunnel closed cleanly");
            SessionStateEvent ev;
            ev.state = SessionState::Disconnected;
            ev.message = "Disconnected";
            ev.detail = "Disconnected from Guacamole server.";
            ev.isRetryable = false;
            notifyStateEvent(ev);
        }
    }
}

void GuacSession::handleInstruction(GuacInstruction&& instr)
{
    rxInstructions_.fetch_add(1, std::memory_order_relaxed);
    const std::string& op = instr.opcode;
    const auto& args = instr.args;

    // Internal Guacamole tunnel instruction (empty opcode `0.,...;`)
    if (op.empty()) {
        if (args.size() == 1 && !args[0].empty()) {
            tunnelUuid_ = args[0];
            diagLog().info("guac", "Assigned Guacamole tunnel UUID");
        } else if (args.size() >= 2 && args[0] == "ping") {
            const int64_t sentMs = parseInt64Arg(args, 1, 0);
            const int64_t now = nowMs();
            if (sentMs > 0 && now >= sentMs) {
                const auto lq = syncGov_.onRttSample(static_cast<double>(now - sentMs));
                std::lock_guard<std::mutex> lock(statsMu_);
                stats_.rttMs = lq.srttMs;
            }
        }
        return;
    }

    if (op == "nop") {
        if (!reachedConnected_.load()) {
            ++preConnectNopCount_;
            if (preConnectNopCount_ == 1 || (preConnectNopCount_ % 10) == 0) {
                diagLog().info(
                    "guac",
                    "Pre-connect inbound nop (#" + std::to_string(preConnectNopCount_) + ")");
            }
        }
        enqueueSend(serializeGuacInstruction("nop"), true);
        return;
    }

    if (op == "required") {
        {
            std::lock_guard<std::mutex> lock(requiredMu_);
            pendingRequiredParams_ = args;
        }
        std::string namesSummary;
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) namesSummary += ", ";
            namesSummary += args[i];
        }
        diagLog().info("guac", "Server requested required parameters: [" + namesSummary + "]");
        setTunnelState("prompting");
        {
            SessionStateEvent ev;
            ev.state = SessionState::Prompting;
            ev.message = "Authentication required";
            ev.detail = "Waiting for remote credentials...";
            notifyStateEvent(ev);
        }
        if (callbacks_.onRequired) {
            callbacks_.onRequired(args);
        }
        return;
    }

    if (op == "sync") {
        const int64_t ts = parseInt64Arg(args, 0, 0);
        const int64_t now = nowMs();

        if (!reachedConnected_.load()) {
            reachedConnected_.store(true);
            setTunnelState("connected");
            diagLog().info("guac", "Remote display ready (first sync received)");
            SessionStateEvent ev;
            ev.state = SessionState::Connected;
            ev.message = "Connected";
            notifyStateEvent(ev);
        }

        ++fpsFrames_;
        const int64_t elapsed = now - fpsWindowStartMs_;
        if (elapsed >= 1000) {
            const double fps = static_cast<double>(fpsFrames_) * 1000.0 / static_cast<double>(elapsed);
            fpsFrames_ = 0;
            fpsWindowStartMs_ = now;
            std::lock_guard<std::mutex> lock(statsMu_);
            stats_.fps = fps;
            stats_.remoteWidth = fb_.width();
            stats_.remoteHeight = fb_.height();
        }

        if (callbacks_.onFrameReady) {
            callbacks_.onFrameReady();
        }

        // Deduplicate sync ACKs (per Guacamole Client.js)
        if (!lastAckedSyncTs_.has_value() || *lastAckedSyncTs_ != ts) {
            if (const auto ackTs = syncGov_.onSyncPresented(ts, now)) {
                lastAckedSyncTs_ = *ackTs;
                enqueueSend(serializeGuacInstruction("sync", {std::to_string(*ackTs)}), true);
            }
        }
        return;
    }

    if (op == "size") {
        const int layer = parseIntArg(args, 0, 0);
        const int w = parseIntArg(args, 1, 0);
        const int h = parseIntArg(args, 2, 0);
        fb_.resizeLayer(layer, w, h);
        if (layer == 0 && w > 0 && h > 0) {
            {
                std::lock_guard<std::mutex> lock(statsMu_);
                stats_.remoteWidth = w;
                stats_.remoteHeight = h;
            }
            if (!reachedConnected_.load()) {
                reachedConnected_.store(true);
                setTunnelState("connected");
                diagLog().info("guac", "Remote display sized (" + std::to_string(w) + "x" + std::to_string(h) + ")");
                SessionStateEvent ev;
                ev.state = SessionState::Connected;
                ev.message = "Connected";
                notifyStateEvent(ev);
            }
        } else if (!reachedConnected_.load()) {
            diagLog().info(
                "guac",
                "Pre-connect inbound size (layer=" + std::to_string(layer)
                    + ", " + std::to_string(w) + "x" + std::to_string(h) + ")");
        }
        return;
    }

    if (op == "nest") {
        if (args.size() >= 2 && nestDepth_ < kMaxNestDepth) {
            const int idx = parseIntArg(args, 0, -1);
            auto it = nestedParsers_.find(idx);
            if (it == nestedParsers_.end()) {
                if (nestedParsers_.size() >= kMaxNestedParsers) {
                    return;
                }
                const auto emplaced = nestedParsers_.emplace(idx, GuacParser{});
                emplaced.first->second.onInstruction = [this](GuacInstruction&& nested) {
                    handleInstruction(std::move(nested));
                };
                it = emplaced.first;
            }
            ++nestDepth_;
            it->second.receive(args[1]);
            --nestDepth_;
        }
        return;
    }

    if (op == "audio" || op == "video") {
        if (!reachedConnected_.load()) {
            diagLog().info(
                "guac",
                "Pre-connect inbound " + op + " (stream=" + (args.empty() ? std::string("?") : args[0]) + ")");
        }
        if (!args.empty()) {
            enqueueSend(serializeGuacInstruction("ack", {args[0], "BAD TYPE", "783"}), true);
        }
        return;
    }

    if (op == "file" || op == "pipe" || op == "argv" || op == "body") {
        if (!reachedConnected_.load()) {
            diagLog().info(
                "guac",
                "Pre-connect inbound " + op + " (stream=" + (args.empty() ? std::string("?") : args[0]) + ")");
        }
        if (!args.empty()) {
            enqueueSend(serializeGuacInstruction("ack", {args[0], "Unsupported", "256"}), true);
        }
        return;
    }

    if (op == "ack") {
        const std::string sid = args.empty() ? "?" : args[0];
        const std::string msg = (args.size() > 1) ? args[1] : "";
        const int code = parseIntArg(args, 2, 0);
        if (code != 0) {
            diagLog().warn(
                "guac",
                "Inbound ack error on stream " + sid + " (code " + std::to_string(code) + "): " + msg);
        } else if (!reachedConnected_.load()) {
            diagLog().info(
                "guac",
                "Pre-connect inbound ack on stream " + sid + " (code 0): " + msg);
        }
        return;
    }

    if (op == "img") {
        // img,stream,mask,layer,mimetype,x,y
        if (imgStreams_.size() >= kMaxImageStreams) return;
        const int stream = parseIntArg(args, 0, -1);
        PendingImageStream s;
        s.channelMask = parseIntArg(args, 1, kGuacCompOver);
        s.layer = parseIntArg(args, 2, 0);
        s.mimetype = (args.size() > 3) ? args[3] : "image/png";
        s.x = parseIntArg(args, 4, 0);
        s.y = parseIntArg(args, 5, 0);
        imgStreams_[stream] = std::move(s);
        return;
    }

    if (op == "png" || op == "jpeg") {
        // legacy png/jpeg,mask,layer,x,y,base64
        const int mask = parseIntArg(args, 0, kGuacCompOver);
        const int layer = parseIntArg(args, 1, 0);
        const int x = parseIntArg(args, 2, 0);
        const int y = parseIntArg(args, 3, 0);
        if (args.size() > 4) {
            const size_t decodedEstimate = (args[4].size() * 3u) / 4u + 3u;
            if (decodedEstimate <= kMaxImageStreamBytes) {
                const auto bytes = base64Decode(args[4]);
                DecodedImage img;
                if (decodeEncodedImage(bytes.data(), bytes.size(), img)) {
                    fb_.drawImageOnLayer(layer, x, y, img, mask != kGuacCompSrc);
                }
            }
        }
        return;
    }

    if (op == "clipboard") {
        if (clipStreams_.size() >= kMaxClipStreams) return;
        const int stream = parseIntArg(args, 0, -1);
        PendingClipStream cs;
        cs.mimetype = (args.size() > 1) ? args[1] : "text/plain";
        clipStreams_[stream] = std::move(cs);
        enqueueSend(serializeGuacInstruction("ack", {std::to_string(stream), "OK", "0"}), true);
        return;
    }

    if (op == "blob") {
        const int stream = parseIntArg(args, 0, -1);
        if (args.size() < 2) return;
        const size_t decodedEstimate = (args[1].size() * 3u) / 4u + 3u;
        if (auto it = imgStreams_.find(stream); it != imgStreams_.end()) {
            if (it->second.encoded.size() <= kMaxImageStreamBytes
                && decodedEstimate <= kMaxImageStreamBytes - it->second.encoded.size()) {
                appendBase64Decoded(args[1], it->second.encoded);
            }
        } else if (auto cit = clipStreams_.find(stream); cit != clipStreams_.end()) {
            if (cit->second.bytes.size() <= kMaxClipBytes
                && decodedEstimate <= kMaxClipBytes - cit->second.bytes.size()) {
                appendBase64Decoded(args[1], cit->second.bytes);
            }
            enqueueSend(serializeGuacInstruction("ack", {std::to_string(stream), "OK", "0"}), true);
        }
        return;
    }

    if (op == "end") {
        const int stream = parseIntArg(args, 0, -1);
        if (auto it = imgStreams_.find(stream); it != imgStreams_.end()) {
            DecodedImage img;
            if (decodeEncodedImage(it->second.encoded.data(), it->second.encoded.size(), img)) {
                fb_.drawImageOnLayer(
                    it->second.layer,
                    it->second.x,
                    it->second.y,
                    img,
                    it->second.channelMask != kGuacCompSrc);
            }
            imgStreams_.erase(it);
        } else if (auto cit = clipStreams_.find(stream); cit != clipStreams_.end()) {
            if (cit->second.mimetype.rfind("text/plain", 0) == 0 && callbacks_.onClipboard) {
                std::string text(
                    reinterpret_cast<const char*>(cit->second.bytes.data()),
                    cit->second.bytes.size());
                callbacks_.onClipboard(text);
            }
            clipStreams_.erase(cit);
        }
        return;
    }

    if (op == "rect") {
        const int layer = parseIntArg(args, 0, 0);
        auto it = layerRects_.find(layer);
        if (it == layerRects_.end()) {
            if (layerRects_.size() >= kMaxLayerRectPaths) return;
            it = layerRects_.emplace(layer, LayerPath{}).first;
        }
        if (it->second.pathClosed) {
            it->second.rects.clear();
            it->second.pathClosed = false;
        }
        if (it->second.rects.size() < kMaxRectsPerPath) {
            it->second.rects.push_back(RectOp{
                parseIntArg(args, 1, 0),
                parseIntArg(args, 2, 0),
                parseIntArg(args, 3, 0),
                parseIntArg(args, 4, 0),
            });
        }
        return;
    }

    if (op == "cfill") {
        // cfill,mask,layer,r,g,b,a
        const int mask = parseIntArg(args, 0, kGuacCompOver);
        const int layer = parseIntArg(args, 1, 0);
        const uint8_t r = static_cast<uint8_t>(std::clamp(parseIntArg(args, 2, 0), 0, 255));
        const uint8_t g = static_cast<uint8_t>(std::clamp(parseIntArg(args, 3, 0), 0, 255));
        const uint8_t b = static_cast<uint8_t>(std::clamp(parseIntArg(args, 4, 0), 0, 255));
        const uint8_t a = static_cast<uint8_t>(std::clamp(parseIntArg(args, 5, 255), 0, 255));
        if (auto it = layerRects_.find(layer); it != layerRects_.end()) {
            for (const RectOp& rect : it->second.rects) {
                fb_.fillRectOnLayer(layer, rect.x, rect.y, rect.w, rect.h, r, g, b, a, mask != kGuacCompSrc);
            }
            it->second.pathClosed = true;
        }
        return;
    }

    if (op == "reset") {
        const int layer = parseIntArg(args, 0, 0);
        layerRects_.erase(layer);
        return;
    }

    if (op == "copy") {
        // copy: srcLayer,sx,sy,w,h,mask,dstLayer,dx,dy
        const int srcLayer = parseIntArg(args, 0, 0);
        const int sx = parseIntArg(args, 1, 0);
        const int sy = parseIntArg(args, 2, 0);
        const int w = parseIntArg(args, 3, 0);
        const int h = parseIntArg(args, 4, 0);
        const int mask = parseIntArg(args, 5, kGuacCompSrc);
        const int dstLayer = parseIntArg(args, 6, 0);
        const int dx = parseIntArg(args, 7, 0);
        const int dy = parseIntArg(args, 8, 0);
        fb_.copyRect(srcLayer, sx, sy, w, h, dstLayer, dx, dy, mask != kGuacCompSrc);
        return;
    }

    if (op == "transfer") {
        // transfer: srcLayer,sx,sy,w,h,function,dstLayer,dx,dy
        const int srcLayer = parseIntArg(args, 0, 0);
        const int sx = parseIntArg(args, 1, 0);
        const int sy = parseIntArg(args, 2, 0);
        const int w = parseIntArg(args, 3, 0);
        const int h = parseIntArg(args, 4, 0);
        const int rop = parseIntArg(args, 5, 0x3);
        const int dstLayer = parseIntArg(args, 6, 0);
        const int dx = parseIntArg(args, 7, 0);
        const int dy = parseIntArg(args, 8, 0);
        fb_.transferRect(srcLayer, sx, sy, w, h, rop, dstLayer, dx, dy);
        return;
    }

    if (op == "cursor") {
        // cursor,hx,hy,srcLayer,sx,sy,w,h
        fb_.setCursorFromLayer(
            parseIntArg(args, 0, 0),
            parseIntArg(args, 1, 0),
            parseIntArg(args, 2, 0),
            parseIntArg(args, 3, 0),
            parseIntArg(args, 4, 0),
            parseIntArg(args, 5, 0),
            parseIntArg(args, 6, 0));
        return;
    }

    if (op == "dispose") {
        const int layer = parseIntArg(args, 0, -1);
        layerRects_.erase(layer);
        fb_.disposeLayer(layer);
        return;
    }

    if (op == "name") {
        if (!args.empty()) {
            if (!reachedConnected_.load()) {
                diagLog().info("guac", "Pre-connect inbound name: " + args[0]);
            }
            if (callbacks_.onDesktopName) {
                callbacks_.onDesktopName(args[0]);
            }
        }
        return;
    }

    if (op == "error") {
        // Stop parsing immediately so any trailing `10.disconnect;` in the same WS frame
        // NEVER overwrites this Error state!
        stopAllParsers();
        terminalErrorEmitted_ = true;
        running_.store(false);
        setTunnelState("error");

        const std::string serverMsg = args.empty() ? "" : args[0];
        const int code = parseIntArg(args, 1, guac_status::kServerError);
        const GuacStatusInfo info = describeGuacStatus(code, GuacErrorSource::Client, serverMsg);
        diagLog().error(
            "guac",
            "Server error (code " + std::to_string(code) + "): " + info.heading
                + (serverMsg.empty() ? "" : (" - " + serverMsg)));

        SessionStateEvent ev;
        ev.state = SessionState::Error;
        ev.message = info.heading;
        ev.detail = info.detail;
        ev.statusCode = info.code;
        ev.isAuthError = info.isAuthError;
        ev.isTokenExpired = info.isTokenExpired;
        ev.isRetryable = info.isRetryable;
        notifyStateEvent(ev);
        return;
    }

    if (op == "disconnect") {
        stopAllParsers();
        running_.store(false);
        if (!terminalErrorEmitted_) {
            terminalErrorEmitted_ = true;
            setTunnelState("closed");
            diagLog().info("guac", "Remote host sent disconnect instruction");
            SessionStateEvent ev;
            ev.state = SessionState::Disconnected;
            ev.message = "Disconnected";
            ev.detail = "Remote host ended the session.";
            ev.isRetryable = false;
            notifyStateEvent(ev);
        }
        return;
    }

    if (!reachedConnected_.load()) {
        diagLog().info(
            "guac",
            "Pre-connect inbound opcode '" + op + "' (" + std::to_string(args.size()) + " arg(s))");
    }
}

} // namespace omg
