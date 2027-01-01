#include "net/HttpClient.h"

#include "core/Crypto.h"
#include "core/DiagnosticLog.h"
#include "core/Utf8.h"

#import <Foundation/Foundation.h>
#include <Security/Security.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

constexpr size_t kMaxHttpBodyBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxWsInboxMessages = 512u;
constexpr size_t kMaxWsInboxBytes = 32u * 1024u * 1024u;

std::string sanitizeHeaderValue(std::string_view v)
{
    std::string out;
    out.reserve(v.size());
    for (char c : v) {
        if (c != '\r' && c != '\n' && c != '\0') out.push_back(c);
    }
    return out;
}

std::string stripQueryForLog(std::string_view pathAndQuery)
{
    const size_t q = pathAndQuery.find('?');
    return std::string(q == std::string_view::npos ? pathAndQuery : pathAndQuery.substr(0, q));
}

NSString* toNSString(std::string_view s)
{
    return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
}

struct TlsRejectionInfo {
    std::string fingerprint;
    bool mismatch = false;
};

struct HttpTaskState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool bodyTooLarge = false;
    bool secure = false;
    std::string hostKey;
    omg::HttpResponse resp;
};

struct WsOpenWaiter {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool opened = false;
    std::string hostKey;
    std::string error;
};

struct WsCloseSink {
    virtual ~WsCloseSink() = default;
    virtual void onPeerClose(uint16_t closeCode, std::string reason) = 0;
};

struct DelegateShared {
    std::mutex mu;
    omg::ConfigStore* store = nullptr;
    omg::TlsTrustPromptFn trustPrompt;
    std::atomic<int> activeTlsPrompts{0};

    // Synchronized under `mu` — eliminates unsynchronized ObjC property races.
    // Keyed by `(__bridge const void*)task` so tasks from distinct NSURLSessions never collide.
    std::unordered_map<const void*, std::shared_ptr<HttpTaskState>> httpTasks;
    std::unordered_map<const void*, std::shared_ptr<WsOpenWaiter>> openWaiters;
    std::unordered_map<const void*, std::weak_ptr<WsCloseSink>> closeSinks;
    std::unordered_map<std::string, TlsRejectionInfo> lastTlsRejections;
};

} // namespace

@interface OmgSessionDelegate : NSObject <
    NSURLSessionDelegate,
    NSURLSessionTaskDelegate,
    NSURLSessionDataDelegate,
    NSURLSessionWebSocketDelegate>
@property (nonatomic, assign) std::shared_ptr<DelegateShared> shared;
@end

@implementation OmgSessionDelegate

- (void)URLSession:(NSURLSession*)session
              task:(NSURLSessionTask*)task
willPerformHTTPRedirection:(NSHTTPURLResponse*)response
        newRequest:(NSURLRequest*)request
 completionHandler:(void (^)(NSURLRequest*))completionHandler
{
    (void)session;
    (void)task;
    (void)response;
    (void)request;
    // Block all HTTP redirects (matching Windows WINHTTP_OPTION_REDIRECT_POLICY_NEVER) so
    // POST /api/tokens credentials and Guacamole-Token headers can never leak cross-host.
    completionHandler(nil);
}

- (void)URLSession:(NSURLSession*)session
    didReceiveChallenge:(NSURLAuthenticationChallenge*)challenge
      completionHandler:(void (^)(NSURLSessionAuthChallengeDisposition, NSURLCredential*))completionHandler
{
    (void)session;
    NSURLProtectionSpace* space = challenge.protectionSpace;
    if (![space.authenticationMethod isEqualToString:NSURLAuthenticationMethodServerTrust] || !space.serverTrust) {
        completionHandler(NSURLSessionAuthChallengePerformDefaultHandling, nil);
        return;
    }

    SecTrustRef trust = space.serverTrust;
    NSString* host = space.host ?: @"";
    NSInteger port = space.port > 0 ? space.port : 443;
    std::string hostKey = omg::toLowerAscii(host.UTF8String) + ":" + std::to_string(port);

    std::string fp;
    CFArrayRef chain = SecTrustCopyCertificateChain(trust);
    if (chain && CFArrayGetCount(chain) > 0) {
        SecCertificateRef leaf = (SecCertificateRef)CFArrayGetValueAtIndex(chain, 0);
        CFDataRef der = SecCertificateCopyData(leaf);
        if (der) {
            fp = omg::sha256ColonHex(CFDataGetBytePtr(der), static_cast<size_t>(CFDataGetLength(der)));
            CFRelease(der);
        }
    }
    if (chain) CFRelease(chain);

    omg::ConfigStore* store = nullptr;
    omg::TlsTrustPromptFn prompt;
    std::shared_ptr<DelegateShared> sharedCopy = self.shared;
    if (sharedCopy) {
        std::lock_guard<std::mutex> lock(sharedCopy->mu);
        store = sharedCopy->store;
        prompt = sharedCopy->trustPrompt;
    }

    // Check existing TLS pin FIRST (even if CA-signed, catch unexpected cert rotation!)
    bool hasExistingPin = false;
    bool pinMatches = false;
    if (store && !fp.empty()) {
        const auto st = store->checkTlsPin(hostKey, fp);
        hasExistingPin = (st != omg::ConfigStore::PinStatus::Unknown);
        pinMatches = (st == omg::ConfigStore::PinStatus::Match);
    }

    if (pinMatches) {
        completionHandler(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
        return;
    }

    if (!hasExistingPin && SecTrustEvaluateWithError(trust, nil)) {
        completionHandler(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
        return;
    }

    if (hasExistingPin) {
        omg::diagLog().warn("tls", "Certificate fingerprint mismatch for " + hostKey);
    }

    bool accepted = false;
    if (!fp.empty() && prompt) {
        if (sharedCopy) sharedCopy->activeTlsPrompts.fetch_add(1, std::memory_order_acq_rel);
        accepted = prompt(hostKey, fp, hasExistingPin);
        if (sharedCopy) sharedCopy->activeTlsPrompts.fetch_sub(1, std::memory_order_acq_rel);
        if (accepted && store) {
            store->trustTlsPin(hostKey, fp);
            store->saveActive();
            omg::diagLog().info("tls", "Trusted TLS certificate pin for " + hostKey);
        }
    }

    if (accepted) {
        if (sharedCopy) {
            std::lock_guard<std::mutex> lock(sharedCopy->mu);
            sharedCopy->lastTlsRejections.erase(hostKey);
        }
        completionHandler(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
    } else {
        if (sharedCopy) {
            std::lock_guard<std::mutex> lock(sharedCopy->mu);
            sharedCopy->lastTlsRejections[hostKey] = TlsRejectionInfo{fp, hasExistingPin};
        }
        omg::diagLog().warn("tls", "Rejected untrusted TLS certificate for " + hostKey);
        completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
    }
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
didReceiveResponse:(NSURLResponse*)response
 completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler
{
    (void)session;
    std::shared_ptr<HttpTaskState> st;
    if (auto sharedCopy = self.shared) {
        std::lock_guard<std::mutex> lock(sharedCopy->mu);
        const void* key = (__bridge const void*)dataTask;
        if (auto it = sharedCopy->httpTasks.find(key); it != sharedCopy->httpTasks.end()) {
            st = it->second;
        }
    }
    if (!st) {
        completionHandler(NSURLSessionResponseCancel);
        return;
    }

    bool tooLarge = false;
    std::string hostKey;
    {
        std::lock_guard<std::mutex> lock(st->mu);
        if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
            st->resp.statusCode = static_cast<int>([(NSHTTPURLResponse*)response statusCode]);
        }
        if (response.expectedContentLength > static_cast<long long>(kMaxHttpBodyBytes)) {
            st->bodyTooLarge = true;
            tooLarge = true;
            hostKey = st->hostKey;
        }
    }
    if (tooLarge) {
        omg::diagLog().warn("http", "HTTP response Content-Length exceeded 16 MiB cap (" + hostKey + ")");
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)dataTask
    didReceiveData:(NSData*)data
{
    (void)session;
    if (!data || data.length == 0) return;

    std::shared_ptr<HttpTaskState> st;
    if (auto sharedCopy = self.shared) {
        std::lock_guard<std::mutex> lock(sharedCopy->mu);
        const void* key = (__bridge const void*)dataTask;
        if (auto it = sharedCopy->httpTasks.find(key); it != sharedCopy->httpTasks.end()) {
            st = it->second;
        }
    }
    if (!st) return;

    bool overflow = false;
    std::string hostKey;
    {
        std::lock_guard<std::mutex> lock(st->mu);
        if (st->bodyTooLarge) return;
        const size_t len = static_cast<size_t>(data.length);
        if (len > kMaxHttpBodyBytes || st->resp.body.size() > kMaxHttpBodyBytes - len) {
            st->bodyTooLarge = true;
            st->resp.body.clear();
            overflow = true;
            hostKey = st->hostKey;
        } else {
            st->resp.body.append(static_cast<const char*>(data.bytes), len);
        }
    }

    if (overflow) {
        omg::diagLog().warn("http", "HTTP response body exceeded 16 MiB cap (" + hostKey + ")");
        [dataTask cancel];
    }
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didOpenWithProtocol:(NSString*)protocol
{
    (void)session;
    (void)protocol;
    std::shared_ptr<WsOpenWaiter> w;
    if (auto sharedCopy = self.shared) {
        std::lock_guard<std::mutex> lock(sharedCopy->mu);
        const void* key = (__bridge const void*)webSocketTask;
        if (auto it = sharedCopy->openWaiters.find(key); it != sharedCopy->openWaiters.end()) {
            w = it->second;
        }
    }
    if (w) {
        std::lock_guard<std::mutex> lock(w->mu);
        if (!w->done) {
            w->done = true;
            w->opened = true;
            w->cv.notify_all();
        }
    }
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
  didCloseWithCode:(NSURLSessionWebSocketCloseCode)closeCode
            reason:(NSData*)reason
{
    (void)session;
    std::shared_ptr<WsCloseSink> sink;
    if (auto sharedCopy = self.shared) {
        std::lock_guard<std::mutex> lock(sharedCopy->mu);
        const void* key = (__bridge const void*)webSocketTask;
        if (auto it = sharedCopy->closeSinks.find(key); it != sharedCopy->closeSinks.end()) {
            sink = it->second.lock();
        }
    }
    if (sink) {
        uint16_t code = 0;
        if (closeCode != NSURLSessionWebSocketCloseCodeInvalid && closeCode > 0 && closeCode <= 65535) {
            code = static_cast<uint16_t>(closeCode);
        }
        std::string reasonStr;
        if (reason && reason.length > 0) {
            reasonStr.assign(static_cast<const char*>(reason.bytes), static_cast<size_t>(reason.length));
        }
        sink->onPeerClose(code, std::move(reasonStr));
    }
}

- (void)URLSession:(NSURLSession*)session
              task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error
{
    (void)session;
    std::shared_ptr<HttpTaskState> httpSt;
    std::shared_ptr<WsOpenWaiter> wsWaiter;
    TlsRejectionInfo tlsRejection;
    bool hasTlsRejection = false;
    bool wsHasTlsRejection = false;
    std::shared_ptr<DelegateShared> sharedCopy = self.shared;

    if (sharedCopy) {
        std::lock_guard<std::mutex> lock(sharedCopy->mu);
        const void* key = (__bridge const void*)task;
        if (auto hit = sharedCopy->httpTasks.find(key); hit != sharedCopy->httpTasks.end()) {
            httpSt = std::move(hit->second);
            sharedCopy->httpTasks.erase(hit);
            if (httpSt) {
                if (auto rit = sharedCopy->lastTlsRejections.find(httpSt->hostKey);
                    rit != sharedCopy->lastTlsRejections.end()) {
                    tlsRejection = rit->second;
                    hasTlsRejection = true;
                }
            }
        }
        if (auto wit = sharedCopy->openWaiters.find(key); wit != sharedCopy->openWaiters.end()) {
            wsWaiter = wit->second;
            if (wsWaiter && sharedCopy->lastTlsRejections.find(wsWaiter->hostKey) != sharedCopy->lastTlsRejections.end()) {
                wsHasTlsRejection = true;
            }
        }
    }

    if (httpSt) {
        std::lock_guard<std::mutex> lock(httpSt->mu);
        if (httpSt->bodyTooLarge) {
            httpSt->resp.body.clear();
            httpSt->resp.tlsUntrusted = false;
            httpSt->resp.errorMessage = "HTTP response exceeded 16 MiB limit";
        } else if (error) {
            httpSt->resp.errorMessage = error.localizedDescription
                ? error.localizedDescription.UTF8String
                : "Network error";
            if (error.code == NSURLErrorServerCertificateUntrusted
                || (error.code == NSURLErrorCancelled && httpSt->secure)) {
                httpSt->resp.tlsUntrusted = true;
                httpSt->resp.tlsHostKey = httpSt->hostKey;
                if (hasTlsRejection) {
                    httpSt->resp.tlsFingerprint = tlsRejection.fingerprint;
                    httpSt->resp.tlsMismatch = tlsRejection.mismatch;
                }
            }
        }
        httpSt->done = true;
        httpSt->cv.notify_all();
    }

    if (wsWaiter) {
        std::lock_guard<std::mutex> lock(wsWaiter->mu);
        if (!wsWaiter->done) {
            wsWaiter->done = true;
            wsWaiter->opened = false;
            if (error && (error.code == NSURLErrorServerCertificateUntrusted
                          || (error.code == NSURLErrorCancelled && wsHasTlsRejection))) {
                wsWaiter->error = "TLS certificate not trusted";
            } else {
                wsWaiter->error = (error && error.localizedDescription)
                    ? error.localizedDescription.UTF8String
                    : "WebSocket connection failed";
            }
            wsWaiter->cv.notify_all();
        }
    }
}

@end

namespace omg {

namespace {

struct PendingWsOpen {
    std::mutex mu;
    NSURLSession* session = nil;
    NSURLSessionWebSocketTask* task = nil;
    std::shared_ptr<WsOpenWaiter> waiter;
    bool cancelled = false;

    void cancel()
    {
        NSURLSession* s = nil;
        NSURLSessionWebSocketTask* t = nil;
        std::shared_ptr<WsOpenWaiter> w;
        {
            std::lock_guard<std::mutex> lock(mu);
            if (cancelled) return;
            cancelled = true;
            t = task;
            s = session;
            w = waiter;
            task = nil;
            session = nil;
        }
        if (w) {
            {
                std::lock_guard<std::mutex> wlock(w->mu);
                if (!w->done) {
                    w->done = true;
                    w->opened = false;
                    w->error = "Connection cancelled";
                }
            }
            w->cv.notify_all();
        }
        @autoreleasepool {
            if (t) [t cancel];
            if (s) [s invalidateAndCancel];
        }
    }
};

// All mutable state lives inside a shared_ptr so async NSURLSession completion blocks
// NEVER dereference freed `this` after ~MacWebSocket().
class MacWebSocket final : public IWebSocket {
public:
    struct State final : public WsCloseSink {
        NSURLSession* session = nil;
        NSURLSessionWebSocketTask* task = nil;
        std::shared_ptr<DelegateShared> delegateShared;
        const void* taskKey = nullptr;
        std::string hostKey;

        std::atomic<bool> closed{false};
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::string> inbox;
        size_t inboxBytes = 0;
        WsCloseInfo closeInfo;

        void onPeerClose(uint16_t closeCode, std::string reason) override
        {
            std::lock_guard<std::mutex> lock(mu);
            if (closeCode != 0) {
                closeInfo.closeCode = closeCode;
                closeInfo.closedCleanly = (closeCode == 1000);
            }
            if (!reason.empty()) {
                closeInfo.closeReason = std::move(reason);
            }
        }
    };

    MacWebSocket(
        NSURLSession* session,
        NSURLSessionWebSocketTask* task,
        std::shared_ptr<DelegateShared> delegateShared,
        std::string hostKey)
        : state_(std::make_shared<State>())
    {
        state_->session = session;
        state_->task = task;
        state_->delegateShared = std::move(delegateShared);
        state_->taskKey = (__bridge const void*)task;
        state_->hostKey = std::move(hostKey);

        if (state_->delegateShared && state_->taskKey) {
            std::lock_guard<std::mutex> lock(state_->delegateShared->mu);
            state_->delegateShared->closeSinks[state_->taskKey] = state_;
        }
        scheduleReceive(state_);
    }

    ~MacWebSocket() override { close(); }

    bool sendText(std::string_view text) override
    {
        auto st = state_;
        if (!st || st->closed.load(std::memory_order_acquire)) return false;
        @autoreleasepool {
            NSString* str = toNSString(text);
            if (!str) return false;
            NSURLSessionWebSocketMessage* msg = [[NSURLSessionWebSocketMessage alloc] initWithString:str];

            struct SendOutcome {
                bool done = false;
                bool ok = false;
            };
            auto res = std::make_shared<SendOutcome>();

            [st->task sendMessage:msg completionHandler:^(NSError* err) {
                {
                    std::lock_guard<std::mutex> lock(st->mu);
                    res->done = true;
                    res->ok = (err == nil);
                }
                st->cv.notify_all();
            }];

            // Wait on st->cv so close() immediately wakes any blocked sendText() with 0 ms delay!
            std::unique_lock<std::mutex> lock(st->mu);
            const bool completed = st->cv.wait_for(lock, std::chrono::seconds(10), [&] {
                return res->done || st->closed.load(std::memory_order_acquire);
            });
            return completed && res->ok && !st->closed.load(std::memory_order_acquire);
        }
    }

    bool receiveText(std::string& outChunk, WsCloseInfo* outClose = nullptr) override
    {
        outChunk.clear();
        if (outClose) *outClose = WsCloseInfo{};

        auto st = state_;
        if (!st) return false;

        std::unique_lock<std::mutex> lock(st->mu);
        st->cv.wait(lock, [&] {
            return st->closed.load(std::memory_order_acquire) || !st->inbox.empty();
        });
        if (!st->inbox.empty()) {
            outChunk = std::move(st->inbox.front());
            st->inbox.pop_front();
            st->inboxBytes = (st->inboxBytes >= outChunk.size()) ? (st->inboxBytes - outChunk.size()) : 0;
            return true;
        }
        if (outClose) {
            *outClose = st->closeInfo;
        }
        return false;
    }

    void close() override
    {
        auto st = state_;
        if (!st) return;

        bool shouldClose = false;
        {
            std::lock_guard<std::mutex> lock(st->mu);
            if (!st->closed.exchange(true, std::memory_order_acq_rel)) {
                shouldClose = true;
                if (st->closeInfo.errorMessage.empty() && st->closeInfo.closeCode == 0) {
                    st->closeInfo.closedCleanly = true;
                    st->closeInfo.errorMessage = "Closed locally";
                }
            }
        }
        st->cv.notify_all();

        if (shouldClose) {
            if (st->delegateShared && st->taskKey) {
                std::lock_guard<std::mutex> dlock(st->delegateShared->mu);
                st->delegateShared->closeSinks.erase(st->taskKey);
            }
            @autoreleasepool {
                [st->task cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
                [st->session invalidateAndCancel];
            }
        }
    }

private:
    static void scheduleReceive(std::shared_ptr<State> st)
    {
        if (!st || st->closed.load(std::memory_order_acquire)) return;
        [st->task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
            if (error || !message) {
                WsCloseInfo logCopy;
                bool wasAlreadyClosed = false;
                {
                    std::lock_guard<std::mutex> lock(st->mu);
                    wasAlreadyClosed = st->closed.exchange(true, std::memory_order_acq_rel);

                    if (st->closeInfo.closeCode == 0) {
                        const NSURLSessionWebSocketCloseCode code = st->task.closeCode;
                        if (code != NSURLSessionWebSocketCloseCodeInvalid && code > 0 && code <= 65535) {
                            st->closeInfo.closeCode = static_cast<uint16_t>(code);
                            st->closeInfo.closedCleanly = (code == NSURLSessionWebSocketCloseCodeNormalClosure);
                        }
                    }
                    if (st->closeInfo.closeReason.empty()) {
                        NSData* reason = st->task.closeReason;
                        if (reason && reason.length > 0) {
                            st->closeInfo.closeReason.assign(
                                static_cast<const char*>(reason.bytes),
                                static_cast<size_t>(reason.length));
                        }
                    }
                    if (error && st->closeInfo.errorMessage.empty()) {
                        st->closeInfo.errorMessage = error.localizedDescription
                            ? error.localizedDescription.UTF8String
                            : "WebSocket closed";
                    }
                    logCopy = st->closeInfo;
                }
                st->cv.notify_all();

                if (!wasAlreadyClosed) {
                    const std::string logMsg = "WebSocket closed (" + st->hostKey + "): code="
                        + std::to_string(logCopy.closeCode)
                        + (logCopy.closeReason.empty() ? "" : (" reason=" + logCopy.closeReason))
                        + (logCopy.errorMessage.empty() ? "" : (" err=" + logCopy.errorMessage));
                    if (logCopy.closedCleanly) {
                        diagLog().info("ws", logMsg);
                    } else {
                        diagLog().warn("ws", logMsg);
                    }
                }
                return;
            }

            std::string chunk;
            if (message.type == NSURLSessionWebSocketMessageTypeString && message.string) {
                chunk = message.string.UTF8String;
            } else if (message.type == NSURLSessionWebSocketMessageTypeData && message.data) {
                chunk.assign(static_cast<const char*>(message.data.bytes), static_cast<size_t>(message.data.length));
            }

            if (!chunk.empty()) {
                bool overflow = false;
                {
                    std::lock_guard<std::mutex> lock(st->mu);
                    if (st->closed.load(std::memory_order_acquire)) return;
                    if (st->inbox.size() >= kMaxWsInboxMessages
                        || chunk.size() > kMaxWsInboxBytes
                        || st->inboxBytes > kMaxWsInboxBytes - chunk.size()) {
                        overflow = true;
                        st->closed.store(true, std::memory_order_release);
                        st->closeInfo.closedCleanly = false;
                        st->closeInfo.closeCode = 1009;
                        st->closeInfo.errorMessage = "WebSocket receive buffer limit exceeded";
                    } else {
                        st->inboxBytes += chunk.size();
                        st->inbox.push_back(std::move(chunk));
                    }
                }
                if (overflow) {
                    diagLog().error("ws", "WebSocket inbox exceeded 512 messages / 32 MiB cap (" + st->hostKey + ")");
                    st->cv.notify_all();
                    @autoreleasepool {
                        [st->task cancelWithCloseCode:NSURLSessionWebSocketCloseCodeMessageTooBig reason:nil];
                        [st->session invalidateAndCancel];
                    }
                    return;
                }
                st->cv.notify_one();
            }
            scheduleReceive(st);
        }];
    }

    std::shared_ptr<State> state_;
};

} // namespace

ParsedUrl parseHttpOrWsUrl(std::string_view url)
{
    ParsedUrl out;
    @autoreleasepool {
        NSString* ns = toNSString(url);
        NSURLComponents* comps = ns ? [NSURLComponents componentsWithString:ns] : nil;
        if (!comps || !comps.scheme || !comps.host) return out;

        out.scheme = toLowerAscii(comps.scheme.UTF8String);
        out.secure = (out.scheme == "https" || out.scheme == "wss");
        out.host = toLowerAscii(comps.host.UTF8String);
        out.port = comps.port ? static_cast<uint16_t>(comps.port.unsignedShortValue) : (out.secure ? 443 : 80);
        std::string pq = comps.percentEncodedPath ? comps.percentEncodedPath.UTF8String : "/";
        if (pq.empty()) pq = "/";
        if (comps.percentEncodedQuery && comps.percentEncodedQuery.length > 0) {
            pq += "?";
            pq += comps.percentEncodedQuery.UTF8String;
        }
        out.pathAndQuery = std::move(pq);
        out.hostKey = out.host + ":" + std::to_string(out.port);
        out.valid = !out.host.empty();
    }
    return out;
}

struct HttpClient::Impl {
    std::shared_ptr<DelegateShared> shared = std::make_shared<DelegateShared>();
    OmgSessionDelegate* delegate = nil;
    NSURLSession* session = nil;
    std::mutex pendingMu;
    std::vector<std::shared_ptr<PendingWsOpen>> pendingOpens;

    Impl()
    {
        delegate = [[OmgSessionDelegate alloc] init];
        delegate.shared = shared;
        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.TLSMinimumSupportedProtocolVersion = tls_protocol_version_TLSv12;
        cfg.HTTPAdditionalHeaders = @{
            @"User-Agent": [NSString stringWithFormat:@"OpenMobileGuac-Desktop/%s", OMG_DESKTOP_VERSION]
        };
        session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:nil];
    }

    ~Impl()
    {
        cancelAllPending();
        {
            std::lock_guard<std::mutex> lock(shared->mu);
            shared->store = nullptr;
            shared->trustPrompt = nullptr;
            shared->httpTasks.clear();
            shared->openWaiters.clear();
            shared->closeSinks.clear();
        }
        [session invalidateAndCancel];
        session = nil;
        delegate = nil;
    }

    void registerPending(const std::shared_ptr<PendingWsOpen>& p)
    {
        std::lock_guard<std::mutex> lock(pendingMu);
        pendingOpens.push_back(p);
    }

    void unregisterPending(const std::shared_ptr<PendingWsOpen>& p)
    {
        std::lock_guard<std::mutex> lock(pendingMu);
        pendingOpens.erase(
            std::remove(pendingOpens.begin(), pendingOpens.end(), p),
            pendingOpens.end());
    }

    void cancelAllPending()
    {
        std::vector<std::shared_ptr<PendingWsOpen>> snapshot;
        {
            std::lock_guard<std::mutex> lock(pendingMu);
            snapshot = pendingOpens;
        }
        for (const auto& p : snapshot) {
            if (p) p->cancel();
        }
    }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;

void HttpClient::cancelPendingWebSockets()
{
    if (!impl_) return;
    diagLog().info("ws", "Cancelling pending macOS WebSocket handshakes");
    impl_->cancelAllPending();
}

HttpResponse HttpClient::request(
    std::string_view method,
    std::string_view url,
    std::string_view body,
    std::string_view contentType,
    std::string_view guacToken,
    int timeoutMs)
{
    const ParsedUrl pu = parseHttpOrWsUrl(url);
    if (!pu.valid) {
        HttpResponse r;
        r.errorMessage = "Invalid URL";
        return r;
    }

    {
        std::lock_guard<std::mutex> lock(impl_->shared->mu);
        impl_->shared->store = store_;
        impl_->shared->trustPrompt = trustPrompt_;
    }

    auto st = std::make_shared<HttpTaskState>();
    st->secure = pu.secure;
    st->hostKey = pu.hostKey;

    @autoreleasepool {
        NSString* urlStr = toNSString(url);
        NSURL* nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl) {
            HttpResponse r;
            r.errorMessage = "Invalid URL";
            return r;
        }

        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
        req.HTTPMethod = toNSString(method);
        req.timeoutInterval = static_cast<NSTimeInterval>(timeoutMs) / 1000.0;

        const std::string cleanCt = sanitizeHeaderValue(contentType);
        const std::string cleanTok = sanitizeHeaderValue(guacToken);
        if (!cleanCt.empty()) {
            [req setValue:toNSString(cleanCt) forHTTPHeaderField:@"Content-Type"];
        }
        if (!cleanTok.empty()) {
            [req setValue:toNSString(cleanTok) forHTTPHeaderField:@"Guacamole-Token"];
        }
        if (!body.empty()) {
            req.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
        }

        // Use delegate-driven dataTaskWithRequest (without completionHandler) so
        // didReceiveResponse/didReceiveData enforce the streaming 16 MiB body cap.
        NSURLSessionDataTask* task = [impl_->session dataTaskWithRequest:req];
        const void* taskKey = (__bridge const void*)task;
        {
            std::lock_guard<std::mutex> lock(impl_->shared->mu);
            impl_->shared->httpTasks[taskKey] = st;
        }
        [task resume];

        // Wait cleanly while pausing timeout clock if user is answering an interactive TLS trust prompt
        int elapsedMs = 0;
        const int maxWaitMs = timeoutMs + 3000;
        std::unique_lock<std::mutex> lock(st->mu);
        while (!st->done && elapsedMs < maxWaitMs) {
            st->cv.wait_for(lock, std::chrono::milliseconds(50));
            if (impl_->shared->activeTlsPrompts.load(std::memory_order_acquire) == 0) {
                elapsedMs += 50;
            }
        }
        if (!st->done) {
            lock.unlock();
            {
                std::lock_guard<std::mutex> slock(impl_->shared->mu);
                impl_->shared->httpTasks.erase(taskKey);
            }
            [task cancel];
            HttpResponse r;
            r.errorMessage = "Request timed out";
            diagLog().warn(
                "http",
                std::string(method) + " " + pu.hostKey + stripQueryForLog(pu.pathAndQuery)
                    + " timed out");
            return r;
        }
        HttpResponse out = std::move(st->resp);
        if (!out.errorMessage.empty()) {
            diagLog().warn(
                "http",
                std::string(method) + " " + pu.hostKey + stripQueryForLog(pu.pathAndQuery)
                    + " failed: " + out.errorMessage);
        }
        return out;
    }
}

std::unique_ptr<IWebSocket> HttpClient::openWebSocket(
    std::string_view wsUrl,
    std::string_view subprotocol,
    int timeoutMs,
    std::string& outError,
    std::shared_ptr<std::atomic<bool>> cancelFlag)
{
    outError.clear();
    const ParsedUrl pu = parseHttpOrWsUrl(wsUrl);
    if (!pu.valid) {
        outError = "Invalid WebSocket URL";
        return nullptr;
    }

    auto isCancelled = [&]() -> bool {
        return cancelFlag && cancelFlag->load(std::memory_order_acquire);
    };

    if (isCancelled()) {
        outError = "Connection cancelled";
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(impl_->shared->mu);
        impl_->shared->store = store_;
        impl_->shared->trustPrompt = trustPrompt_;
    }

    diagLog().info("ws", "Opening macOS WebSocket to " + pu.hostKey + stripQueryForLog(pu.pathAndQuery));

    @autoreleasepool {
        NSString* urlStr = toNSString(wsUrl);
        NSURL* nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl) {
            outError = "Invalid WebSocket URL";
            return nullptr;
        }

        auto waiter = std::make_shared<WsOpenWaiter>();
        waiter->hostKey = pu.hostKey;
        OmgSessionDelegate* wsDelegate = [[OmgSessionDelegate alloc] init];
        wsDelegate.shared = impl_->shared;

        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.TLSMinimumSupportedProtocolVersion = tls_protocol_version_TLSv12;
        cfg.HTTPAdditionalHeaders = @{
            @"User-Agent": [NSString stringWithFormat:@"OpenMobileGuac-Desktop/%s", OMG_DESKTOP_VERSION]
        };
        NSURLSession* wsSession = [NSURLSession sessionWithConfiguration:cfg delegate:wsDelegate delegateQueue:nil];

        // Use Apple's official subprotocol API instead of manually setting Sec-WebSocket-Protocol.
        const std::string cleanSub = sanitizeHeaderValue(subprotocol);
        NSURLSessionWebSocketTask* task = nil;
        if (!cleanSub.empty()) {
            NSString* subNs = toNSString(cleanSub);
            task = [wsSession webSocketTaskWithURL:nsUrl protocols:(subNs ? @[subNs] : @[])];
        } else {
            task = [wsSession webSocketTaskWithURL:nsUrl];
        }
        task.maximumMessageSize = 16 * 1024 * 1024;

        const void* taskKey = (__bridge const void*)task;
        {
            std::lock_guard<std::mutex> lock(impl_->shared->mu);
            impl_->shared->openWaiters[taskKey] = waiter;
        }

        auto pending = std::make_shared<PendingWsOpen>();
        {
            std::lock_guard<std::mutex> plock(pending->mu);
            pending->session = wsSession;
            pending->task = task;
            pending->waiter = waiter;
        }
        impl_->registerPending(pending);

        struct OpenCleanup {
            HttpClient::Impl* impl;
            std::shared_ptr<PendingWsOpen> pending;
            const void* taskKey;
            ~OpenCleanup()
            {
                impl->unregisterPending(pending);
                std::lock_guard<std::mutex> lock(impl->shared->mu);
                impl->shared->openWaiters.erase(taskKey);
            }
        } cleanup{impl_.get(), pending, taskKey};

        if (isCancelled()) {
            pending->cancel();
            outError = "Connection cancelled";
            return nullptr;
        }

        [task resume];

        int elapsedMs = 0;
        std::unique_lock<std::mutex> lock(waiter->mu);
        while (!waiter->done && elapsedMs < timeoutMs) {
            if (isCancelled()) {
                lock.unlock();
                pending->cancel();
                lock.lock();
                break;
            }
            waiter->cv.wait_for(lock, std::chrono::milliseconds(25));
            if (impl_->shared->activeTlsPrompts.load(std::memory_order_acquire) == 0) {
                elapsedMs += 25;
            }
        }

        const bool opened = waiter->done && waiter->opened;
        const std::string waiterErr = waiter->done ? waiter->error : std::string("WebSocket connection timed out");
        lock.unlock();

        bool handoffCancelled = false;
        if (opened && !isCancelled()) {
            std::lock_guard<std::mutex> plock(pending->mu);
            handoffCancelled = pending->cancelled;
            if (!handoffCancelled) {
                // Transfer ownership cleanly to MacWebSocket so cancelPendingWebSockets() won't cancel it
                pending->task = nil;
                pending->session = nil;
            }
        }

        if (!opened || isCancelled() || handoffCancelled) {
            if (isCancelled() || handoffCancelled) {
                outError = "Connection cancelled";
                diagLog().info("ws", "WebSocket handshake cancelled (" + pu.hostKey + ")");
            } else {
                outError = waiterErr;
                diagLog().error("ws", "WebSocket open failed (" + pu.hostKey + "): " + outError);
            }
            pending->cancel();
            return nullptr;
        }

        diagLog().info("ws", "macOS WebSocket connected to " + pu.hostKey);
        return std::make_unique<MacWebSocket>(wsSession, task, impl_->shared, pu.hostKey);
    }
}

} // namespace omg
