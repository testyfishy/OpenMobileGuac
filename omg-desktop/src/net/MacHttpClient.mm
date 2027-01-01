#include "net/HttpClient.h"

#include "core/Crypto.h"
#include "core/Utf8.h"

#import <Foundation/Foundation.h>
#include <Security/Security.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>

@interface OmgTlsDelegate : NSObject <NSURLSessionDelegate>
@property (nonatomic, assign) omg::ConfigStore* store;
@property (nonatomic, assign) omg::TlsTrustPromptFn* trustPrompt;
@end

@implementation OmgTlsDelegate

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
    if (SecTrustEvaluateWithError(trust, nil)) {
        completionHandler(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
        return;
    }

    // Extract leaf certificate SHA-256 fingerprint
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

    bool ok = false;
    bool mismatch = false;
    if (!fp.empty() && self.store) {
        const auto st = self.store->checkTlsPin(hostKey, fp);
        if (st == omg::ConfigStore::PinStatus::Match) {
            ok = true;
        } else if (st == omg::ConfigStore::PinStatus::Mismatch) {
            mismatch = true;
        }
    }
    if (!ok && !fp.empty() && self.trustPrompt && *self.trustPrompt) {
        if ((*self.trustPrompt)(hostKey, fp, mismatch)) {
            if (self.store) {
                self.store->trustTlsPin(hostKey, fp);
                if (!self.store->activePath().empty()) {
                    self.store->save(self.store->activePath());
                }
            }
            ok = true;
        }
    }

    if (ok) {
        completionHandler(NSURLSessionAuthChallengeUseCredential, [NSURLCredential credentialForTrust:trust]);
    } else {
        completionHandler(NSURLSessionAuthChallengeCancelAuthenticationChallenge, nil);
    }
}

@end

namespace omg {

namespace {

class MacWebSocket final : public IWebSocket {
public:
    explicit MacWebSocket(NSURLSessionWebSocketTask* task) : task_(task)
    {
        scheduleReceive();
    }

    ~MacWebSocket() override { close(); }

    bool sendText(std::string_view text) override
    {
        if (closed_.load()) return false;
        @autoreleasepool {
            NSString* str = [[NSString alloc] initWithBytes:text.data()
                                                     length:text.size()
                                                   encoding:NSUTF8StringEncoding];
            if (!str) return false;
            NSURLSessionWebSocketMessage* msg = [[NSURLSessionWebSocketMessage alloc] initWithString:str];
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block bool ok = true;
            [task_ sendMessage:msg completionHandler:^(NSError* err) {
                if (err) ok = false;
                dispatch_semaphore_signal(sem);
            }];
            dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 10LL * NSEC_PER_SEC));
            return ok && !closed_.load();
        }
    }

    bool receiveText(std::string& outChunk) override
    {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&] { return closed_.load() || !inbox_.empty(); });
        if (inbox_.empty()) return false;
        outChunk = std::move(inbox_.front());
        inbox_.pop_front();
        return true;
    }

    void close() override
    {
        if (!closed_.exchange(true)) {
            @autoreleasepool {
                [task_ cancelWithCloseCode:NSURLSessionWebSocketCloseCodeNormalClosure reason:nil];
            }
            cv_.notify_all();
        }
    }

private:
    void scheduleReceive()
    {
        if (closed_.load()) return;
        [task_ receiveMessageWithCompletionHandler:^(NSURLSessionWebSocketMessage* message, NSError* error) {
            if (error || !message) {
                this->closed_.store(true);
                this->cv_.notify_all();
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
                    std::lock_guard<std::mutex> lock(this->mu_);
                    this->inbox_.push_back(std::move(chunk));
                }
                this->cv_.notify_one();
            }
            this->scheduleReceive();
        }];
    }

    NSURLSessionWebSocketTask* task_ = nil;
    std::atomic<bool> closed_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> inbox_;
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
    OmgTlsDelegate* delegate = nil;
    NSURLSession* session = nil;

    Impl()
    {
        delegate = [[OmgTlsDelegate alloc] init];
        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.HTTPAdditionalHeaders = @{
            @"User-Agent": [NSString stringWithFormat:@"OpenMobileGuac-Desktop/%s", OMG_DESKTOP_VERSION]
        };
        session = [NSURLSession sessionWithConfiguration:cfg delegate:delegate delegateQueue:nil];
    }

    ~Impl()
    {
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
    HttpResponse res;
    impl_->delegate.store = store_;
    impl_->delegate.trustPrompt = &trustPrompt_;

    @autoreleasepool {
        NSString* urlStr = [[NSString alloc] initWithBytes:url.data() length:url.size() encoding:NSUTF8StringEncoding];
        NSURL* nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl) {
            res.errorMessage = "Invalid URL";
            return res;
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

        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block HttpResponse out;
        NSURLSessionDataTask* task = [impl_->session dataTaskWithRequest:req
            completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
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
                dispatch_semaphore_signal(sem);
            }];
        [task resume];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeoutMs + 2000) * NSEC_PER_MSEC));
        res = std::move(out);
    }
    return res;
}

std::unique_ptr<IWebSocket> HttpClient::openWebSocket(
    std::string_view wsUrl,
    std::string_view subprotocol,
    int,
    std::string& outError)
{
    impl_->delegate.store = store_;
    impl_->delegate.trustPrompt = &trustPrompt_;

    @autoreleasepool {
        NSString* urlStr = [[NSString alloc] initWithBytes:wsUrl.data() length:wsUrl.size() encoding:NSUTF8StringEncoding];
        NSURL* nsUrl = urlStr ? [NSURL URLWithString:urlStr] : nil;
        if (!nsUrl) {
            outError = "Invalid WebSocket URL";
            return nullptr;
        }
        NSMutableURLRequest* req = [NSMutableURLRequest requestWithURL:nsUrl];
        if (!subprotocol.empty()) {
            [req setValue:[[NSString alloc] initWithBytes:subprotocol.data() length:subprotocol.size() encoding:NSUTF8StringEncoding]
       forHTTPHeaderField:@"Sec-WebSocket-Protocol"];
        }
        NSURLSessionWebSocketTask* task = [impl_->session webSocketTaskWithRequest:req];
        task.maximumMessageSize = 16 * 1024 * 1024;
        [task resume];
        return std::make_unique<MacWebSocket>(task);
    }
}

} // namespace omg
