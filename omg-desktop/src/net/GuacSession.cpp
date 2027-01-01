#include "net/GuacSession.h"

#include "core/Utf8.h"
#include "net/GuacApi.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>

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
constexpr size_t kMaxImageStreamBytes = 32u * 1024u * 1024u;
constexpr size_t kMaxImageStreams = 64u;
constexpr size_t kMaxClipStreams = 16u;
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

void GuacSession::notifyState(SessionState state, const std::string& msg)
{
    if (callbacks_.onStateChanged) {
        callbacks_.onStateChanged(state, msg);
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
    bool speedMode)
{
    disconnect();
    speedMode_.store(speedMode);
    fb_.clear();
    syncGov_.reset();
    imgStreams_.clear();
    clipStreams_.clear();
    layerRects_.clear();
    fpsWindowStartMs_ = nowMs();
    fpsFrames_ = 0;

    const std::string wsUrl = buildGuacWebSocketUrl(
        baseUrl, authToken, connectionId, dataSource, width, height, dpi, speedMode);
    if (wsUrl.empty()) {
        notifyState(SessionState::Error, "Invalid Guacamole WebSocket URL");
        return false;
    }

    running_.store(true);
    notifyState(SessionState::Connecting, "Connecting to Guacamole...");
    readerThread_ = std::thread(&GuacSession::readerLoop, this, wsUrl);
    return true;
}

void GuacSession::disconnect()
{
    const bool wasRunning = running_.exchange(false);
    std::shared_ptr<IWebSocket> wsCopy;
    {
        std::lock_guard<std::mutex> lock(wsMu_);
        wsCopy = ws_;
        ws_.reset();
    }
    if (wasRunning && wsCopy) {
        // Send wire disconnect before closing socket (best-effort)
        wsCopy->sendText(serializeGuacInstruction("disconnect"));
    }
    sendCv_.notify_all();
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

    std::lock_guard<std::mutex> lock(sendMu_);
    highQueue_.clear();
    bulkQueue_.clear();
    hasPendingMove_ = false;
}

void GuacSession::enqueueSend(std::string wire, bool highPriority)
{
    if (!running_.load()) return;
    {
        std::lock_guard<std::mutex> lock(sendMu_);
        if (highPriority) {
            if (highQueue_.size() < 2048) {
                highQueue_.push_back(std::move(wire));
            }
        } else {
            if (bulkQueue_.size() < 512) {
                bulkQueue_.push_back(std::move(wire));
            }
        }
    }
    sendCv_.notify_one();
}

void GuacSession::sendPointer(int x, int y, uint32_t buttonMask)
{
    if (!running_.load()) return;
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
    if (!running_.load() || keysym == 0) return;
    enqueueSend(
        serializeGuacInstruction("key", {std::to_string(keysym), pressed ? "1" : "0"}),
        true);
}

void GuacSession::sendClipboard(const std::string& utf8Text)
{
    if (!running_.load()) return;
    const size_t len = std::min(utf8Text.size(), kMaxClipBytes);
    const int streamId = nextOutboundStream_++;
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

void GuacSession::sendResize(int width, int height, int dpi)
{
    if (!running_.load() || width < 320 || height < 240) return;
    enqueueSend(
        serializeGuacInstruction("size", {std::to_string(width), std::to_string(height), std::to_string(dpi)}),
        true);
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
    return stats_;
}

void GuacSession::writerLoop()
{
    while (running_.load()) {
        std::string frame;
        {
            std::unique_lock<std::mutex> lock(sendMu_);
            sendCv_.wait_for(lock, std::chrono::milliseconds(50), [&] {
                return !running_.load() || !highQueue_.empty() || hasPendingMove_ || !bulkQueue_.empty();
            });
            if (!running_.load()) break;

            if (!highQueue_.empty()) {
                frame = std::move(highQueue_.front());
                highQueue_.pop_front();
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

        if (frame.empty()) continue;

        std::shared_ptr<IWebSocket> wsCopy;
        {
            std::lock_guard<std::mutex> lock(wsMu_);
            wsCopy = ws_;
        }
        if (!wsCopy) break;

        if (!wsCopy->sendText(frame)) {
            break;
        }
    }
}

void GuacSession::readerLoop(std::string wsUrl)
{
    std::string openErr;
    std::shared_ptr<IWebSocket> sock = http_.openWebSocket(wsUrl, "guacamole", 10000, openErr);
    if (!sock || !running_.load()) {
        if (sock) sock->close();
        const bool wasRunning = running_.exchange(false);
        if (wasRunning) {
            notifyState(SessionState::Error, openErr.empty() ? "Connection failed" : openErr);
        }
        return;
    }

    {
        std::lock_guard<std::mutex> lock(wsMu_);
        ws_ = sock;
    }

    {
        std::lock_guard<std::mutex> lock(statsMu_);
        stats_.codecLabel = speedMode_.load() ? "Guac · Speed" : "Guac · Quality";
    }

    notifyState(SessionState::Connected, "Connected");
    {
        std::lock_guard<std::mutex> lock(threadMu_);
        if (running_.load()) {
            writerThread_ = std::thread(&GuacSession::writerLoop, this);
        }
    }

    parser_.reset();
    parser_.onInstruction = [this](GuacInstruction&& instr) {
        handleInstruction(std::move(instr));
    };
    parser_.onError = [this](const std::string& err) {
        running_.store(false);
        notifyState(SessionState::Error, "Guacamole protocol error: " + err);
    };

    std::string chunk;
    while (running_.load()) {
        if (!sock->receiveText(chunk)) {
            break;
        }
        if (!chunk.empty()) {
            syncGov_.onInboundActivity(nowMs());
            parser_.receive(chunk);
        }
    }

    const bool expected = !running_.exchange(false);
    sendCv_.notify_all();
    sock->close();
    {
        std::lock_guard<std::mutex> lock(wsMu_);
        if (ws_ == sock) ws_.reset();
    }
    if (!expected) {
        notifyState(SessionState::Disconnected, "Disconnected from Guacamole server");
    }
}

void GuacSession::handleInstruction(GuacInstruction&& instr)
{
    const std::string& op = instr.opcode;
    const auto& args = instr.args;

    if (op == "nop") {
        enqueueSend(serializeGuacInstruction("nop"), true);
        return;
    }

    if (op == "sync") {
        const int64_t ts = parseInt64Arg(args, 0, 0);
        const int64_t now = nowMs();
        if (lastPingSentMs_ > 0 && now >= lastPingSentMs_) {
            const auto lq = syncGov_.onRttSample(static_cast<double>(now - lastPingSentMs_));
            lastPingSentMs_ = 0;
            std::lock_guard<std::mutex> lock(statsMu_);
            stats_.rttMs = lq.srttMs;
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

        if (const auto ackTs = syncGov_.onSyncPresented(ts, now)) {
            if (lastPingSentMs_ == 0) {
                lastPingSentMs_ = now;
            }
            enqueueSend(serializeGuacInstruction("sync", {std::to_string(*ackTs)}), true);
        }
        return;
    }

    if (op == "size") {
        const int layer = parseIntArg(args, 0, 0);
        const int w = parseIntArg(args, 1, 0);
        const int h = parseIntArg(args, 2, 0);
        fb_.resizeLayer(layer, w, h);
        if (layer == 0) {
            std::lock_guard<std::mutex> lock(statsMu_);
            stats_.remoteWidth = w;
            stats_.remoteHeight = h;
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
            const auto bytes = base64Decode(args[4]);
            DecodedImage img;
            if (decodeEncodedImage(bytes.data(), bytes.size(), img)) {
                fb_.drawImageOnLayer(layer, x, y, img, mask != kGuacCompSrc);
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
        if (auto it = imgStreams_.find(stream); it != imgStreams_.end()) {
            if (it->second.encoded.size() < kMaxImageStreamBytes) {
                appendBase64Decoded(args[1], it->second.encoded);
            }
        } else if (auto cit = clipStreams_.find(stream); cit != clipStreams_.end()) {
            if (cit->second.bytes.size() < kMaxClipBytes) {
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
        layerRects_[layer] = RectOp{
            parseIntArg(args, 1, 0),
            parseIntArg(args, 2, 0),
            parseIntArg(args, 3, 0),
            parseIntArg(args, 4, 0),
        };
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
            fb_.fillRectOnLayer(layer, it->second.x, it->second.y, it->second.w, it->second.h,
                                r, g, b, a, mask != kGuacCompSrc);
            layerRects_.erase(it);
        }
        return;
    }

    if (op == "copy" || op == "transfer") {
        // copy:     srcLayer,sx,sy,w,h,mask,dstLayer,dx,dy
        // transfer: srcLayer,sx,sy,w,h,function,dstLayer,dx,dy
        const int srcLayer = parseIntArg(args, 0, 0);
        const int sx = parseIntArg(args, 1, 0);
        const int sy = parseIntArg(args, 2, 0);
        const int w = parseIntArg(args, 3, 0);
        const int h = parseIntArg(args, 4, 0);
        const int mask = parseIntArg(args, 5, kGuacCompSrc);
        const int dstLayer = parseIntArg(args, 6, 0);
        const int dx = parseIntArg(args, 7, 0);
        const int dy = parseIntArg(args, 8, 0);
        const bool blend = (op == "copy") ? (mask != kGuacCompSrc) : false;
        fb_.copyRect(srcLayer, sx, sy, w, h, dstLayer, dx, dy, blend);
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
        fb_.disposeLayer(parseIntArg(args, 0, -1));
        return;
    }

    if (op == "name") {
        if (!args.empty() && callbacks_.onDesktopName) {
            callbacks_.onDesktopName(args[0]);
        }
        return;
    }

    if (op == "error") {
        const std::string msg = args.empty() ? "Remote session error" : args[0];
        running_.store(false);
        notifyState(SessionState::Error, msg);
        return;
    }

    if (op == "disconnect") {
        running_.store(false);
        notifyState(SessionState::Disconnected, "Remote host ended session");
        return;
    }
}

} // namespace omg
