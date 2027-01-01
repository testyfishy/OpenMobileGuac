#include "net/HttpClient.h"

#include "core/Crypto.h"
#include "core/Utf8.h"

#import <Foundation/Foundation.h>
#include <Security/Security.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>

namespace {

struct DelegateShared {
    std::mutex mu;
    omg::ConfigStore* store = nullptr;
    omg::TlsTrustPromptFn trustPrompt;
    std::atomic<bool> inTlsPrompt{false};
};

struct WsOpenWaiter {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool opened = false;
    std::string error;
};

} // namespace

@interface OmgSessionDelegate : NSObject <NSURLSessionDelegate, NSURLSessionWebSocketDelegate>
@property (nonatomic, assign) std::shared_ptr<DelegateShared> shared;
@property (nonatomic, assign) std::shared_ptr<WsOpenWaiter> openWaiter;
@end

@implementation OmgSessionDelegate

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
    if (self.shared) {
        std::lock_guard<std::mutex> lock(self.shared->mu);
        store = self.shared->store;
        prompt = self.shared->trustPrompt;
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

    bool accepted = false;
    if (!fp.empty() && prompt) {
        if (self.shared) self.shared->inTlsPrompt.store(true);
        accepted = prompt(hostKey, fp, hasExistingPin);
        if (self.shared) self.shared->inTlsPrompt.store(false);
        if (accepted && store) {
            store->trustTlsPin(hostKey, fp);
            const std::string ap = store->activePath();
            if (!ap.empty()) store->save(ap);
        }
    }

    if (accepted) {
        completionHandler(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
    } else {
        completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
    }
}

- (void)URLSession:(NSURLSession*)session
     webSocketTask:(NSURLSessionWebSocketTask*)webSocketTask
    didOpenWithProtocol:(NSString*)protocol
{
    (void)session;
    (void)webSocketTask;
    (void)protocol;
    if (auto w = self.openWaiter) {
        std::lock_guard<std::mutex> lock(w->mu);
        if (!w->done) {
            w->done = true;
            w->opened = true;
            w->cv.notify_all();
        }
    }
}

- (void)URLSession:(NSURLSession*)session
              task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error
{
    (void)session;
    (void)task;
    if (auto w = self.openWaiter) {
        std::lock_guard<std::mutex> lock(w->mu);
        if (!w->done) {
            w->done = true;
            w->opened = false;
            w->error = (error && error.localizedDescription)
                ? error.localizedDescription.UTF8String
                : "WebSocket connection failed";
            w->cv.notify_all();
        }
    }
}

@end

namespace omg {

namespace {

// All mutable state lives inside a shared_ptr so async NSURLSession completion blocks
// NEVER dereference freed `this` after ~MacWebSocket().
class MacWebSocket final : public IWebSocket {
public:
    struct State {
        NSURLSession* session = nil;
        NSURLSessionWebSocketTask* task = nil;
        std::atomic<bool> closed{false};
        std::mutex mu;
        std::condition_variable cv;
        std::deque<std::string> inbox;
    };

    MacWebSocket(NSURLSession* session, NSURLSessionWebSocketTask* task)
        : state_(std::make_shared<State>())
    {
        state_->session = session;
        state_->task = task;
        scheduleReceive(state_);
    }

    ~MacWebSocket() override { close(); }

    bool sendText(std::string_view text) override
    {
        auto st = state_;
        if (!st || st->closed.load()) return false;
        @autoreleasepool {
            NSString* str = [[NSString alloc] initWithBytes:text.data()
                                                     length:text.size()
                                                   encoding:NSUTF8StringEncoding];
            if (!str) return false;
            NSURLSessionWebSocketMessage* msg = [[NSURLSessionWebSocketMessage alloc] initWithString:str];

            struct SendResult {
                std::mutex mu;
                std::condition_variable cv;
                bool done = false;
                bool ok = false;
            };
            auto res = std::make_shared<SendResult>();
            [st->task sendMessage:msg completionHandler:^(NSError* err) {
                std::lock_guard<std::mutex> lock(res->mu);
                res->done = true;
                res->ok = (err == nil);
                res->cv.notify_all();
            }];

            std::unique_lock<std::mutex> lock(res->mu);
            const bool completed = res->cv.wait_for(lock, std::chrono::seconds(10), [&] {
                return res->done || st->closed.load();
            });
            return completed && res->ok && !st->closed.load();
        }
    }

    bool receiveText(std::string& outChunk) override
    {
        auto st = state_;
        if (!st) return false;
        std::unique_lock<std::mutex> lock(st->mu);
        st->cv.wait(lock, [&] { return st->closed.load() || !st->inbox.empty(); });
        if (st->inbox.empty()) return false;
        outChunk = std::move(st->inbox.front());
        st->inbox.pop_front();
        return true;
    }

    void close() override
    {
        auto st = state_;
        if (!st) return;
        if (!st->closed.exchange(true)) {
            @autoreleasepool {
                [st->task cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
                [st->session invalidateAndCancel];
            }
            st->cv.notify_all();
        }
    }

private:
    static void scheduleReceive(std::shared_ptr<State> st)
    {
        if (!st || st->closed.load()) return;
        [st->task receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
            if (error || !message) {
                st->closed.store(true);
                st->cv.notify_all();
                return;
            }
            std::string chunk;
            if (message.type == NSURLSessionWebSocketMessageTypeString && message.string) {
                chunk = message.string.UTF8String;
            } else if (message.type == NSURLSessionWebSocketMessageTypeData && message.data) {
                chunk.assign(static_cast<const char*>(message.data.bytes), message.data.length);
            }
            if (!chunk.empty()) {
                {
                    std::lock_guard<std::mutex> lock(st->mu);
                    st->inbox.push_back(std::move(chunk));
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
        NSString* ns = [[NSString alloc] initWithBytes:url.data() length:url.size() encoding:NSUTF8StringEncoding];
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

    Impl()
    {
        delegate = [[OmgSessionDelegate alloc] init];
        delegate.shared = shared;
        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.HTTPAdditionalHeaders = @{
            @"User-Agent": [NSString stringWithFormat:@"OpenMobileGuac-Desktop/%s", OMG_DESKTOP_VERSION]
        };
        session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:nil];
    }

    ~Impl()
    {
        {
            std::lock_guard<std::mutex> lock(shared->mu);
            shared->store = nullptr;
            shared->trustPrompt = nullptr;
        }
        [session invalidateAndCancel];
        session = nil;
        delegate = nil;
    }
};

HttpClient::HttpClient() : impl_(std::make_unique<Impl>()) {}
HttpClient::~HttpClient() = default;

HttpResponse HttpClient::request(
    std::string_view method,
    std::string_view url,
    std::string_view body,
    std::string_view contentType,
    std::string_view guacToken,
    int timeoutMs)
{
    {
        std::lock_guard<std::mutex> lock(impl_->shared->mu);
        impl_->shared->store = store_;
        impl_->shared->trustPrompt = trustPrompt_;
    }

    struct ReqState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        HttpResponse resp;
    };
    auto st = std::make_shared<ReqState>();

    @autoreleasepool {
        NSString* urlStr = [[NSString alloc] initWithBytes:url.data() length:url.size() encoding:NSUTF8StringEncoding];
        NSURL* nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl) {
            HttpResponse r;
            r.errorMessage = "Invalid URL";
            return r;
        }

        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
        req.HTTPMethod = [[NSString alloc] initWithBytes:method.data() length:method.size() encoding:NSUTF8StringEncoding];
        req.timeoutInterval = static_cast<NSTimeInterval>(timeoutMs) / 1000.0;
        if (!contentType.empty()) {
            [req setValue:[[NSString alloc] initWithBytes:contentType.data() length:contentType.size() encoding:NSUTF8StringEncoding]
       forHTTPHeaderField:@"Content-Type"];
        }
        if (!guacToken.empty()) {
            [req setValue:[[NSString alloc] initWithBytes:guacToken.data() length:guacToken.size() encoding:NSUTF8StringEncoding]
       forHTTPHeaderField:@"Guacamole-Token"];
        }
        if (!body.empty()) {
            req.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
        }

        NSURLSessionDataTask* task = [impl_->session dataTaskWithRequest:req
            completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
                HttpResponse out;
                if (error) {
                    out.errorMessage = error.localizedDescription ? error.localizedDescription.UTF8String : "Network error";
                    if (error.code == NSURLErrorServerCertificateUntrusted
                        || error.code == NSURLErrorCancelled) {
                        out.tlsUntrusted = true;
                    }
                } else {
                    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
                        out.statusCode = static_cast<int>([(NSHTTPURLResponse*)response statusCode]);
                    }
                    if (data && data.length > 0) {
                        out.body.assign(static_cast<const char*>(data.bytes), data.length);
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(st->mu);
                    st->resp = std::move(out);
                    st->done = true;
                }
                st->cv.notify_all();
            }];
        [task resume];

        // Wait cleanly while pausing timeout clock if user is answering an interactive TLS trust prompt
        int elapsedMs = 0;
        const int maxWaitMs = timeoutMs + 3000;
        std::unique_lock<std::mutex> lock(st->mu);
        while (!st->done && elapsedMs < maxWaitMs) {
            st->cv.wait_for(lock, std::chrono::milliseconds(100));
            if (!impl_->shared->inTlsPrompt.load()) {
                elapsedMs += 100;
            }
        }
        if (!st->done) {
            [task cancel];
            HttpResponse r;
            r.errorMessage = "Request timed out";
            return r;
        }
        return std::move(st->resp);
    }
}

std::unique_ptr<IWebSocket> HttpClient::openWebSocket(
    std::string_view wsUrl,
    std::string_view subprotocol,
    int timeoutMs,
    std::string& outError)
{
    {
        std::lock_guard<std::mutex> lock(impl_->shared->mu);
        impl_->shared->store = store_;
        impl_->shared->trustPrompt = trustPrompt_;
    }

    @autoreleasepool {
        NSString* urlStr = [[NSString alloc] initWithBytes:wsUrl.data() length:wsUrl.size() encoding:NSUTF8StringEncoding];
        NSURL* nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl) {
            outError = "Invalid WebSocket URL";
            return nullptr;
        }

        auto waiter = std::make_shared<WsOpenWaiter>();
        OmgSessionDelegate* wsDelegate = [[OmgSessionDelegate alloc] init];
        wsDelegate.shared = impl_->shared;
        wsDelegate.openWaiter = waiter;

        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        NSURLSession* wsSession = [NSURLSession sessionWithConfiguration:cfg delegate:wsDelegate delegateQueue:nil];

        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
        if (!subprotocol.empty()) {
            [req setValue:[[NSString alloc] initWithBytes:subprotocol.data() length:subprotocol.size() encoding:NSUTF8StringEncoding]
       forHTTPHeaderField:@"Sec-WebSocket-Protocol"];
        }

        NSURLSessionWebSocketTask* task = [wsSession webSocketTaskWithRequest:req];
        task.maximumMessageSize = 16 * 1024 * 1024;
        [task resume];

        int elapsedMs = 0;
        std::unique_lock<std::mutex> lock(waiter->mu);
        while (!waiter->done && elapsedMs < timeoutMs) {
            waiter->cv.wait_for(lock, std::chrono::milliseconds(100));
            if (!impl_->shared->inTlsPrompt.load()) {
                elapsedMs += 100;
            }
        }
        if (!waiter->done || !waiter->opened) {
            outError = waiter->done ? waiter->error : "WebSocket connection timed out";
            [task cancel];
            [wsSession invalidateAndCancel];
            return nullptr;
        }

        wsDelegate.openWaiter = nullptr;
        return std::make_unique<MacWebSocket>(wsSession, task);
    }
}

} // namespace omg
