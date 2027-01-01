#include "net/RfbClient.h"

#include "core/Crypto.h"
#include "core/DiagnosticLog.h"
#include "core/SecureString.h"
#include "core/Utf8.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace omg {

namespace {

constexpr int32_t kEncRaw = 0;
constexpr int32_t kEncCopyRect = 1;
constexpr int32_t kEncTight = 7;
constexpr int32_t kEncZrle = 16;
constexpr int32_t kEncJpegQualityBase = -32;
constexpr int32_t kEncCompressLevelBase = -256;
constexpr int32_t kEncDesktopSize = -223;
constexpr int32_t kEncLastRect = -224;
constexpr int32_t kEncRichCursor = -239;
constexpr int32_t kEncDesktopName = -307;
constexpr int32_t kEncExtendedDesktopSize = -308;
constexpr int32_t kEncFence = -312;
constexpr int32_t kEncContinuousUpdates = -313;
constexpr int32_t kEncExtendedClipboard = -320;

constexpr uint32_t kFenceFlagRequest = 0x80000000u;
constexpr uint32_t kExtClipFormatText = 1u << 0;
constexpr uint32_t kExtClipActionCaps = 1u << 24;
constexpr uint32_t kExtClipActionRequest = 1u << 25;
constexpr uint32_t kExtClipActionNotify = 1u << 27;
constexpr uint32_t kExtClipActionProvide = 1u << 28;

uint16_t readBe16(const uint8_t* p) noexcept
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) noexcept
{
    return (static_cast<uint32_t>(p[0]) << 24)
        | (static_cast<uint32_t>(p[1]) << 16)
        | (static_cast<uint32_t>(p[2]) << 8)
        | static_cast<uint32_t>(p[3]);
}

int32_t readBeS32(const uint8_t* p) noexcept
{
    return static_cast<int32_t>(readBe32(p));
}

void writeBe16(uint8_t* p, uint16_t v) noexcept
{
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(v & 0xFFu);
}

void writeBe32(uint8_t* p, uint32_t v) noexcept
{
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

} // namespace

// ============================= RfbDecoder =============================

RfbDecoder::RfbDecoder(Framebuffer& fb, Callbacks cb, std::string password, bool speedMode)
    : fb_(fb)
    , cb_(std::move(cb))
    , password_(std::move(password))
    , speedMode_(speedMode)
{
    rxBuf_.reserve(256 * 1024);
}

RfbDecoder::~RfbDecoder()
{
    secureWipeString(password_);
}

void RfbDecoder::consume(size_t n)
{
    rxPos_ += n;
    if (rxPos_ == rxBuf_.size()) {
        rxBuf_.clear();
        rxPos_ = 0;
    } else if (rxPos_ > 65536 && rxPos_ * 2 >= rxBuf_.size()) {
        const size_t rem = rxBuf_.size() - rxPos_;
        std::memmove(rxBuf_.data(), rxBuf_.data() + rxPos_, rem);
        rxBuf_.resize(rem);
        rxPos_ = 0;
    }
}

void RfbDecoder::emitError(const std::string& msg)
{
    state_ = State::Error;
    if (cb_.onError) cb_.onError(msg);
}

void RfbDecoder::feed(const uint8_t* data, size_t len)
{
    if (!data || len == 0 || state_ == State::Error) return;
    if (avail() + len > 64u * 1024u * 1024u) {
        emitError("RFB receive buffer exceeded 64 MiB safety limit");
        return;
    }
    const size_t oldSz = rxBuf_.size();
    rxBuf_.resize(oldSz + len);
    std::memcpy(rxBuf_.data() + oldSz, data, len);

    while (state_ != State::Error && step()) {
    }
}

bool RfbDecoder::step()
{
    switch (state_) {
    case State::ProtocolVersion: {
        if (avail() < 12) return false;
        const std::string ver(reinterpret_cast<const char*>(ptr()), 12);
        consume(12);
        if (ver.rfind("RFB ", 0) != 0) {
            emitError("Remote host is not a VNC (RFB) server");
            return false;
        }
        const int major = std::atoi(ver.substr(4, 3).c_str());
        const int minor = std::atoi(ver.substr(8, 3).c_str());
        // RFC 6143 §7.1.1: treat RFB 4.x+ servers as 3.8
        serverMinor_ = (major > 3 || (major == 3 && minor >= 8)) ? 8
            : ((major == 3 && minor >= 7) ? 7 : 3);
        const char* reply = (serverMinor_ == 8) ? "RFB 003.008\n"
            : (serverMinor_ == 7 ? "RFB 003.007\n" : "RFB 003.003\n");
        if (cb_.sendBytes) cb_.sendBytes(reinterpret_cast<const uint8_t*>(reply), 12);
        state_ = (serverMinor_ >= 7) ? State::SecurityTypes37 : State::SecurityType33;
        return true;
    }

    case State::SecurityTypes37: {
        if (avail() < 1) return false;
        const uint8_t count = ptr()[0];
        if (count == 0) {
            consume(1);
            state_ = State::SecurityFailureLen;
            return true;
        }
        if (avail() < 1u + count) return false;
        bool hasNone = false;
        bool hasVncAuth = false;
        for (uint8_t i = 0; i < count; ++i) {
            const uint8_t t = ptr()[1 + i];
            if (t == 1) hasNone = true;
            if (t == 2) hasVncAuth = true;
        }
        consume(1u + count);

        uint8_t chosen = 0;
        if (!password_.empty()) {
            if (hasVncAuth) {
                chosen = 2;
            } else if (hasNone) {
                secureWipeString(password_);
                diagLog().error("vnc", "Refused silent RFB downgrade to None (1) because a VNC password is configured");
                emitError("VNC server offered unauthenticated access (None), refusing silent downgrade because a password is configured");
                return false;
            } else {
                secureWipeString(password_);
                emitError("Server requires an unsupported VNC security type (only None and VNCAuth are supported)");
                return false;
            }
        } else {
            if (hasNone) chosen = 1;
            else if (hasVncAuth) chosen = 2;
            else {
                emitError("Server requires an unsupported VNC security type (only None and VNCAuth are supported)");
                return false;
            }
        }

        if (cb_.sendBytes) cb_.sendBytes(&chosen, 1);
        if (chosen == 2) {
            state_ = State::VncAuthChallenge;
        } else {
            state_ = (serverMinor_ >= 8) ? State::SecurityResult : State::ServerInit;
            if (state_ == State::ServerInit && cb_.sendBytes) {
                const uint8_t shared = 1;
                cb_.sendBytes(&shared, 1);
            }
        }
        return true;
    }

    case State::SecurityType33: {
        if (avail() < 4) return false;
        const uint32_t sec = readBe32(ptr());
        consume(4);
        if (sec == 0) {
            state_ = State::SecurityFailureLen;
            return true;
        }
        if (sec == 1) {
            if (!password_.empty()) {
                secureWipeString(password_);
                diagLog().error("vnc", "Refused silent RFB 3.3 downgrade to None (1) because a VNC password is configured");
                emitError("VNC server offered unauthenticated access (None), refusing silent downgrade because a password is configured");
                return false;
            }
            const uint8_t shared = 1;
            if (cb_.sendBytes) cb_.sendBytes(&shared, 1);
            state_ = State::ServerInit;
            return true;
        }
        if (sec == 2) {
            state_ = State::VncAuthChallenge;
            return true;
        }
        secureWipeString(password_);
        emitError("Unsupported RFB 3.3 security type");
        return false;
    }

    case State::VncAuthChallenge: {
        if (avail() < 16) return false;
        std::array<uint8_t, 16> challenge{};
        std::memcpy(challenge.data(), ptr(), 16);
        consume(16);
        const auto response = vncDesEncryptChallenge(challenge, password_);
        secureWipeString(password_);
        if (cb_.sendBytes) cb_.sendBytes(response.data(), response.size());
        state_ = State::SecurityResult;
        return true;
    }

    case State::SecurityResult: {
        if (avail() < 4) return false;
        const uint32_t res = readBe32(ptr());
        consume(4);
        if (res != 0) {
            if (serverMinor_ >= 8 && avail() >= 4) {
                state_ = State::SecurityFailureLen;
                return true;
            }
            emitError("VNC authentication failed (incorrect password)");
            return false;
        }
        const uint8_t shared = 1;
        if (cb_.sendBytes) cb_.sendBytes(&shared, 1);
        state_ = State::ServerInit;
        return true;
    }

    case State::SecurityFailureLen: {
        if (avail() < 4) return false;
        pendingFailureLen_ = std::min<uint32_t>(readBe32(ptr()), 4096u);
        consume(4);
        state_ = State::SecurityFailureMsg;
        return true;
    }

    case State::SecurityFailureMsg: {
        if (avail() < pendingFailureLen_) return false;
        const std::string reason(reinterpret_cast<const char*>(ptr()), pendingFailureLen_);
        consume(pendingFailureLen_);
        emitError(reason.empty() ? "VNC security handshake failed" : ("VNC auth failed: " + reason));
        return false;
    }

    case State::ServerInit: {
        if (avail() < 24) return false;
        const uint16_t w = readBe16(ptr());
        const uint16_t h = readBe16(ptr() + 2);
        const uint32_t nameLen = readBe32(ptr() + 20);
        if (nameLen > 65536u) {
            emitError("Invalid VNC desktop name length");
            return false;
        }
        if (avail() < 24u + nameLen) return false;
        const std::string name(reinterpret_cast<const char*>(ptr() + 24), nameLen);
        consume(24u + nameLen);

        fbW_ = static_cast<int>(w);
        fbH_ = static_cast<int>(h);
        fb_.resizeLayer(0, fbW_, fbH_);

        // SetPixelFormat: 32bpp, depth 24, little-endian, true-color RGBA (R@0, G@8, B@16)
        uint8_t spf[20]{};
        spf[0] = 0; // SetPixelFormat
        spf[4] = 32; // bits-per-pixel
        spf[5] = 24; // depth
        spf[6] = 0;  // big-endian = false (little-endian)
        spf[7] = 1;  // true-color = true
        writeBe16(spf + 8, 255);  // red-max
        writeBe16(spf + 10, 255); // green-max
        writeBe16(spf + 12, 255); // blue-max
        spf[14] = 0;  // red-shift
        spf[15] = 8;  // green-shift
        spf[16] = 16; // blue-shift
        if (cb_.sendBytes) cb_.sendBytes(spf, sizeof(spf));

        sendEncodings(speedMode_, false);
        requestFramebufferUpdate(false, 0, 0, fbW_, fbH_);

        state_ = State::Normal;
        if (cb_.onReady) cb_.onReady(fbW_, fbH_, name);
        return true;
    }

    case State::Normal:
        return handleNormalMessage();

    case State::Error:
        return false;
    }
    return false;
}

void RfbDecoder::sendEncodings(bool speedMode, bool losslessOnly)
{
    speedMode_ = speedMode;
    const int jpegQuality = speedMode ? 5 : 9;
    const int compressLevel = speedMode ? 2 : 1;

    std::vector<int32_t> encs;
    encs.push_back(kEncTight);
    encs.push_back(kEncZrle);
    encs.push_back(kEncCopyRect);
    encs.push_back(kEncRaw);
    if (!losslessOnly) {
        encs.push_back(kEncJpegQualityBase + std::clamp(jpegQuality, 0, 9));
    }
    encs.push_back(kEncCompressLevelBase + std::clamp(compressLevel, 0, 9));
    encs.push_back(kEncRichCursor);
    encs.push_back(kEncLastRect);
    encs.push_back(kEncDesktopSize);
    encs.push_back(kEncExtendedDesktopSize);
    encs.push_back(kEncDesktopName);
    encs.push_back(kEncContinuousUpdates);
    encs.push_back(kEncFence);
    encs.push_back(kEncExtendedClipboard);

    std::vector<uint8_t> msg(4 + encs.size() * 4, 0);
    msg[0] = 2; // SetEncodings
    writeBe16(msg.data() + 2, static_cast<uint16_t>(encs.size()));
    for (size_t i = 0; i < encs.size(); ++i) {
        writeBe32(msg.data() + 4 + i * 4, static_cast<uint32_t>(encs[i]));
    }
    if (cb_.sendBytes) cb_.sendBytes(msg.data(), msg.size());
}

void RfbDecoder::requestFramebufferUpdate(bool incremental, int x, int y, int w, int h)
{
    const uint16_t rw = static_cast<uint16_t>(w > 0 ? w : fbW_);
    const uint16_t rh = static_cast<uint16_t>(h > 0 ? h : fbH_);
    if (rw == 0 || rh == 0) return;

    uint8_t msg[10]{};
    msg[0] = 3; // FramebufferUpdateRequest
    msg[1] = incremental ? 1 : 0;
    writeBe16(msg + 2, static_cast<uint16_t>(std::max(0, x)));
    writeBe16(msg + 4, static_cast<uint16_t>(std::max(0, y)));
    writeBe16(msg + 6, rw);
    writeBe16(msg + 8, rh);
    if (cb_.sendBytes) cb_.sendBytes(msg, sizeof(msg));
}

void RfbDecoder::sendEnableContinuousUpdates()
{
    if (fbW_ <= 0 || fbH_ <= 0) return;
    uint8_t msg[10]{};
    msg[0] = 150; // EnableContinuousUpdates
    msg[1] = 1;
    writeBe16(msg + 2, 0);
    writeBe16(msg + 4, 0);
    writeBe16(msg + 6, static_cast<uint16_t>(fbW_));
    writeBe16(msg + 8, static_cast<uint16_t>(fbH_));
    if (cb_.sendBytes) cb_.sendBytes(msg, sizeof(msg));
}

void RfbDecoder::sendPointerEvent(int x, int y, uint32_t buttonMask)
{
    uint8_t msg[6]{};
    msg[0] = 5; // PointerEvent
    msg[1] = static_cast<uint8_t>(buttonMask & 0xFFu);
    writeBe16(msg + 2, static_cast<uint16_t>(std::clamp(x, 0, std::max(0, fbW_ - 1))));
    writeBe16(msg + 4, static_cast<uint16_t>(std::clamp(y, 0, std::max(0, fbH_ - 1))));
    if (cb_.sendBytes) cb_.sendBytes(msg, sizeof(msg));
}

void RfbDecoder::sendKeyEvent(uint32_t keysym, bool pressed)
{
    if (keysym == 0) return;
    uint8_t msg[8]{};
    msg[0] = 4; // KeyEvent
    msg[1] = pressed ? 1 : 0;
    writeBe32(msg + 4, keysym);
    if (cb_.sendBytes) cb_.sendBytes(msg, sizeof(msg));
}

void RfbDecoder::sendClipboard(const std::string& utf8Text)
{
    if (supportsExtClipboard_) {
        // ExtendedClipboard PROVIDE with UTF-8 null-terminated zlib payload
        std::vector<uint8_t> raw(4 + utf8Text.size() + 1, 0);
        writeBe32(raw.data(), static_cast<uint32_t>(utf8Text.size() + 1));
        std::memcpy(raw.data() + 4, utf8Text.data(), utf8Text.size());
        const auto compressed = deflateStoredZlib(raw.data(), raw.size());
        const uint32_t payloadLen = 4u + static_cast<uint32_t>(compressed.size());
        std::vector<uint8_t> msg(8 + payloadLen, 0);
        msg[0] = 6; // ClientCutText
        writeBe32(msg.data() + 4, static_cast<uint32_t>(-static_cast<int32_t>(payloadLen)));
        writeBe32(msg.data() + 8, kExtClipActionProvide | kExtClipFormatText);
        std::memcpy(msg.data() + 12, compressed.data(), compressed.size());
        if (cb_.sendBytes) cb_.sendBytes(msg.data(), msg.size());
        return;
    }

    // Standard RFB ClientCutText (Latin-1)
    std::string latin1;
    latin1.reserve(utf8Text.size());
    for (unsigned char c : utf8Text) {
        if (c < 0x80u) latin1.push_back(static_cast<char>(c));
    }
    std::vector<uint8_t> msg(8 + latin1.size(), 0);
    msg[0] = 6;
    writeBe32(msg.data() + 4, static_cast<uint32_t>(latin1.size()));
    std::memcpy(msg.data() + 8, latin1.data(), latin1.size());
    if (cb_.sendBytes) cb_.sendBytes(msg.data(), msg.size());
}

void RfbDecoder::sendFence(uint32_t flags, const uint8_t* payload, size_t len)
{
    if (!supportsFence_) return;
    const size_t n = std::min<size_t>(len, 64);
    std::vector<uint8_t> msg(9 + n, 0);
    msg[0] = 248; // Fence
    writeBe32(msg.data() + 4, flags);
    msg[8] = static_cast<uint8_t>(n);
    if (n > 0 && payload) {
        std::memcpy(msg.data() + 9, payload, n);
    }
    if (cb_.sendBytes) cb_.sendBytes(msg.data(), msg.size());
}

bool RfbDecoder::handleNormalMessage()
{
    if (inUpdate_) {
        return parseFramebufferUpdate();
    }
    if (avail() < 1) return false;

    const uint8_t msgType = ptr()[0];
    switch (msgType) {
    case 0: { // FramebufferUpdate
        if (avail() < 4) return false;
        rectsRemaining_ = readBe16(ptr() + 2);
        consume(4);
        inUpdate_ = true;
        if (rectsRemaining_ == 0) {
            inUpdate_ = false;
            if (cb_.onFrameEnd) cb_.onFrameEnd();
            if (!continuousUpdatesActive_) requestFramebufferUpdate(true);
            return true;
        }
        return parseFramebufferUpdate();
    }

    case 1: { // SetColourMapEntries (skip)
        if (avail() < 6) return false;
        const uint16_t count = readBe16(ptr() + 4);
        const size_t total = 6u + static_cast<size_t>(count) * 6u;
        if (avail() < total) return false;
        consume(total);
        return true;
    }

    case 2: // Bell
        consume(1);
        return true;

    case 3: { // ServerCutText (standard or ExtendedClipboard)
        if (avail() < 8) return false;
        const int32_t signedLen = readBeS32(ptr() + 4);
        if (signedLen < 0) {
            // ExtendedClipboard (-320); unsigned negation avoids UB on INT32_MIN
            const uint32_t extLen = 0u - static_cast<uint32_t>(signedLen);
            if (extLen < 4 || extLen > 4u * 1024u * 1024u) {
                emitError("Invalid ExtendedClipboard payload length");
                return false;
            }
            if (avail() < 8u + extLen) return false;
            const uint32_t flags = readBe32(ptr() + 8);
            const uint8_t* payload = ptr() + 12;
            const size_t payloadLen = extLen - 4;

            if (flags & kExtClipActionCaps) {
                supportsExtClipboard_ = true;
                // Reply with our caps (UTF-8 text + notify/request/provide)
                uint8_t capsMsg[16]{};
                capsMsg[0] = 6;
                writeBe32(capsMsg + 4, static_cast<uint32_t>(-8));
                writeBe32(capsMsg + 8, kExtClipActionCaps | kExtClipActionRequest | kExtClipActionNotify | kExtClipActionProvide | kExtClipFormatText);
                writeBe32(capsMsg + 12, 262144u); // 256 KiB max text
                if (cb_.sendBytes) cb_.sendBytes(capsMsg, sizeof(capsMsg));
            } else if ((flags & kExtClipActionNotify) && (flags & kExtClipFormatText)) {
                uint8_t reqMsg[12]{};
                reqMsg[0] = 6;
                writeBe32(reqMsg + 4, static_cast<uint32_t>(-4));
                writeBe32(reqMsg + 8, kExtClipActionRequest | kExtClipFormatText);
                if (cb_.sendBytes) cb_.sendBytes(reqMsg, sizeof(reqMsg));
            } else if ((flags & kExtClipActionProvide) && (flags & kExtClipFormatText) && payloadLen > 0) {
                ZlibInflater clipInf;
                std::vector<uint8_t> inflated;
                if (clipInf.inflate(payload, payloadLen, inflated, 1024u * 1024u) && inflated.size() >= 4) {
                    const uint32_t strLen = readBe32(inflated.data());
                    const size_t actual = std::min<size_t>(strLen, inflated.size() - 4);
                    std::string text(reinterpret_cast<const char*>(inflated.data() + 4), actual);
                    while (!text.empty() && text.back() == '\0') text.pop_back();
                    if (cb_.onClipboard) cb_.onClipboard(text);
                }
            }
            consume(8u + extLen);
            return true;
        }

        const uint32_t len = static_cast<uint32_t>(signedLen);
        if (len > 4u * 1024u * 1024u) {
            emitError("ServerCutText exceeds limit");
            return false;
        }
        if (avail() < 8u + len) return false;
        const std::string text(reinterpret_cast<const char*>(ptr() + 8), len);
        consume(8u + len);
        if (cb_.onClipboard) cb_.onClipboard(text);
        return true;
    }

    case 150: // EndOfContinuousUpdates
        consume(1);
        continuousUpdatesActive_ = true;
        sendEnableContinuousUpdates();
        return true;

    case 248: { // Fence
        if (avail() < 9) return false;
        const uint32_t flags = readBe32(ptr() + 4);
        const uint8_t len = ptr()[8];
        if (avail() < 9u + len) return false;
        std::vector<uint8_t> payload(ptr() + 9, ptr() + 9 + len);
        consume(9u + len);
        supportsFence_ = true;
        if (flags & kFenceFlagRequest) {
            sendFence(flags & ~kFenceFlagRequest, payload.data(), payload.size());
        } else if (cb_.onFenceReply) {
            cb_.onFenceReply(flags, payload);
        }
        return true;
    }

    default:
        emitError("Unknown RFB server message type " + std::to_string(msgType));
        return false;
    }
}

bool RfbDecoder::parseFramebufferUpdate()
{
    while (rectsRemaining_ > 0) {
        if (avail() < 12) return false;
        const int x = static_cast<int>(readBe16(ptr()));
        const int y = static_cast<int>(readBe16(ptr() + 2));
        const int w = static_cast<int>(readBe16(ptr() + 4));
        const int h = static_cast<int>(readBe16(ptr() + 6));
        const int32_t enc = readBeS32(ptr() + 8);

        if (enc == kEncLastRect) {
            consume(12);
            rectsRemaining_ = 0;
            break;
        }
        if (enc == kEncDesktopSize) {
            consume(12);
            fbW_ = w;
            fbH_ = h;
            fb_.resizeLayer(0, w, h);
            if (continuousUpdatesActive_) sendEnableContinuousUpdates();
            --rectsRemaining_;
            continue;
        }
        if (enc == kEncExtendedDesktopSize) {
            if (avail() < 16) return false;
            const uint8_t numScreens = ptr()[12];
            const size_t total = 16u + static_cast<size_t>(numScreens) * 16u;
            if (avail() < total) return false;
            consume(total);
            fbW_ = w;
            fbH_ = h;
            fb_.resizeLayer(0, w, h);
            if (continuousUpdatesActive_) sendEnableContinuousUpdates();
            --rectsRemaining_;
            continue;
        }
        if (enc == kEncDesktopName) {
            if (avail() < 16) return false;
            const uint32_t nameLen = readBe32(ptr() + 12);
            if (nameLen > 65536u) {
                emitError("DesktopName length exceeds 64 KiB limit");
                return false;
            }
            if (avail() < 16u + nameLen) return false;
            const std::string name(reinterpret_cast<const char*>(ptr() + 16), nameLen);
            consume(16u + nameLen);
            if (cb_.onDesktopName) cb_.onDesktopName(name);
            --rectsRemaining_;
            continue;
        }
        if (enc == kEncRichCursor) {
            if (w > 256 || h > 256) {
                emitError("RichCursor dimensions exceed 256x256 limit");
                return false;
            }
            if (!decodeRichCursor(x, y, w, h)) return false;
            --rectsRemaining_;
            continue;
        }

        // Guard pixel rects against 32-bit x86 integer multiplication overflow
        const uint64_t rectPixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || rectPixels > 64ull * 1024ull * 1024ull) {
            emitError("RFB rectangle dimensions out of bounds");
            return false;
        }
        if (enc == kEncRaw) {
            if (!decodeRawRect(x, y, w, h)) return false;
            --rectsRemaining_;
            continue;
        }
        if (enc == kEncCopyRect) {
            if (!decodeCopyRect(x, y, w, h)) return false;
            --rectsRemaining_;
            continue;
        }
        if (enc == kEncTight) {
            if (!decodeTightRect(x, y, w, h)) return false;
            --rectsRemaining_;
            continue;
        }
        if (enc == kEncZrle) {
            if (!decodeZrleRect(x, y, w, h)) return false;
            --rectsRemaining_;
            continue;
        }

        emitError("Unsupported RFB encoding " + std::to_string(enc));
        return false;
    }

    inUpdate_ = false;
    if (cb_.onFrameEnd) cb_.onFrameEnd();
    if (!continuousUpdatesActive_) {
        requestFramebufferUpdate(true);
    }
    return true;
}

bool RfbDecoder::decodeRawRect(int x, int y, int w, int h)
{
    const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    if (avail() < 12u + bytes) return false;
    fb_.blitRgbaOnLayer(0, x, y, w, h, ptr() + 12);
    consume(12u + bytes);
    return true;
}

bool RfbDecoder::decodeCopyRect(int x, int y, int w, int h)
{
    if (avail() < 16) return false;
    const int sx = static_cast<int>(readBe16(ptr() + 12));
    const int sy = static_cast<int>(readBe16(ptr() + 14));
    consume(16);
    fb_.copyRect(0, sx, sy, w, h, 0, x, y, false);
    return true;
}

bool RfbDecoder::decodeRichCursor(int hx, int hy, int w, int h)
{
    const size_t pxBytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    const size_t maskRow = (static_cast<size_t>(w) + 7u) / 8u;
    const size_t maskBytes = maskRow * static_cast<size_t>(h);
    if (avail() < 12u + pxBytes + maskBytes) return false;

    const uint8_t* px = ptr() + 12;
    const uint8_t* mask = px + pxBytes;
    scratchRgba_.resize(pxBytes);
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            const size_t idx = (static_cast<size_t>(row) * static_cast<size_t>(w) + static_cast<size_t>(col)) * 4u;
            const bool opaque = ((mask[static_cast<size_t>(row) * maskRow + static_cast<size_t>(col / 8)]
                                  >> (7 - (col & 7))) & 1u) != 0u;
            scratchRgba_[idx + 0] = px[idx + 0];
            scratchRgba_[idx + 1] = px[idx + 1];
            scratchRgba_[idx + 2] = px[idx + 2];
            scratchRgba_[idx + 3] = opaque ? 255u : 0u;
        }
    }
    fb_.setCursorRgba(hx, hy, w, h, scratchRgba_.data());
    consume(12u + pxBytes + maskBytes);
    return true;
}

bool RfbDecoder::parseCompactLength(size_t& cursor, uint32_t& outLen) const noexcept
{
    if (cursor >= avail()) return false;
    uint32_t b0 = ptr()[cursor++];
    uint32_t len = b0 & 0x7Fu;
    if (b0 & 0x80u) {
        if (cursor >= avail()) return false;
        uint32_t b1 = ptr()[cursor++];
        len |= (b1 & 0x7Fu) << 7;
        if (b1 & 0x80u) {
            if (cursor >= avail()) return false;
            uint32_t b2 = ptr()[cursor++];
            // Per Tight specification, byte 3 uses all 8 bits (max 4,194,303 bytes)
            len |= b2 << 14;
        }
    }
    outLen = len;
    return true;
}

bool RfbDecoder::decodeTightRect(int x, int y, int w, int h)
{
    if (avail() < 13) return false;
    size_t cur = 12;
    const uint8_t ctl = ptr()[cur++];

    // Reset zlib streams if bits 0..3 are set
    for (int s = 0; s < 4; ++s) {
        if (ctl & (1u << s)) {
            tightStreams_[static_cast<size_t>(s)].reset();
        }
    }

    const uint8_t mode = ctl >> 4;
    if (mode == 8) {
        // FillCompression: 3-byte TPIXEL (R, G, B)
        if (cur + 3 > avail()) return false;
        const uint8_t r = ptr()[cur];
        const uint8_t g = ptr()[cur + 1];
        const uint8_t b = ptr()[cur + 2];
        consume(cur + 3);
        fb_.fillRectOnLayer(0, x, y, w, h, r, g, b, 255);
        return true;
    }

    if (mode == 9) {
        // JpegCompression: compact length + raw JPEG bytes -> WIC hardware decode!
        uint32_t jpegLen = 0;
        if (!parseCompactLength(cur, jpegLen)) return false;
        if (cur + jpegLen > avail()) return false;
        DecodedImage img;
        if (decodeEncodedImage(ptr() + cur, jpegLen, img)) {
            fb_.drawImageOnLayer(0, x, y, img, false);
        }
        consume(cur + jpegLen);
        return true;
    }

    if (mode > 7) {
        emitError("Unsupported Tight compression sub-mode");
        return false;
    }

    // BasicCompression (streamId = (ctl >> 4) & 3)
    const size_t streamId = static_cast<size_t>((ctl >> 4) & 3u);
    uint8_t filterId = 0; // CopyFilter
    if (ctl & 0x40u) {
        if (cur >= avail()) return false;
        filterId = ptr()[cur++];
    }

    std::vector<uint8_t> palette;
    int numColors = 0;
    size_t uncompLen = 0;

    if (filterId == 1) {
        // PaletteFilter
        if (cur >= avail()) return false;
        numColors = static_cast<int>(ptr()[cur++]) + 1;
        const size_t palBytes = static_cast<size_t>(numColors) * 3u;
        if (cur + palBytes > avail()) return false;
        palette.assign(ptr() + cur, ptr() + cur + palBytes);
        cur += palBytes;
        uncompLen = (numColors <= 2)
            ? ((static_cast<size_t>(w) + 7u) / 8u) * static_cast<size_t>(h)
            : static_cast<size_t>(w) * static_cast<size_t>(h);
    } else if (filterId == 0 || filterId == 2) {
        uncompLen = static_cast<size_t>(w) * static_cast<size_t>(h) * 3u;
    } else {
        emitError("Unsupported Tight filter id");
        return false;
    }

    const uint8_t* rawData = nullptr;
    size_t totalConsumed = 0;
    if (uncompLen < 12) {
        if (cur + uncompLen > avail()) return false;
        rawData = ptr() + cur;
        totalConsumed = cur + uncompLen;
    } else {
        uint32_t compLen = 0;
        if (!parseCompactLength(cur, compLen)) return false;
        if (cur + compLen > avail()) return false;
        scratchInflate_.clear();
        if (!tightStreams_[streamId].inflate(ptr() + cur, compLen, scratchInflate_, uncompLen + 65536u)) {
            emitError("Tight zlib inflate failed");
            return false;
        }
        if (scratchInflate_.size() < uncompLen) {
            emitError("Tight inflated buffer truncated");
            return false;
        }
        rawData = scratchInflate_.data();
        totalConsumed = cur + compLen;
    }

    const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    scratchRgba_.resize(pxCount * 4u);

    if (filterId == 0) {
        // CopyFilter: 3 bytes RGB per pixel
        for (size_t i = 0; i < pxCount; ++i) {
            scratchRgba_[i * 4 + 0] = rawData[i * 3 + 0];
            scratchRgba_[i * 4 + 1] = rawData[i * 3 + 1];
            scratchRgba_[i * 4 + 2] = rawData[i * 3 + 2];
            scratchRgba_[i * 4 + 3] = 255;
        }
    } else if (filterId == 1) {
        // PaletteFilter
        if (numColors <= 2) {
            const size_t rowBytes = (static_cast<size_t>(w) + 7u) / 8u;
            for (int r = 0; r < h; ++r) {
                for (int c = 0; c < w; ++c) {
                    const uint8_t bit = (rawData[static_cast<size_t>(r) * rowBytes + static_cast<size_t>(c / 8)]
                                         >> (7 - (c & 7))) & 1u;
                    const size_t pIdx = (static_cast<int>(bit) < numColors ? static_cast<size_t>(bit) : 0u) * 3u;
                    const size_t dIdx = (static_cast<size_t>(r) * static_cast<size_t>(w) + static_cast<size_t>(c)) * 4u;
                    scratchRgba_[dIdx + 0] = palette[pIdx + 0];
                    scratchRgba_[dIdx + 1] = palette[pIdx + 1];
                    scratchRgba_[dIdx + 2] = palette[pIdx + 2];
                    scratchRgba_[dIdx + 3] = 255;
                }
            }
        } else {
            for (size_t i = 0; i < pxCount; ++i) {
                const size_t idx = std::min<size_t>(rawData[i], static_cast<size_t>(numColors - 1)) * 3u;
                scratchRgba_[i * 4 + 0] = palette[idx + 0];
                scratchRgba_[i * 4 + 1] = palette[idx + 1];
                scratchRgba_[i * 4 + 2] = palette[idx + 2];
                scratchRgba_[i * 4 + 3] = 255;
            }
        }
    } else if (filterId == 2) {
        // GradientFilter
        std::vector<uint8_t> prevRow(static_cast<size_t>(w) * 3u, 0);
        std::vector<uint8_t> curRow(static_cast<size_t>(w) * 3u, 0);
        for (int r = 0; r < h; ++r) {
            for (int c = 0; c < w; ++c) {
                const size_t sIdx = (static_cast<size_t>(r) * static_cast<size_t>(w) + static_cast<size_t>(c)) * 3u;
                const size_t dIdx = (static_cast<size_t>(r) * static_cast<size_t>(w) + static_cast<size_t>(c)) * 4u;
                for (int ch = 0; ch < 3; ++ch) {
                    const int left = (c > 0) ? curRow[static_cast<size_t>(c - 1) * 3u + static_cast<size_t>(ch)] : 0;
                    const int above = prevRow[static_cast<size_t>(c) * 3u + static_cast<size_t>(ch)];
                    const int diag = (c > 0) ? prevRow[static_cast<size_t>(c - 1) * 3u + static_cast<size_t>(ch)] : 0;
                    const int est = std::clamp(left + above - diag, 0, 255);
                    const uint8_t val = static_cast<uint8_t>((est + rawData[sIdx + static_cast<size_t>(ch)]) & 0xFF);
                    curRow[static_cast<size_t>(c) * 3u + static_cast<size_t>(ch)] = val;
                    scratchRgba_[dIdx + static_cast<size_t>(ch)] = val;
                }
                scratchRgba_[dIdx + 3] = 255;
            }
            prevRow.swap(curRow);
        }
    }

    fb_.blitRgbaOnLayer(0, x, y, w, h, scratchRgba_.data());
    consume(totalConsumed);
    return true;
}

bool RfbDecoder::decodeZrleRect(int x, int y, int w, int h)
{
    if (avail() < 16) return false;
    const uint32_t compLen = readBe32(ptr() + 12);
    if (compLen > 64u * 1024u * 1024u) {
        emitError("ZRLE compressed payload exceeds 64 MiB limit");
        return false;
    }
    if (avail() < 16u + compLen) return false;

    scratchInflate_.clear();
    const size_t maxInflated = std::min<size_t>(
        64u * 1024u * 1024u,
        static_cast<size_t>(w) * static_cast<size_t>(h) * 4u + 65536u);
    if (!zrleStream_.inflate(ptr() + 16, compLen, scratchInflate_, maxInflated)) {
        emitError("ZRLE zlib inflate failed");
        return false;
    }
    consume(16u + compLen);

    const uint8_t* p = scratchInflate_.data();
    const size_t n = scratchInflate_.size();
    size_t pos = 0;

    auto readCpixel = [&](uint8_t& r, uint8_t& g, uint8_t& b) -> bool {
        if (pos + 3 > n) return false;
        // Little-endian 24-bit CPIXEL matching our SetPixelFormat (R@0, G@8, B@16)
        r = p[pos++];
        g = p[pos++];
        b = p[pos++];
        return true;
    };

    std::vector<uint8_t> tileRgba(64u * 64u * 4u);
    for (int ty = 0; ty < h; ty += 64) {
        const int th = std::min(64, h - ty);
        for (int tx = 0; tx < w; tx += 64) {
            const int tw = std::min(64, w - tx);
            if (pos >= n) return true;
            const uint8_t sub = p[pos++];
            const size_t tilePx = static_cast<size_t>(tw) * static_cast<size_t>(th);

            if (sub == 0) {
                // Raw tile
                for (size_t i = 0; i < tilePx; ++i) {
                    uint8_t r = 0, g = 0, b = 0;
                    if (!readCpixel(r, g, b)) return true;
                    tileRgba[i * 4 + 0] = r;
                    tileRgba[i * 4 + 1] = g;
                    tileRgba[i * 4 + 2] = b;
                    tileRgba[i * 4 + 3] = 255;
                }
                fb_.blitRgbaOnLayer(0, x + tx, y + ty, tw, th, tileRgba.data());
            } else if (sub == 1) {
                // Solid tile
                uint8_t r = 0, g = 0, b = 0;
                if (!readCpixel(r, g, b)) return true;
                fb_.fillRectOnLayer(0, x + tx, y + ty, tw, th, r, g, b, 255);
            } else if (sub >= 2 && sub <= 16) {
                // Packed palette tile
                const int palSize = sub;
                uint8_t pal[16][3]{};
                for (int i = 0; i < palSize; ++i) {
                    if (!readCpixel(pal[i][0], pal[i][1], pal[i][2])) return true;
                }
                const int bpp = (palSize == 2) ? 1 : (palSize <= 4 ? 2 : 4);
                const uint8_t mask = static_cast<uint8_t>((1u << bpp) - 1u);
                for (int row = 0; row < th; ++row) {
                    int bitPos = 8;
                    uint8_t byteVal = 0;
                    for (int col = 0; col < tw; ++col) {
                        if (bitPos == 8) {
                            if (pos >= n) return true;
                            byteVal = p[pos++];
                            bitPos = 0;
                        }
                        const uint8_t idx = static_cast<uint8_t>((byteVal >> (8 - bpp - bitPos)) & mask);
                        bitPos += bpp;
                        const size_t di = (static_cast<size_t>(row) * static_cast<size_t>(tw) + static_cast<size_t>(col)) * 4u;
                        const uint8_t safeIdx = (idx < palSize) ? idx : 0;
                        tileRgba[di + 0] = pal[safeIdx][0];
                        tileRgba[di + 1] = pal[safeIdx][1];
                        tileRgba[di + 2] = pal[safeIdx][2];
                        tileRgba[di + 3] = 255;
                    }
                }
                fb_.blitRgbaOnLayer(0, x + tx, y + ty, tw, th, tileRgba.data());
            } else if (sub == 128) {
                // Plain RLE
                size_t written = 0;
                while (written < tilePx) {
                    uint8_t r = 0, g = 0, b = 0;
                    if (!readCpixel(r, g, b)) return true;
                    size_t run = 1;
                    while (pos < n) {
                        const uint8_t lenB = p[pos++];
                        const size_t remain = tilePx - written;
                        run = (lenB >= remain || run > remain - lenB) ? remain : (run + lenB);
                        if (lenB != 255) break;
                    }
                    const size_t end = std::min(tilePx, written + run);
                    for (size_t i = written; i < end; ++i) {
                        tileRgba[i * 4 + 0] = r;
                        tileRgba[i * 4 + 1] = g;
                        tileRgba[i * 4 + 2] = b;
                        tileRgba[i * 4 + 3] = 255;
                    }
                    written = end;
                }
                fb_.blitRgbaOnLayer(0, x + tx, y + ty, tw, th, tileRgba.data());
            } else if (sub >= 130) {
                // Palette RLE
                const int palSize = sub - 128;
                uint8_t pal[128][3]{};
                for (int i = 0; i < palSize; ++i) {
                    if (!readCpixel(pal[i][0], pal[i][1], pal[i][2])) return true;
                }
                size_t written = 0;
                while (written < tilePx && pos < n) {
                    const uint8_t code = p[pos++];
                    const uint8_t idx = code & 0x7Fu;
                    size_t run = 1;
                    if (code & 0x80u) {
                        while (pos < n) {
                            const uint8_t lenB = p[pos++];
                            const size_t remain = tilePx - written;
                            run = (lenB >= remain || run > remain - lenB) ? remain : (run + lenB);
                            if (lenB != 255) break;
                        }
                    }
                    const uint8_t safeIdx = (idx < palSize) ? idx : 0;
                    const size_t end = std::min(tilePx, written + run);
                    for (size_t i = written; i < end; ++i) {
                        tileRgba[i * 4 + 0] = pal[safeIdx][0];
                        tileRgba[i * 4 + 1] = pal[safeIdx][1];
                        tileRgba[i * 4 + 2] = pal[safeIdx][2];
                        tileRgba[i * 4 + 3] = 255;
                    }
                    written = end;
                }
                fb_.blitRgbaOnLayer(0, x + tx, y + ty, tw, th, tileRgba.data());
            } else {
                emitError("Unknown ZRLE tile subencoding " + std::to_string(sub));
                return false;
            }
        }
    }
    return true;
}

// ============================= DirectVncSession =============================

DirectVncSession::DirectVncSession(SessionCallbacks callbacks)
    : callbacks_(std::move(callbacks))
{
    stats_.codecLabel = "Direct VNC";
    stats_.unencrypted = true;
}

DirectVncSession::~DirectVncSession()
{
    disconnect();
}

int64_t DirectVncSession::nowMs() noexcept
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void DirectVncSession::notifyStateEvent(const SessionStateEvent& ev)
{
    if (callbacks_.onStateEvent) {
        callbacks_.onStateEvent(ev);
    }
}

void DirectVncSession::setTunnelState(const std::string& stateLabel)
{
    std::lock_guard<std::mutex> lock(statsMu_);
    stats_.tunnelState = stateLabel;
}

bool DirectVncSession::parseHostPort(std::string_view input, std::string& outHost, uint16_t& outPort)
{
    std::string s = trim(input);
    if (s.empty()) return false;
    if (s.rfind("vnc://", 0) == 0) s = s.substr(6);
    if (const size_t slash = s.find('/'); slash != std::string::npos) s = s.substr(0, slash);

    outPort = 5900;
    if (!s.empty() && s.front() == '[') {
        const size_t close = s.find(']');
        if (close == std::string::npos) return false;
        outHost = s.substr(1, close - 1);
        if (close + 1 < s.size() && s[close + 1] == ':') {
            const int p = std::atoi(s.substr(close + 2).c_str());
            if (p <= 0 || p > 65535) return false;
            outPort = static_cast<uint16_t>(p);
        }
    } else {
        const size_t colon = s.rfind(':');
        if (colon != std::string::npos) {
            outHost = s.substr(0, colon);
            const int p = std::atoi(s.substr(colon + 1).c_str());
            if (p <= 0 || p > 65535) return false;
            outPort = static_cast<uint16_t>(p < 100 ? (5900 + p) : p);
        } else {
            outHost = s;
        }
    }
    return !outHost.empty();
}

bool DirectVncSession::connect(const std::string& hostPort, const std::string& password, bool speedMode)
{
    disconnect();
    std::string host;
    uint16_t port = 5900;
    if (!parseHostPort(hostPort, host, port)) {
        SessionStateEvent ev;
        ev.state = SessionState::Error;
        ev.message = "Invalid VNC address";
        ev.detail = "Invalid VNC address (use host:5900).";
        ev.isRetryable = false;
        notifyStateEvent(ev);
        return false;
    }

    speedMode_.store(speedMode);
    fb_.clear();
    {
        std::lock_guard<std::mutex> lock(statsMu_);
        stats_ = SessionStats{};
        stats_.codecLabel = speedMode ? "VNC · Speed" : "VNC · Quality";
        stats_.unencrypted = true;
        stats_.tunnelState = "connecting";
    }
    diagLog().info("vnc", "Opening Direct VNC TCP session (unencrypted) to " + host + ":" + std::to_string(port));
    running_.store(true);
    {
        SessionStateEvent ev;
        ev.state = SessionState::Connecting;
        ev.message = "Connecting...";
        ev.detail = "Connecting to VNC " + host + ":" + std::to_string(port) + "...";
        notifyStateEvent(ev);
    }
    ioThread_ = std::thread(&DirectVncSession::ioLoop, this, std::move(host), port, password);
    return true;
}

void DirectVncSession::disconnect()
{
    running_.store(false);
    {
        std::lock_guard<std::mutex> lock(sockMu_);
        if (sock_ != kInvalidSocket) {
#ifdef _WIN32
            shutdown(sock_, SD_BOTH);
#else
            shutdown(sock_, SHUT_RDWR);
#endif
        }
    }
    if (ioThread_.joinable()) {
        ioThread_.join();
    }
    std::lock_guard<std::mutex> lock(sockMu_);
    decoder_.reset();
}

void DirectVncSession::sendRaw(const uint8_t* data, size_t len)
{
    std::lock_guard<std::mutex> lock(sockMu_);
    if (sock_ == kInvalidSocket || !data || len == 0) return;
    size_t sent = 0;
    while (sent < len) {
        const auto n = ::send(sock_, reinterpret_cast<const char*>(data + sent), static_cast<int>(len - sent), 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void DirectVncSession::sendPointer(int x, int y, uint32_t buttonMask)
{
    fb_.setCursorPosition(x, y);
    std::lock_guard<std::mutex> lock(sockMu_);
    if (decoder_ && decoder_->isReady()) {
        decoder_->sendPointerEvent(x, y, buttonMask);
    }
}

void DirectVncSession::sendKey(uint32_t keysym, bool pressed)
{
    std::lock_guard<std::mutex> lock(sockMu_);
    if (decoder_ && decoder_->isReady()) {
        decoder_->sendKeyEvent(keysym, pressed);
    }
}

void DirectVncSession::sendClipboard(const std::string& utf8Text)
{
    std::lock_guard<std::mutex> lock(sockMu_);
    if (decoder_ && decoder_->isReady()) {
        decoder_->sendClipboard(utf8Text);
    }
}

void DirectVncSession::sendResize(int, int, int)
{
    // Direct VNC desktop stays at host resolution (scaled cleanly via Direct3D11 CAS).
}

void DirectVncSession::setSpeedMode(bool speedMode)
{
    speedMode_.store(speedMode);
    std::lock_guard<std::mutex> lock(sockMu_);
    if (decoder_ && decoder_->isReady()) {
        decoder_->sendEncodings(speedMode, false);
        decoder_->requestFramebufferUpdate(false);
    }
    std::lock_guard<std::mutex> sl(statsMu_);
    stats_.codecLabel = speedMode ? "VNC · Speed" : "VNC · Quality";
}

SessionStats DirectVncSession::stats() const
{
    std::lock_guard<std::mutex> lock(statsMu_);
    return stats_;
}

void DirectVncSession::ioLoop(std::string host, uint16_t port, std::string password)
{
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfo* result = nullptr;
    const std::string portStr = std::to_string(port);
    if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &result) != 0 || !result) {
        secureWipeString(password);
        const bool wasRunning = running_.exchange(false);
        if (wasRunning) {
            setTunnelState("error");
            diagLog().error("vnc", "DNS resolution failed for host " + host);
            SessionStateEvent ev;
            ev.state = SessionState::Error;
            ev.message = "Could not connect";
            ev.detail = "Could not resolve host " + host;
            ev.isRetryable = true;
            notifyStateEvent(ev);
        }
        return;
    }

    auto setNonBlocking = [](NativeSocket fd, bool nb) {
#ifdef _WIN32
        u_long mode = nb ? 1 : 0;
        ioctlsocket(fd, FIONBIO, &mode);
#else
        const int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
    };

    NativeSocket s = kInvalidSocket;
    for (addrinfo* rp = result; rp != nullptr && running_.load(); rp = rp->ai_next) {
        s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (s == kInvalidSocket) continue;
        int nodelay = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
#ifdef __APPLE__
        int nosig = 1;
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
        int rcvBuf = 256 * 1024;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));

        // Cancellable non-blocking connect with 8s timeout (never freezes UI on Back/Close!)
        setNonBlocking(s, true);
        int rc = ::connect(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen));
        bool connected = (rc == 0);
        if (!connected) {
            int waitedMs = 0;
            while (running_.load() && waitedMs < 8000) {
#ifdef _WIN32
                WSAPOLLFD pfd{s, POLLOUT, 0};
                const int pr = WSAPoll(&pfd, 1, 100);
#else
                pollfd pfd{s, POLLOUT, 0};
                const int pr = poll(&pfd, 1, 100);
#endif
                if (pr > 0) {
                    int soErr = 0;
                    socklen_t len = sizeof(soErr);
                    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len);
                    connected = (soErr == 0 && (pfd.revents & (POLLERR | POLLHUP)) == 0);
                    break;
                }
                if (pr < 0) break;
                waitedMs += 100;
            }
        }
        if (connected) {
            setNonBlocking(s, false);
            break;
        }
#ifdef _WIN32
        closesocket(s);
#else
        ::close(s);
#endif
        s = kInvalidSocket;
    }
    freeaddrinfo(result);

    if (s == kInvalidSocket) {
        secureWipeString(password);
        const bool wasRunning = running_.exchange(false);
        if (wasRunning) {
            setTunnelState("error");
            diagLog().error("vnc", "TCP connect failed to " + host + ":" + portStr);
            SessionStateEvent ev;
            ev.state = SessionState::Error;
            ev.message = "Could not connect";
            ev.detail = "Failed to connect to " + host + ":" + portStr;
            ev.isRetryable = true;
            notifyStateEvent(ev);
        }
        return;
    }

    setTunnelState("handshaking");
    diagLog().info("vnc", "TCP connected to " + host + ":" + portStr + "; starting RFB handshake");
    {
        SessionStateEvent ev;
        ev.state = SessionState::Waiting;
        ev.message = "Authenticating...";
        ev.detail = "Performing RFB handshake with " + host + ":" + portStr + "...";
        notifyStateEvent(ev);
    }

    fpsWindowStartMs_ = nowMs();
    fpsFrames_ = 0;
    lastFrameActivityMs_ = fpsWindowStartMs_;
    lastFenceSentMs_ = 0;
    losslessSettled_ = false;

    RfbDecoder::Callbacks dcb;
    dcb.sendBytes = [this](const uint8_t* data, size_t len) {
        if (sock_ == kInvalidSocket || !data || len == 0) return;
        size_t sent = 0;
        while (sent < len) {
            const auto n = ::send(sock_, reinterpret_cast<const char*>(data + sent), static_cast<int>(len - sent), 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
    };
    dcb.onReady = [this](int w, int h, const std::string& name) {
        {
            std::lock_guard<std::mutex> lock(statsMu_);
            stats_.remoteWidth = w;
            stats_.remoteHeight = h;
            stats_.codecLabel = speedMode_.load() ? "VNC · Speed" : "VNC · Quality";
            stats_.unencrypted = true;
            stats_.tunnelState = "connected";
        }
        diagLog().info("vnc", "RFB handshake complete (" + std::to_string(w) + "x" + std::to_string(h) + ")");
        if (callbacks_.onDesktopName && !name.empty()) callbacks_.onDesktopName(name);
        SessionStateEvent ev;
        ev.state = SessionState::Connected;
        ev.message = "Connected";
        notifyStateEvent(ev);
    };
    bool awaitingSettleFrame = false;
    dcb.onFrameEnd = [this, &awaitingSettleFrame]() {
        const int64_t now = nowMs();
        lastFrameActivityMs_ = now;
        if (awaitingSettleFrame) {
            // Lossless settle frame arrived — now safely restore Speed mode encodings for next motion
            awaitingSettleFrame = false;
            if (speedMode_.load() && decoder_) {
                decoder_->sendEncodings(true, false);
            }
        } else {
            losslessSettled_ = false;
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
        if (callbacks_.onFrameReady) callbacks_.onFrameReady();
    };
    dcb.onClipboard = [this](const std::string& text) {
        if (callbacks_.onClipboard) callbacks_.onClipboard(text);
    };
    dcb.onDesktopName = [this](const std::string& name) {
        if (callbacks_.onDesktopName) callbacks_.onDesktopName(name);
    };
    dcb.onFenceReply = [this](uint32_t, const std::vector<uint8_t>&) {
        if (lastFenceSentMs_ > 0) {
            const double rtt = static_cast<double>(nowMs() - lastFenceSentMs_);
            lastFenceSentMs_ = 0;
            std::lock_guard<std::mutex> lock(statsMu_);
            stats_.rttMs = (stats_.rttMs <= 0.1) ? rtt : (stats_.rttMs * 0.75 + rtt * 0.25);
        }
    };
    dcb.onError = [this](const std::string& msg) {
        running_.store(false);
        setTunnelState("error");
        const std::string lower = toLowerAscii(msg);
        const bool isAuth = (lower.find("auth") != std::string::npos
                             || lower.find("password") != std::string::npos
                             || lower.find("security") != std::string::npos
                             || lower.find("downgrade") != std::string::npos);
        diagLog().error("vnc", "RFB error: " + msg);
        SessionStateEvent ev;
        ev.state = SessionState::Error;
        ev.message = isAuth ? "Authentication failed" : "VNC error";
        ev.detail = msg;
        ev.isAuthError = isAuth;
        ev.isRetryable = !isAuth;
        notifyStateEvent(ev);
    };

    {
        std::lock_guard<std::mutex> lock(sockMu_);
        sock_ = s;
        decoder_ = std::make_unique<RfbDecoder>(fb_, std::move(dcb), std::move(password), speedMode_.load());
    }
    secureWipeString(password);

    std::vector<uint8_t> buf(65536);
    int64_t lastProbeAt = nowMs();

    while (running_.load()) {
#ifdef _WIN32
        WSAPOLLFD pfd{s, POLLIN, 0};
        const int ready = WSAPoll(&pfd, 1, 100);
#else
        pollfd pfd{s, POLLIN, 0};
        const int ready = poll(&pfd, 1, 100);
#endif
        if (ready < 0) break;

        if (ready > 0) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            if (pfd.revents & POLLIN) {
                const auto n = ::recv(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0);
                if (n <= 0) break;
                std::lock_guard<std::mutex> lock(sockMu_);
                if (decoder_) {
                    decoder_->feed(buf.data(), static_cast<size_t>(n));
                }
            }
        } else {
            const int64_t now = nowMs();
            std::lock_guard<std::mutex> lock(sockMu_);
            if (decoder_ && decoder_->isReady()) {
                if (decoder_->supportsFence() && lastFenceSentMs_ == 0 && (now - lastProbeAt) >= 3000) {
                    lastProbeAt = now;
                    lastFenceSentMs_ = now;
                    decoder_->sendFence(kFenceFlagRequest);
                }
                // Lossless Text Settle: switch to lossless, request crisp settle frame,
                // then restore lossy encodings inside onFrameEnd once the settle frame arrives.
                if (speedMode_.load() && !losslessSettled_ && (now - lastFrameActivityMs_) >= 400) {
                    losslessSettled_ = true;
                    awaitingSettleFrame = true;
                    decoder_->sendEncodings(false, true);
                    decoder_->requestFramebufferUpdate(false);
                }
            }
        }
    }

    const bool wasRunning = running_.exchange(false);
    bool wasReady = false;
    {
        std::lock_guard<std::mutex> lock(sockMu_);
        wasReady = (decoder_ && decoder_->isReady());
        if (sock_ != kInvalidSocket) {
#ifdef _WIN32
            closesocket(sock_);
#else
            ::close(sock_);
#endif
            sock_ = kInvalidSocket;
        }
    }
    if (wasRunning) {
        if (wasReady) {
            setTunnelState("closed");
            diagLog().info("vnc", "Direct VNC host closed the connection");
            SessionStateEvent ev;
            ev.state = SessionState::Disconnected;
            ev.message = "Disconnected";
            ev.detail = "Disconnected from VNC host.";
            ev.isRetryable = true;
            notifyStateEvent(ev);
        } else {
            setTunnelState("error");
            diagLog().error("vnc", "Direct VNC host closed the connection during RFB handshake");
            SessionStateEvent ev;
            ev.state = SessionState::Error;
            ev.message = "Connection failed";
            ev.detail = "The VNC server closed the connection during handshake.";
            ev.isRetryable = true;
            notifyStateEvent(ev);
        }
    }
}

} // namespace omg
