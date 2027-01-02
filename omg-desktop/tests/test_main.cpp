#include "core/ConfigStore.h"
#include "core/CredentialPrompt.h"
#include "core/Crypto.h"
#include "core/DiagnosticLog.h"
#include "core/GuacStatus.h"
#include "core/Json.h"
#include "core/Keysyms.h"
#include "core/SecureString.h"
#include "core/SyncGovernor.h"
#include "core/Utf8.h"
#include "core/ZlibInflate.h"
#include "net/GuacApi.h"
#include "net/GuacParser.h"
#include "net/GuacSession.h"
#include "net/RfbClient.h"
#include "render/Framebuffer.h"
#include "ui/RemoteSession.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

int gPassed = 0;
int gFailed = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);             \
            ++gFailed;                                                                         \
            return;                                                                            \
        }                                                                                      \
    } while (0)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        if (!((a) == (b))) {                                                                   \
            std::fprintf(stderr, "FAIL [%s:%d]: %s == %s\n", __FILE__, __LINE__, #a, #b);      \
            ++gFailed;                                                                         \
            return;                                                                            \
        }                                                                                      \
    } while (0)

#ifdef __APPLE__
bool isHeadlessMacCi() noexcept
{
    return std::getenv("CI") != nullptr || std::getenv("GITHUB_ACTIONS") != nullptr;
}
#endif

void runTest(const char* name, void (*fn)())
{
    const int prevFailed = gFailed;
    fn();
    if (gFailed == prevFailed) {
        ++gPassed;
        std::printf("PASS  %s\n", name);
    } else {
        std::printf("FAIL  %s\n", name);
    }
}

void testJsonRoundTripAndSecurity()
{
    const char* raw = R"({"str":"hello\n\"world\"","num":42,"neg":-3.5,"ok":true,"arr":[1,null,"🚀"]})";
    auto parsed = omg::parseJson(raw);
    EXPECT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->isObject());
    EXPECT_EQ(parsed->getString("str"), std::string("hello\n\"world\""));
    EXPECT_EQ(parsed->getInt("num"), 42);
    EXPECT_TRUE(parsed->getBool("ok"));
    const auto* arr = parsed->find("arr");
    EXPECT_TRUE(arr != nullptr && arr->isArray() && arr->asArray().size() == 3);
    EXPECT_EQ(arr->asArray()[2].asString(), std::string("🚀"));

    const std::string out = omg::serializeJson(*parsed, false);
    auto reparsed = omg::parseJson(out);
    EXPECT_TRUE(reparsed.has_value());
    EXPECT_EQ(reparsed->getString("str"), std::string("hello\n\"world\""));
    EXPECT_TRUE(!omg::parseJson("{invalid").has_value());
    // Reject unpaired low UTF-16 surrogate
    EXPECT_TRUE(!omg::parseJson("\"\\uDC00\"").has_value());
}

void testBase64AndUtf8()
{
    const std::string input = "OpenMobileGuac Desktop ARM64 + x64 + x86 + macOS!";
    const std::string b64 = omg::base64Encode(input);
    const auto dec = omg::base64Decode(b64);
    const std::string roundTrip(reinterpret_cast<const char*>(dec.data()), dec.size());
    EXPECT_EQ(roundTrip, input);
    EXPECT_EQ(omg::utf8CodePointLength("hi🚀"), static_cast<size_t>(3));
}

void testCryptoSha256SecretsAndVncDes()
{
    // SHA-256 of "abc"
    const std::string fp = omg::sha256ColonHex(reinterpret_cast<const uint8_t*>("abc"), 3);
    EXPECT_EQ(
        fp,
        std::string("BA:78:16:BF:8F:01:CF:EA:41:41:40:DE:5D:AE:22:23:"
                    "B0:03:61:A3:96:17:7A:9C:B4:10:FF:61:F2:00:15:AD"));

    // OS-protected secret round-trip (DPAPI on Windows, Keychain-backed AES+HMAC on macOS)
    auto enc = omg::protectSecretToBase64("super-secret-password!");
#ifdef __APPLE__
    if (!enc.has_value() && isHeadlessMacCi()) {
        std::printf("NOTE  macOS Keychain unavailable in headless CI; skipping protectSecretToBase64 round-trip\n");
    } else {
        EXPECT_TRUE(enc.has_value() && !enc->empty());
        auto dec = omg::unprotectSecretFromBase64(*enc);
        EXPECT_TRUE(dec.has_value());
        EXPECT_EQ(*dec, std::string("super-secret-password!"));
    }
#else
    EXPECT_TRUE(enc.has_value() && !enc->empty());
    auto dec = omg::unprotectSecretFromBase64(*enc);
    EXPECT_TRUE(dec.has_value());
    EXPECT_EQ(*dec, std::string("super-secret-password!"));
#endif

    // RFC 6143 VNC Auth DES: password "password" with all-zero challenge
    // Reversed key bytes for "password" -> standard DES-ECB encryption
    std::array<uint8_t, 16> challenge{
        0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
        0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10,
    };
    const auto r1 = omg::vncDesEncryptChallenge(challenge, "secret");
    const auto r2 = omg::vncDesEncryptChallenge(challenge, "secret");
    const auto r3 = omg::vncDesEncryptChallenge(challenge, "secret2");
    // Passwords > 8 chars truncate to 8 chars per RFC 6143 §7.2.2
    const auto r8a = omg::vncDesEncryptChallenge(challenge, "12345678");
    const auto r8b = omg::vncDesEncryptChallenge(challenge, "12345678extra");
    EXPECT_TRUE(r1 == r2);
    EXPECT_TRUE(r1 != r3);
    EXPECT_TRUE(r8a == r8b);
}

void testZlibInflateAndHardening()
{
    const std::string msg = "Hello persistent zlib sliding window for RFB Tight and ZRLE!";
    const auto compressed = omg::deflateStoredZlib(
        reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
    omg::ZlibInflater inf;
    std::vector<uint8_t> out;
    EXPECT_TRUE(inf.inflate(compressed.data(), compressed.size(), out));
    const std::string got(reinterpret_cast<const char*>(out.data()), out.size());
    EXPECT_EQ(got, msg);

    // Post-bfinal non-empty chunk must fail rather than silently returning 0 bytes
    std::vector<uint8_t> extraOut;
    EXPECT_TRUE(!inf.inflate(compressed.data(), compressed.size(), extraOut));

    // Fixed Huffman compressed "AAAA" (exact zlib.compress(b"AAAA") output)
    const uint8_t fixedZlib[] = {0x78, 0x9C, 0x73, 0x74, 0x74, 0x74, 0x04, 0x00, 0x02, 0x8E, 0x01, 0x05};
    omg::ZlibInflater inf2;
    std::vector<uint8_t> out2;
    EXPECT_TRUE(inf2.inflate(fixedZlib, sizeof(fixedZlib), out2));
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(out2.data()), out2.size()), std::string("AAAA"));
}

void testGuacParserStreamingAndLimits()
{
    omg::GuacParser parser;
    std::vector<omg::GuacInstruction> received;
    bool errSeen = false;
    parser.onInstruction = [&](omg::GuacInstruction&& ins) { received.push_back(std::move(ins)); };
    parser.onError = [&](const std::string&) { errSeen = true; };

    const std::string wire =
        omg::serializeGuacInstruction("size", {"0", "1920", "1080"})
        + omg::serializeGuacInstruction("name", {"Workstation 🚀"});

    for (char c : wire) {
        parser.receive(std::string_view(&c, 1));
    }
    EXPECT_TRUE(!errSeen);
    EXPECT_EQ(received.size(), static_cast<size_t>(2));
    EXPECT_EQ(received[0].opcode, std::string("size"));
    EXPECT_EQ(received[0].args.size(), static_cast<size_t>(3));
    EXPECT_EQ(received[0].args[1], std::string("1920"));
    EXPECT_EQ(received[1].opcode, std::string("name"));
    EXPECT_EQ(received[1].args[0], std::string("Workstation 🚀"));
}

void testGuacUrlNormalization()
{
    EXPECT_EQ(
        omg::normalizeGuacBaseUrl("home.example.ts.net:8459"),
        std::string("https://home.example.ts.net:8459/"));
    EXPECT_EQ(
        omg::normalizeGuacBaseUrl("https://host.local/guacamole/index.html"),
        std::string("https://host.local/guacamole/"));

    const auto cands = omg::guacProbeCandidates("home.example.ts.net:8459");
    EXPECT_EQ(cands.size(), static_cast<size_t>(2));
    EXPECT_EQ(cands[0], std::string("https://home.example.ts.net:8459/guacamole/"));
    EXPECT_EQ(cands[1], std::string("https://home.example.ts.net:8459/"));
    for (const std::string& cand : cands) {
        EXPECT_TRUE(cand.rfind("https://", 0) == 0);
        EXPECT_TRUE(cand.rfind("http://", 0) != 0);
    }

    // Explicit http:// preserves user-requested scheme; schemeless IP still probes only https://
    const auto ipCands = omg::guacProbeCandidates("192.168.1.50:8080");
    EXPECT_EQ(ipCands.size(), static_cast<size_t>(2));
    for (const std::string& cand : ipCands) {
        EXPECT_TRUE(cand.rfind("https://", 0) == 0);
    }
    const auto explicitHttp = omg::guacProbeCandidates("http://192.168.1.50:8080");
    EXPECT_EQ(explicitHttp.size(), static_cast<size_t>(2));
    EXPECT_EQ(explicitHttp[0], std::string("http://192.168.1.50:8080/guacamole/"));
    EXPECT_EQ(explicitHttp[1], std::string("http://192.168.1.50:8080/"));

    const std::string ws = omg::buildGuacWebSocketUrl(
        "https://host.local/guacamole/", "tok123", "1", "postgresql", 1920, 1080, 144, true);
    EXPECT_TRUE(ws.rfind("wss://host.local/guacamole/websocket-tunnel?", 0) == 0);
    EXPECT_TRUE(ws.find("GUAC_WIDTH=1920") != std::string::npos);
    EXPECT_TRUE(ws.find("GUAC_DPI=144") != std::string::npos);
    EXPECT_TRUE(ws.find("image%2Fwebp") == std::string::npos);

    const std::string wsQualityWebp = omg::buildGuacWebSocketUrl(
        "https://host.local/guacamole/", "tok123", "1", "postgresql", 1920, 1080, 144, false, "c", true);
    EXPECT_TRUE(wsQualityWebp.find("image%2Fwebp") != std::string::npos);
}

void testKeysymsAndSyncGovernor()
{
    EXPECT_EQ(omg::unicodeToKeysym('A'), 0x41u);
    EXPECT_EQ(omg::unicodeToKeysym(0x20AC), 0x010020ACu);
#ifdef _WIN32
    EXPECT_EQ(omg::winVkToKeysym(VK_RETURN, 0, false, false, false), omg::keysym::Return);
    EXPECT_EQ(omg::winVkToKeysym(VK_F11, 0, false, false, false), omg::keysym::F1 + 10);
    EXPECT_EQ(omg::winVkToKeysym('C', 0, false, false, false), static_cast<uint32_t>('c'));
    EXPECT_EQ(omg::winVkToKeysym('C', 0, false, true, false), static_cast<uint32_t>('C'));
#endif
    EXPECT_EQ(omg::macKeyCodeToKeysym(0x24, 0, true), omg::keysym::Return);
    EXPECT_EQ(omg::macKeyCodeToKeysym(0x37, 0, true), omg::keysym::ControlL);
    EXPECT_EQ(omg::macKeyCodeToKeysym(0x37, 0, false), omg::keysym::SuperL);

    omg::SyncGovernor gov;
    gov.onRttSample(12.0);
    gov.onRttSample(16.0);
    const auto lq = gov.linkQuality();
    EXPECT_EQ(lq.health, omg::SyncGovernor::LinkHealth::Good);
    EXPECT_TRUE(lq.srttMs > 10.0 && lq.srttMs < 20.0);
    gov.onInboundActivity(1000);
    const auto p1 = gov.poll(6500);
    EXPECT_TRUE(p1.shouldProbe);
    EXPECT_EQ(p1.liveness, omg::SyncGovernor::Liveness::Probing);
    const auto p2 = gov.poll(12000);
    EXPECT_EQ(p2.liveness, omg::SyncGovernor::Liveness::Zombie);
}

void testFramebufferDamageAndGuacCompClear()
{
    omg::Framebuffer fb;
    fb.resizeLayer(0, 100, 80);
    fb.fillRectOnLayer(0, 10, 20, 10, 10, 0x11, 0x22, 0x33, 255, false);

    uint64_t rev = 0;
    int gotW = 0, gotH = 0;
    bool gotFull = false;
    EXPECT_TRUE(fb.consumeForUpload(
        rev,
        [&](int w, int h, int, const uint8_t*, const omg::DirtyRect&, bool full) {
            gotW = w;
            gotH = h;
            gotFull = full;
        }));
    EXPECT_EQ(gotW, 100);
    EXPECT_EQ(gotH, 80);
    EXPECT_TRUE(gotFull);

    // Partial dirty rect update via copyRect
    fb.copyRect(0, 10, 20, 10, 10, 0, 50, 40, false);
    omg::DirtyRect partial{};
    bool partialFull = true;
    EXPECT_TRUE(fb.consumeForUpload(
        rev,
        [&](int, int, int, const uint8_t*, const omg::DirtyRect& d, bool full) {
            partial = d;
            partialFull = full;
        }));
    EXPECT_TRUE(!partialFull);
    EXPECT_EQ(partial.x, 50);
    EXPECT_EQ(partial.y, 40);
    EXPECT_EQ(partial.w, 10);
    EXPECT_EQ(partial.h, 10);

    // GUAC_COMP_SRC (alphaBlend = false) with alpha=0 MUST clear pixels to zero!
    fb.fillRectOnLayer(0, 50, 40, 10, 10, 0, 0, 0, 0, false);
    int bw = 0, bh = 0;
    std::vector<uint8_t> bgra;
    EXPECT_TRUE(fb.copyPrimaryBgra(bw, bh, bgra));
    const size_t idx = (static_cast<size_t>(40) * 100u + 50u) * 4u;
    EXPECT_EQ(bgra[idx + 0], 0x00u);
    EXPECT_EQ(bgra[idx + 1], 0x00u);
    EXPECT_EQ(bgra[idx + 2], 0x00u);
    EXPECT_EQ(bgra[idx + 3], 0x00u);
}

void testConfigStorePinsAndProfiles()
{
    omg::ConfigStore cs;
    EXPECT_EQ(cs.checkTlsPin("host:443", "AA:BB"), omg::ConfigStore::PinStatus::Unknown);
    cs.trustTlsPin("host:443", "AA:BB");
    EXPECT_EQ(cs.checkTlsPin("host:443", "AA:BB"), omg::ConfigStore::PinStatus::Match);
    EXPECT_EQ(cs.checkTlsPin("host:443", "CC:DD"), omg::ConfigStore::PinStatus::Mismatch);

    omg::ServerProfile p;
    p.id = "p1";
    p.kind = omg::ProfileKind::DirectVnc;
    p.name = "Workstation";
    p.address = "10.0.0.5:5900";
    cs.upsertProfile(p);
    EXPECT_EQ(cs.profiles().size(), static_cast<size_t>(1));
    EXPECT_TRUE(cs.removeProfile("p1"));
    EXPECT_EQ(cs.profiles().size(), static_cast<size_t>(0));
}

void testRfbHandshakeAndSecurityHardening()
{
    omg::Framebuffer fb;
    std::vector<uint8_t> outbound;
    bool ready = false;
    int readyW = 0, readyH = 0;
    std::string readyName;
    int frameEnds = 0;
    std::string errMsg;

    omg::RfbDecoder::Callbacks cb;
    cb.sendBytes = [&](const uint8_t* p, size_t n) { outbound.insert(outbound.end(), p, p + n); };
    cb.onReady = [&](int w, int h, const std::string& name) {
        ready = true;
        readyW = w;
        readyH = h;
        readyName = name;
    };
    cb.onFrameEnd = [&]() { ++frameEnds; };
    cb.onError = [&](const std::string& e) { errMsg = e; };

    omg::RfbDecoder dec(fb, std::move(cb), "", true);

    // 1. Server sends RFB 004.000\n (RealVNC 4.x) — must negotiate RFB 003.008\n!
    const char* ver = "RFB 004.000\n";
    dec.feed(reinterpret_cast<const uint8_t*>(ver), 12);
    EXPECT_TRUE(outbound.size() >= 12);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(outbound.data()), 12), std::string("RFB 003.008\n"));

    // 2. Security types: 1 type = None (1)
    const uint8_t secTypes[] = {1, 1};
    dec.feed(secTypes, sizeof(secTypes));
    // 3. SecurityResult = OK (0)
    const uint8_t secOk[4] = {0, 0, 0, 0};
    dec.feed(secOk, sizeof(secOk));
    // 4. ServerInit: 64x32, name "Workhost"
    std::vector<uint8_t> init(24 + 8, 0);
    init[0] = 0; init[1] = 64;
    init[2] = 0; init[3] = 32;
    init[23] = 8;
    std::memcpy(init.data() + 24, "Workhost", 8);
    dec.feed(init.data(), init.size());

    EXPECT_TRUE(errMsg.empty());
    EXPECT_TRUE(ready);
    EXPECT_EQ(readyW, 64);
    EXPECT_EQ(readyH, 32);
    EXPECT_EQ(readyName, std::string("Workhost"));

    // 5. Tight FillCompression rect (0,0,16,16) RGB(0x5C, 0xC8, 0xA8)
    const uint8_t fbu[] = {
        0, 0, 0, 1,
        0, 0, 0, 0, 0, 16, 0, 16,
        0, 0, 0, 7,
        0x80,
        0x5C, 0xC8, 0xA8,
    };
    dec.feed(fbu, sizeof(fbu));
    EXPECT_TRUE(errMsg.empty());
    EXPECT_EQ(frameEnds, 1);

    int bw = 0, bh = 0;
    std::vector<uint8_t> bgra;
    EXPECT_TRUE(fb.copyPrimaryBgra(bw, bh, bgra));
    EXPECT_EQ(bgra[0], 0xA8u); // B
    EXPECT_EQ(bgra[1], 0xC8u); // G
    EXPECT_EQ(bgra[2], 0x5Cu); // R

    // 6. Tight 1-color PaletteFilter with bit=1 must NOT OOB-read palette
    const uint8_t pal1[] = {
        0, 0, 0, 1,
        0, 0, 0, 0, 0, 2, 0, 2,
        0, 0, 0, 7,
        0x40,          // BasicCompression + explicit filter
        0x01,          // PaletteFilter
        0x00,          // numColors = 0 + 1 = 1
        0xAA, 0xBB, 0xCC,
        0xFF, 0xFF,    // 2 rows x 1 byte with all bits set (1)
    };
    dec.feed(pal1, sizeof(pal1));
    EXPECT_TRUE(errMsg.empty());
    EXPECT_EQ(frameEnds, 2);

    // 7. Malicious 32-bit x86 integer-overflow Raw rect (43691 x 32768) MUST fail cleanly!
    const uint8_t overflowRect[] = {
        0, 0, 0, 1,
        0, 0, 0, 0,
        0xAA, 0xAB, 0x80, 0x00, // w=43691, h=32768
        0, 0, 0, 0,             // Raw
    };
    dec.feed(overflowRect, sizeof(overflowRect));
    EXPECT_TRUE(!errMsg.empty());
}

void testGuacStatusMapping()
{
    // Client vs Tunnel 0x0301 (CLIENT_UNAUTHORIZED)
    const auto clientAuth = omg::describeGuacStatus(
        omg::guac_status::kClientUnauthorized, omg::GuacErrorSource::Client);
    EXPECT_EQ(clientAuth.code, 0x0301);
    EXPECT_TRUE(clientAuth.isAuthError);
    EXPECT_TRUE(!clientAuth.isTokenExpired);
    EXPECT_TRUE(!clientAuth.isRetryable);
    EXPECT_EQ(clientAuth.heading, std::string("Authentication failed"));

    const auto tunnelAuth = omg::describeGuacStatus(
        omg::guac_status::kClientUnauthorized, omg::GuacErrorSource::Tunnel);
    EXPECT_EQ(tunnelAuth.code, 0x0301);
    EXPECT_TRUE(!tunnelAuth.isAuthError);
    EXPECT_TRUE(tunnelAuth.isTokenExpired);
    EXPECT_TRUE(!tunnelAuth.isRetryable);
    EXPECT_EQ(tunnelAuth.heading, std::string("Sign-in expired"));

    // Client vs Tunnel 0x0303 (CLIENT_FORBIDDEN)
    const auto clientForb = omg::describeGuacStatus(
        omg::guac_status::kClientForbidden, omg::GuacErrorSource::Client);
    EXPECT_TRUE(clientForb.isAuthError);
    EXPECT_TRUE(!clientForb.isTokenExpired);
    const auto tunnelForb = omg::describeGuacStatus(
        omg::guac_status::kClientForbidden, omg::GuacErrorSource::Tunnel);
    EXPECT_TRUE(!tunnelForb.isAuthError);
    EXPECT_TRUE(tunnelForb.isTokenExpired);

    // 0x0207 (UPSTREAM_NOT_FOUND): retryable, distinct Client vs Tunnel detail
    const auto clientNotFound = omg::describeGuacStatus(
        omg::guac_status::kUpstreamNotFound, omg::GuacErrorSource::Client);
    EXPECT_EQ(clientNotFound.code, 0x0207);
    EXPECT_TRUE(clientNotFound.isRetryable);
    EXPECT_EQ(clientNotFound.heading, std::string("Remote host unreachable"));
    EXPECT_TRUE(clientNotFound.detail.find("remote computer") != std::string::npos);

    const auto tunnelNotFound = omg::describeGuacStatus(
        omg::guac_status::kUpstreamNotFound, omg::GuacErrorSource::Tunnel);
    EXPECT_EQ(tunnelNotFound.code, 0x0207);
    EXPECT_TRUE(tunnelNotFound.isRetryable);
    EXPECT_TRUE(tunnelNotFound.detail.find("tunnel") != std::string::npos);

    // 0x0308 (CLIENT_TIMEOUT): retryable, not an auth/token error
    const auto clientTimeout = omg::describeGuacStatus(
        omg::guac_status::kClientTimeout, omg::GuacErrorSource::Client);
    EXPECT_EQ(clientTimeout.code, 0x0308);
    EXPECT_TRUE(clientTimeout.isRetryable);
    EXPECT_TRUE(!clientTimeout.isAuthError);
    EXPECT_TRUE(!clientTimeout.isTokenExpired);
    EXPECT_EQ(clientTimeout.heading, std::string("Connection timed out"));

    // 0x020B (SESSION_CLOSED) distinguishes remote log-off from admin disconnect
    const auto logOff = omg::describeGuacStatus(
        omg::guac_status::kSessionClosed, omg::GuacErrorSource::Client, "User logged off");
    EXPECT_EQ(logOff.heading, std::string("Signed out"));
    EXPECT_TRUE(!logOff.isRetryable);

    // parseGuacCloseReasonCode
    const auto parsed769 = omg::parseGuacCloseReasonCode("769");
    EXPECT_TRUE(parsed769.has_value());
    EXPECT_EQ(*parsed769, 769);
    const auto parsedTrimmed = omg::parseGuacCloseReasonCode("  519 \r\n");
    EXPECT_TRUE(parsedTrimmed.has_value());
    EXPECT_EQ(*parsedTrimmed, 519);
    EXPECT_TRUE(!omg::parseGuacCloseReasonCode("").has_value());
    EXPECT_TRUE(!omg::parseGuacCloseReasonCode("not-a-code").has_value());
    EXPECT_TRUE(!omg::parseGuacCloseReasonCode("70000").has_value());
    EXPECT_TRUE(!omg::parseGuacCloseReasonCode("-1").has_value());

    // Compile-time check for SessionCallbacks::onStateEvent / onRequired contract
    omg::SessionCallbacks cb;
    int seenCode = 0;
    cb.onStateEvent = [&](const omg::SessionStateEvent& ev) { seenCode = ev.statusCode; };
    omg::SessionStateEvent ev;
    ev.state = omg::SessionState::Error;
    ev.statusCode = clientAuth.code;
    ev.isAuthError = clientAuth.isAuthError;
    cb.onStateEvent(ev);
    EXPECT_EQ(seenCode, 0x0301);
}

void testCredentialPromptAndAntiLoop()
{
    // isSecretParamName
    EXPECT_TRUE(!omg::isSecretParamName("username"));
    EXPECT_TRUE(!omg::isSecretParamName("domain"));
    EXPECT_TRUE(!omg::isSecretParamName("sftp-username"));
    EXPECT_TRUE(!omg::isSecretParamName("gateway-username"));
    EXPECT_TRUE(!omg::isSecretParamName("gateway-domain"));
    EXPECT_TRUE(!omg::isSecretParamName("hostname"));
    EXPECT_TRUE(!omg::isSecretParamName("mapping")); // word-boundary check for "pin"

    EXPECT_TRUE(omg::isSecretParamName("password"));
    EXPECT_TRUE(omg::isSecretParamName("PASSWORD"));
    EXPECT_TRUE(omg::isSecretParamName("passphrase"));
    EXPECT_TRUE(omg::isSecretParamName("private-key"));
    EXPECT_TRUE(omg::isSecretParamName("sftp-password"));
    EXPECT_TRUE(omg::isSecretParamName("gateway-password"));
    EXPECT_TRUE(omg::isSecretParamName("api-token"));
    EXPECT_TRUE(omg::isSecretParamName("client-secret"));
    EXPECT_TRUE(omg::isSecretParamName("pin"));
    EXPECT_TRUE(omg::isSecretParamName("user-pin"));
    EXPECT_TRUE(omg::isSecretParamName("pin-code"));

    // humanizeParamName
    EXPECT_EQ(omg::humanizeParamName("sftp-private-key"), std::string("Sftp private key"));
    EXPECT_EQ(omg::humanizeParamName("two_factor_code"), std::string("Two factor code"));
    EXPECT_EQ(omg::humanizeParamName("totpCode"), std::string("Totp code"));
    EXPECT_EQ(omg::humanizeParamName(""), std::string("Value"));

    // describeRequiredParams ordering, deduplication, labels, secret & multiline flags
    const auto specs = omg::describeRequiredParams({
        "custom-token",
        "private-key",
        "password",
        "domain",
        "username",
        "password",
        "passphrase",
        "",
        "sftp-username",
    });
    EXPECT_EQ(specs.size(), static_cast<size_t>(7));
    EXPECT_EQ(specs[0].name, std::string("username"));
    EXPECT_EQ(specs[0].label, std::string("Username"));
    EXPECT_TRUE(!specs[0].secret && !specs[0].multiline);

    EXPECT_EQ(specs[1].name, std::string("domain"));
    EXPECT_EQ(specs[1].label, std::string("Domain"));
    EXPECT_TRUE(!specs[1].secret && !specs[1].hint.empty());

    EXPECT_EQ(specs[2].name, std::string("password"));
    EXPECT_EQ(specs[2].label, std::string("Password"));
    EXPECT_TRUE(specs[2].secret && !specs[2].multiline);

    EXPECT_EQ(specs[3].name, std::string("passphrase"));
    EXPECT_EQ(specs[3].label, std::string("Key passphrase"));
    EXPECT_TRUE(specs[3].secret);

    EXPECT_EQ(specs[4].name, std::string("private-key"));
    EXPECT_EQ(specs[4].label, std::string("Private key"));
    EXPECT_TRUE(specs[4].secret && specs[4].multiline);

    EXPECT_EQ(specs[5].name, std::string("custom-token"));
    EXPECT_EQ(specs[5].label, std::string("Custom token"));
    EXPECT_TRUE(specs[5].secret && !specs[5].multiline);

    EXPECT_EQ(specs[6].name, std::string("sftp-username"));
    EXPECT_EQ(specs[6].label, std::string("SFTP username"));
    EXPECT_TRUE(!specs[6].secret);

    // RequiredAnswerGuard anti-loop
    omg::RequiredAnswerGuard guard;
    EXPECT_TRUE(!guard.canAutoAnswer({}));
    EXPECT_TRUE(!guard.canAutoAnswer({""}));
    EXPECT_TRUE(guard.canAutoAnswer({"username", "password"}));
    // Re-prompting the same param must be blocked to prevent an infinite auto-answer loop
    EXPECT_TRUE(!guard.canAutoAnswer({"password"}));
    EXPECT_TRUE(!guard.canAutoAnswer({"username", "password"}));
    // A brand-new param not previously auto-answered can still be auto-answered once
    EXPECT_TRUE(guard.canAutoAnswer({"passphrase"}));
    EXPECT_TRUE(!guard.canAutoAnswer({"passphrase"}));
    // Once user is prompted manually, all auto-answers stop until reset()
    guard.markManualPrompt();
    EXPECT_TRUE(!guard.canAutoAnswer({"totp"}));
    guard.reset();
    EXPECT_TRUE(guard.canAutoAnswer({"username", "password"}));
}

void testGuacParserStopLimitsAndInternalOpcodes()
{
    // 1. stop() mid-chunk: error + disconnect in one chunk must stop immediately without emitting disconnect
    {
        omg::GuacParser parser;
        std::vector<omg::GuacInstruction> received;
        bool errSeen = false;
        parser.onInstruction = [&](omg::GuacInstruction&& ins) {
            if (ins.opcode == "error") {
                parser.stop();
            }
            received.push_back(std::move(ins));
        };
        parser.onError = [&](const std::string&) { errSeen = true; };

        const std::string chunk = "5.error,12.Unauthorized,3.769;10.disconnect;";
        parser.receive(chunk);
        EXPECT_TRUE(!errSeen);
        EXPECT_TRUE(parser.isStopped());
        EXPECT_EQ(received.size(), static_cast<size_t>(1));
        EXPECT_EQ(received[0].opcode, std::string("error"));
        EXPECT_EQ(received[0].args.size(), static_cast<size_t>(2));
        EXPECT_EQ(received[0].args[0], std::string("Unauthorized"));
        EXPECT_EQ(received[0].args[1], std::string("769"));

        // Further chunks remain ignored until reset()
        parser.receive("3.nop;");
        EXPECT_EQ(received.size(), static_cast<size_t>(1));

        parser.reset();
        EXPECT_TRUE(!parser.isStopped());
        parser.receive("3.nop;");
        EXPECT_EQ(received.size(), static_cast<size_t>(2));
        EXPECT_EQ(received[1].opcode, std::string("nop"));
    }

    // 2. 10-digit element length cap (11 leading digits must fail even when numeric value is small)
    {
        omg::GuacParser parser;
        bool errSeen = false;
        parser.onError = [&](const std::string&) { errSeen = true; };
        parser.receive("00000000001.a;");
        EXPECT_TRUE(errSeen);
        EXPECT_TRUE(parser.hasError());
    }

    // 3. Empty-opcode Guacamole internal tunnel instructions (UUID announcement & ping)
    {
        omg::GuacParser parser;
        std::vector<omg::GuacInstruction> received;
        bool errSeen = false;
        parser.onInstruction = [&](omg::GuacInstruction&& ins) { received.push_back(std::move(ins)); };
        parser.onError = [&](const std::string&) { errSeen = true; };

        const std::string uuid = "12345678-1234-1234-1234-1234567890ab";
        const std::string wire =
            "0.,36." + uuid + ";"
            "0.,4.ping,5.12345;";

        // Stream 1 byte at a time to exercise state transitions across chunk boundaries
        for (char c : wire) {
            parser.receive(std::string_view(&c, 1));
        }
        EXPECT_TRUE(!errSeen);
        EXPECT_EQ(received.size(), static_cast<size_t>(2));
        EXPECT_EQ(received[0].opcode, std::string(""));
        EXPECT_EQ(received[0].args.size(), static_cast<size_t>(1));
        EXPECT_EQ(received[0].args[0], uuid);
        EXPECT_EQ(received[1].opcode, std::string(""));
        EXPECT_EQ(received[1].args.size(), static_cast<size_t>(2));
        EXPECT_EQ(received[1].args[0], std::string("ping"));
        EXPECT_EQ(received[1].args[1], std::string("12345"));
    }
}

void testVaultAeadSecureStringAndCsprng()
{
    // 1. secureWipe & SecureString zeroing
    std::array<uint8_t, 64> rawSecret{};
    rawSecret.fill(0xA5u);
    omg::secureWipe(rawSecret.data(), rawSecret.size());
    for (uint8_t b : rawSecret) {
        EXPECT_EQ(b, static_cast<uint8_t>(0));
    }

    {
        omg::SecureString s1("super-sensitive-passphrase-0123456789");
        EXPECT_TRUE(!s1.empty());
        EXPECT_EQ(s1.size(), static_cast<size_t>(37));
        omg::SecureString s2(std::move(s1));
        EXPECT_TRUE(s1.empty());
        EXPECT_EQ(s2.str(), std::string("super-sensitive-passphrase-0123456789"));
        s2 = std::string("replacement-secret");
        EXPECT_EQ(s2.str(), std::string("replacement-secret"));
        s2.clear();
        EXPECT_TRUE(s2.empty());
    }

    // 2. csprngHex & csprngBytes
    EXPECT_EQ(omg::csprngHex(0), std::string(""));
    const std::string hex1 = omg::csprngHex(16);
    const std::string hex2 = omg::csprngHex(16);
    EXPECT_EQ(hex1.size(), static_cast<size_t>(32));
    EXPECT_EQ(hex2.size(), static_cast<size_t>(32));
    EXPECT_TRUE(hex1 != hex2);
    for (char c : hex1) {
        EXPECT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    }

    // 3. Invalid / malformed vault blobs always fail closed without requiring OS keystore
    EXPECT_TRUE(!omg::openVaultBlob(nullptr, 0).has_value());
    const uint8_t badMagic[16] = {'B', 'A', 'D', '!', 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    EXPECT_TRUE(!omg::openVaultBlob(badMagic, sizeof(badMagic)).has_value());

    // 4. Vault AEAD round-trip + tamper rejection (ciphertext, header/AAD, nonce/salt, auth tag)
    const std::string payload = R"({"version":2,"profiles":[{"id":"p1","password":"vault-secret-value!"}]})";
    auto sealed = omg::sealVaultBlob(payload);
#ifdef __APPLE__
    if (!sealed.has_value() && isHeadlessMacCi()) {
        std::printf("NOTE  macOS Keychain unavailable in headless CI; skipping Keychain-backed vault AEAD round-trip\n");
        return;
    }
#endif
    EXPECT_TRUE(sealed.has_value() && sealed->size() > 40);

    auto opened = omg::openVaultBlob(sealed->data(), sealed->size());
    EXPECT_TRUE(opened.has_value());
    EXPECT_EQ(*opened, payload);

    // Empty JSON payload round-trip
    auto emptySealed = omg::sealVaultBlob("");
    EXPECT_TRUE(emptySealed.has_value());
    auto emptyOpened = omg::openVaultBlob(emptySealed->data(), emptySealed->size());
    EXPECT_TRUE(emptyOpened.has_value());
    EXPECT_EQ(*emptyOpened, std::string(""));

    // Flip 1 bit in ciphertext -> MUST return std::nullopt
    {
        auto tampered = *sealed;
#ifdef _WIN32
        tampered[tampered.size() - 1] ^= 0x01u; // AES-GCM ciphertext tail byte
#else
        tampered[40] ^= 0x01u; // AES-CBC ciphertext first byte (after 8B header + 16B salt + 16B IV)
#endif
        EXPECT_TRUE(!omg::openVaultBlob(tampered.data(), tampered.size()).has_value());
    }

    // Flip 1 bit in header / AAD -> MUST return std::nullopt
    {
        auto tamperedMagic = *sealed;
        tamperedMagic[0] ^= 0x01u;
        EXPECT_TRUE(!omg::openVaultBlob(tamperedMagic.data(), tamperedMagic.size()).has_value());

        auto tamperedHdrField = *sealed;
        tamperedHdrField[6] ^= 0x01u; // Windows: wrappedDekLen in AAD; macOS: reserved byte covered by HMAC
        EXPECT_TRUE(!omg::openVaultBlob(tamperedHdrField.data(), tamperedHdrField.size()).has_value());

        auto tamperedNonce = *sealed;
        tamperedNonce[8] ^= 0x01u; // Windows: GCM nonce; macOS: HKDF salt
        EXPECT_TRUE(!omg::openVaultBlob(tamperedNonce.data(), tamperedNonce.size()).has_value());
    }

    // Flip 1 bit in authentication tag / HMAC -> MUST return std::nullopt
    {
        auto tamperedTag = *sealed;
#ifdef _WIN32
        tamperedTag[20] ^= 0x01u; // GCM tag byte 0 (header 8 + nonce 12)
#else
        tamperedTag[tamperedTag.size() - 1] ^= 0x01u; // HMAC-SHA256 tail byte
#endif
        EXPECT_TRUE(!omg::openVaultBlob(tamperedTag.data(), tamperedTag.size()).has_value());
    }

    // Truncated blob -> MUST return std::nullopt
    EXPECT_TRUE(!omg::openVaultBlob(sealed->data(), sealed->size() - 1).has_value());
}

void testConfigStoreRememberedParamsAndPins()
{
    omg::ConfigStore cs;

    // TLS pin lookup, match, mismatch, and update
    EXPECT_TRUE(!cs.getTlsPin("guac.local:443").has_value());
    EXPECT_EQ(cs.checkTlsPin("guac.local:443", "AA:BB:CC"), omg::ConfigStore::PinStatus::Unknown);
    cs.trustTlsPin("guac.local:443", "AA:BB:CC");
    EXPECT_EQ(cs.checkTlsPin("guac.local:443", "AA:BB:CC"), omg::ConfigStore::PinStatus::Match);
    EXPECT_EQ(cs.checkTlsPin("guac.local:443", "11:22:33"), omg::ConfigStore::PinStatus::Mismatch);
    const auto pin = cs.getTlsPin("guac.local:443");
    EXPECT_TRUE(pin.has_value());
    EXPECT_EQ(*pin, std::string("AA:BB:CC"));

    // Remembered per-connection Guacamole `required` parameters
    omg::ServerProfile prof;
    prof.id = "prof-1";
    prof.kind = omg::ProfileKind::Guacamole;
    prof.name = "Home Guac";
    prof.address = "https://guac.local/";
    cs.upsertProfile(prof);

    EXPECT_TRUE(cs.getRememberedParams("prof-1", "conn-a").empty());
    cs.setRememberedParams("prof-1", "conn-a", {{"username", "alice"}, {"password", "vnc-secret"}});
    cs.setRememberedParams("prof-1", "conn-b", {{"password", "rdp-secret"}});

    const auto gotA = cs.getRememberedParams("prof-1", "conn-a");
    EXPECT_EQ(gotA.size(), static_cast<size_t>(2));
    EXPECT_EQ(gotA.at("username"), std::string("alice"));
    EXPECT_EQ(gotA.at("password"), std::string("vnc-secret"));

    // Overwrite remembered params for conn-a
    cs.setRememberedParams("prof-1", "conn-a", {{"password", "rotated-secret"}});
    const auto gotA2 = cs.getRememberedParams("prof-1", "conn-a");
    EXPECT_EQ(gotA2.size(), static_cast<size_t>(1));
    EXPECT_EQ(gotA2.at("password"), std::string("rotated-secret"));

    // Clearing conn-a leaves conn-b intact
    cs.clearRememberedParams("prof-1", "conn-a");
    EXPECT_TRUE(cs.getRememberedParams("prof-1", "conn-a").empty());
    EXPECT_EQ(cs.getRememberedParams("prof-1", "conn-b").at("password"), std::string("rdp-secret"));

    // Removing the owning profile also purges its remembered parameters
    EXPECT_TRUE(cs.removeProfile("prof-1"));
    EXPECT_TRUE(cs.getRememberedParams("prof-1", "conn-b").empty());
}

void testFramebufferAutosizeRopsAndLimits()
{
    // 1. Negative-layer autosize preserving existing pixels
    {
        omg::Framebuffer fb;
        fb.resizeLayer(0, 32, 32);

        // Initial draw into offscreen buffer layer -1
        fb.fillRectOnLayer(-1, 0, 0, 4, 4, 0x12, 0x34, 0x56, 255, false);
        // Second draw beyond initial bounds forces autosize of layer -1
        fb.fillRectOnLayer(-1, 10, 12, 4, 4, 0xAA, 0xBB, 0xCC, 255, false);

        // Image draw beyond current bounds forces another autosize of layer -1
        omg::DecodedImage img;
        img.width = 2;
        img.height = 2;
        img.bgra = {
            0x01, 0x02, 0x03, 0xFF, 0x01, 0x02, 0x03, 0xFF,
            0x01, 0x02, 0x03, 0xFF, 0x01, 0x02, 0x03, 0xFF,
        };
        fb.drawImageOnLayer(-1, 16, 16, img, false);

        // Copy full autosized offscreen layer onto primary layer 0 and verify all 3 regions
        fb.copyRect(-1, 0, 0, 20, 20, 0, 0, 0, false);
        int bw = 0, bh = 0;
        std::vector<uint8_t> bgra;
        EXPECT_TRUE(fb.copyPrimaryBgra(bw, bh, bgra));
        EXPECT_EQ(bw, 32);
        EXPECT_EQ(bh, 32);

        auto pxAt = [&](int x, int y) -> const uint8_t* {
            return bgra.data() + (static_cast<size_t>(y) * static_cast<size_t>(bw) + static_cast<size_t>(x)) * 4u;
        };

        // Original pixel preserved across both autosizes!
        const uint8_t* p1 = pxAt(1, 1);
        EXPECT_EQ(p1[0], static_cast<uint8_t>(0x56));
        EXPECT_EQ(p1[1], static_cast<uint8_t>(0x34));
        EXPECT_EQ(p1[2], static_cast<uint8_t>(0x12));
        EXPECT_EQ(p1[3], static_cast<uint8_t>(0xFF));

        // Second rect pixel present
        const uint8_t* p2 = pxAt(11, 13);
        EXPECT_EQ(p2[0], static_cast<uint8_t>(0xCC));
        EXPECT_EQ(p2[1], static_cast<uint8_t>(0xBB));
        EXPECT_EQ(p2[2], static_cast<uint8_t>(0xAA));

        // Third image pixel present
        const uint8_t* p3 = pxAt(16, 16);
        EXPECT_EQ(p3[0], static_cast<uint8_t>(0x01));
        EXPECT_EQ(p3[1], static_cast<uint8_t>(0x02));
        EXPECT_EQ(p3[2], static_cast<uint8_t>(0x03));
    }

    // 2. transferRect ROPs (DEST, XOR, INVERT, CLEAR)
    {
        omg::Framebuffer fb;
        fb.resizeLayer(0, 8, 8);
        fb.fillRectOnLayer(0, 0, 0, 8, 8, 0xF0, 0x0F, 0xAA, 255, false);
        fb.fillRectOnLayer(-2, 0, 0, 8, 8, 0x0F, 0xFF, 0x55, 255, false);

        int bw = 0, bh = 0;
        std::vector<uint8_t> bgra;

        // DEST (0x5) — must leave destination untouched
        fb.transferRect(-2, 0, 0, 4, 4, 0x5, 0, 0, 0);
        EXPECT_TRUE(fb.copyPrimaryBgra(bw, bh, bgra));
        EXPECT_EQ(bgra[0], static_cast<uint8_t>(0xAA));
        EXPECT_EQ(bgra[1], static_cast<uint8_t>(0x0F));
        EXPECT_EQ(bgra[2], static_cast<uint8_t>(0xF0));

        // XOR (0x6) — (B=0xAA^0x55=0xFF, G=0x0F^0xFF=0xF0, R=0xF0^0x0F=0xFF)
        fb.transferRect(-2, 0, 0, 4, 4, 0x6, 0, 0, 0);
        EXPECT_TRUE(fb.copyPrimaryBgra(bw, bh, bgra));
        EXPECT_EQ(bgra[0], static_cast<uint8_t>(0xFF));
        EXPECT_EQ(bgra[1], static_cast<uint8_t>(0xF0));
        EXPECT_EQ(bgra[2], static_cast<uint8_t>(0xFF));

        // INVERT DEST (0xA) — (~0xFF=0x00, ~0xF0=0x0F, ~0xFF=0x00)
        fb.transferRect(-2, 0, 0, 4, 4, 0xA, 0, 0, 0);
        EXPECT_TRUE(fb.copyPrimaryBgra(bw, bh, bgra));
        EXPECT_EQ(bgra[0], static_cast<uint8_t>(0x00));
        EXPECT_EQ(bgra[1], static_cast<uint8_t>(0x0F));
        EXPECT_EQ(bgra[2], static_cast<uint8_t>(0x00));

        // CLEAR (0x0) — all RGB channels zeroed
        fb.transferRect(-2, 0, 0, 4, 4, 0x0, 0, 0, 0);
        EXPECT_TRUE(fb.copyPrimaryBgra(bw, bh, bgra));
        EXPECT_EQ(bgra[0], static_cast<uint8_t>(0x00));
        EXPECT_EQ(bgra[1], static_cast<uint8_t>(0x00));
        EXPECT_EQ(bgra[2], static_cast<uint8_t>(0x00));
    }

    // 3. OOM / overflow rejection (x=1000000, >64M pixels, >64 layers)
    {
        omg::Framebuffer fb;
        fb.resizeLayer(0, 16, 16);

        // Oversized dimensions / pixel count rejected safely
        fb.resizeLayer(0, 1000000, 10);
        EXPECT_EQ(fb.width(), 16);
        EXPECT_EQ(fb.height(), 16);
        fb.resizeLayer(0, 16384, 16384); // 268M > kMaxLayerPixels (64M)
        EXPECT_EQ(fb.width(), 16);
        EXPECT_EQ(fb.height(), 16);

        // Huge coordinate autosize on negative layer rejected without OOM or signed overflow
        fb.fillRectOnLayer(-3, 1000000, 0, 10, 10, 0xFF, 0x00, 0x00, 255, false);
        fb.fillRectOnLayer(-3, 2147483640, 0, 100, 10, 0xFF, 0x00, 0x00, 255, false);
        fb.copyRect(-3, 0, 0, 16, 16, 0, 0, 0, false);
        EXPECT_EQ(fb.width(), 16);
        EXPECT_EQ(fb.height(), 16);
    }

    {
        omg::Framebuffer fbLim;
        fbLim.resizeLayer(0, 8, 8); // layer 1 of 64 (primary layer 0)
        for (int idx = 1; idx < static_cast<int>(omg::Framebuffer::kMaxLayers); ++idx) {
            fbLim.fillRectOnLayer(-idx, 0, 0, 4, 4, 0x00, 0xEE, 0x00, 255, false);
        }
        // 65th layer (-64) MUST be rejected!
        fbLim.fillRectOnLayer(-64, 0, 0, 4, 4, 0xFF, 0x00, 0x00, 255, false);
        fbLim.copyRect(-64, 0, 0, 4, 4, 0, 0, 0, false);

        int bw = 0, bh = 0;
        std::vector<uint8_t> bgra;
        EXPECT_TRUE(fbLim.copyPrimaryBgra(bw, bh, bgra));
        EXPECT_EQ(bgra[0], static_cast<uint8_t>(0x00));
        EXPECT_EQ(bgra[1], static_cast<uint8_t>(0x00));
        EXPECT_EQ(bgra[2], static_cast<uint8_t>(0x00));

        // 64th layer (-63) was accepted and copies green onto layer 0
        fbLim.copyRect(-63, 0, 0, 4, 4, 0, 0, 0, false);
        EXPECT_TRUE(fbLim.copyPrimaryBgra(bw, bh, bgra));
        EXPECT_EQ(bgra[1], static_cast<uint8_t>(0xEE));
    }
}

void testRfbRefusesSilentNoneDowngrade()
{
    // 1. RFB 3.8 server offering ONLY None (1) when a non-empty password is configured -> MUST emit error
    {
        omg::Framebuffer fb;
        std::vector<uint8_t> outbound;
        std::string errMsg;
        omg::RfbDecoder::Callbacks cb;
        cb.sendBytes = [&](const uint8_t* p, size_t n) { outbound.insert(outbound.end(), p, p + n); };
        cb.onError = [&](const std::string& e) { errMsg = e; };

        omg::RfbDecoder dec(fb, std::move(cb), "configured-vnc-password", true);
        const char* ver = "RFB 003.008\n";
        dec.feed(reinterpret_cast<const uint8_t*>(ver), 12);
        const uint8_t onlyNone[] = {1, 1};
        dec.feed(onlyNone, sizeof(onlyNone));

        EXPECT_TRUE(!errMsg.empty());
        EXPECT_TRUE(errMsg.find("None") != std::string::npos);
        EXPECT_TRUE(!dec.isReady());
        // Must NOT have sent a security-type selection byte after the 12-byte RFB version reply
        EXPECT_EQ(outbound.size(), static_cast<size_t>(12));
    }

    // 2. RFB 3.3 server forcing None (1) when a non-empty password is configured -> MUST emit error
    {
        omg::Framebuffer fb;
        std::vector<uint8_t> outbound;
        std::string errMsg;
        omg::RfbDecoder::Callbacks cb;
        cb.sendBytes = [&](const uint8_t* p, size_t n) { outbound.insert(outbound.end(), p, p + n); };
        cb.onError = [&](const std::string& e) { errMsg = e; };

        omg::RfbDecoder dec(fb, std::move(cb), "configured-vnc-password", true);
        const char* ver = "RFB 003.003\n";
        dec.feed(reinterpret_cast<const uint8_t*>(ver), 12);
        const uint8_t secNone33[4] = {0, 0, 0, 1};
        dec.feed(secNone33, sizeof(secNone33));

        EXPECT_TRUE(!errMsg.empty());
        EXPECT_TRUE(errMsg.find("None") != std::string::npos);
        EXPECT_TRUE(!dec.isReady());
        EXPECT_EQ(outbound.size(), static_cast<size_t>(12));
    }
}

void testDiagnosticLogRedaction()
{
    // 1. redactSecrets: query params, password=, Guacamole-Token:, Authorization:, JSON, PEM
    const std::string rawUrl =
        "WS GET /guacamole/websocket-tunnel?token=SECRET_TOK_998877&GUAC_ID=1 password=hunter2";
    const std::string redUrl = omg::DiagnosticLog::redactSecrets(rawUrl);
    EXPECT_TRUE(redUrl.find("SECRET_TOK_998877") == std::string::npos);
    EXPECT_TRUE(redUrl.find("hunter2") == std::string::npos);
    EXPECT_TRUE(redUrl.find("token=[REDACTED]") != std::string::npos);
    EXPECT_TRUE(redUrl.find("password=[REDACTED]") != std::string::npos);
    EXPECT_TRUE(redUrl.find("GUAC_ID=1") != std::string::npos);

    const std::string rawHdr =
        "Guacamole-Token: deadbeef12345678\r\nAuthorization: Bearer my-bearer-secret-val\r\n";
    const std::string redHdr = omg::DiagnosticLog::redactSecrets(rawHdr);
    EXPECT_TRUE(redHdr.find("deadbeef12345678") == std::string::npos);
    EXPECT_TRUE(redHdr.find("my-bearer-secret-val") == std::string::npos);
    EXPECT_TRUE(redHdr.find("Guacamole-Token: [REDACTED]") != std::string::npos);
    EXPECT_TRUE(redHdr.find("Authorization: [REDACTED]") != std::string::npos);

    const std::string rawJson = R"({"authToken":"tok_json_secret","username":"alice"})";
    const std::string redJson = omg::DiagnosticLog::redactSecrets(rawJson);
    EXPECT_TRUE(redJson.find("tok_json_secret") == std::string::npos);
    EXPECT_TRUE(redJson.find("alice") != std::string::npos);

    const std::string rawPem = "-----BEGIN PRIVATE KEY-----\nMIIEvQIBADANBg\n-----END PRIVATE KEY-----";
    const std::string redPem = omg::DiagnosticLog::redactSecrets(rawPem);
    EXPECT_TRUE(redPem.find("MIIEvQIBADANBg") == std::string::npos);
    EXPECT_TRUE(redPem.find("[REDACTED]") != std::string::npos);

    // 2. redactHostnames: URLs, bare FQDNs, IPv4, bracketed IPv6, while preserving source filenames
    const std::string rawHosts =
        "Dial https://home.example.ts.net:8459/guacamole/ wss://guac.corp.local/ws "
        "10.20.30.40 [2001:db8::1] file=main.cpp";
    const std::string redHosts = omg::DiagnosticLog::redactHostnames(rawHosts);
    EXPECT_TRUE(redHosts.find("home.example.ts.net") == std::string::npos);
    EXPECT_TRUE(redHosts.find("guac.corp.local") == std::string::npos);
    EXPECT_TRUE(redHosts.find("10.20.30.40") == std::string::npos);
    EXPECT_TRUE(redHosts.find("2001:db8::1") == std::string::npos);
    EXPECT_TRUE(redHosts.find("[redacted-host]") != std::string::npos);
    EXPECT_TRUE(redHosts.find("main.cpp") != std::string::npos);

    // 3. DiagnosticLog ring-buffer ingestion + formatReport(hideHosts)
    auto& log = omg::diagLog();
    log.clear();
    log.info("test", "GET https://secret.home.ts.net/api?token=liveToken12345");
    const std::string hiddenReport = log.formatReport(/*hideHosts=*/true);
    EXPECT_TRUE(hiddenReport.find("liveToken12345") == std::string::npos);
    EXPECT_TRUE(hiddenReport.find("secret.home.ts.net") == std::string::npos);
    EXPECT_TRUE(hiddenReport.find("[REDACTED]") != std::string::npos);
    EXPECT_TRUE(hiddenReport.find("[redacted-host]") != std::string::npos);
    const std::string visibleReport = log.formatReport(/*hideHosts=*/false);
    EXPECT_TRUE(visibleReport.find("liveToken12345") == std::string::npos);
    EXPECT_TRUE(visibleReport.find("secret.home.ts.net") != std::string::npos);
    log.clear();
}

void testGuacSessionStreamIdsAndPreConnectSafety()
{
    // 1. Outbound stream IDs must start at 0 (matching guacamole-common-js Client.js)
    //    and stay strictly below GUAC_USER_MAX_STREAMS (64), wrapping at 63 -> 0.
    omg::HttpClient http;
    omg::GuacSession session(http, omg::SessionCallbacks{});
    EXPECT_TRUE(!session.isConnected());
    for (int expected = 0; expected < 63; ++expected) {
        EXPECT_EQ(session.allocateOutboundStreamId(), expected);
    }
    EXPECT_EQ(session.allocateOutboundStreamId(), 0);
    EXPECT_EQ(session.allocateOutboundStreamId(), 1);

    // 2. Pre-connect safety: input/resize/clipboard calls before Connected must be strict no-ops
    session.sendPointer(100, 200, 1u);
    session.sendKey(omg::keysym::Return, true);
    session.sendKey(omg::keysym::Return, false);
    session.sendResize(1920, 1080, 96);
    session.sendClipboard("clipboard-before-connect");
    EXPECT_EQ(session.stats().txInstructions, static_cast<uint64_t>(0));

    // 3. Exact argv/blob/end wire parity starting on stream 0 + pre-connect ack/required parsing
    const std::string b64 = omg::base64Encode("vncpass!");
    const std::string argvWire = omg::serializeGuacInstruction("argv", {"0", "text/plain", "password"});
    const std::string blobWire = omg::serializeGuacInstruction("blob", {"0", b64});
    const std::string endWire = omg::serializeGuacInstruction("end", {"0"});
    EXPECT_EQ(argvWire, std::string("4.argv,1.0,10.text/plain,8.password;"));
    EXPECT_EQ(endWire, std::string("3.end,1.0;"));

    omg::GuacParser parser;
    std::vector<omg::GuacInstruction> parsed;
    bool errSeen = false;
    parser.onInstruction = [&](omg::GuacInstruction&& ins) { parsed.push_back(std::move(ins)); };
    parser.onError = [&](const std::string&) { errSeen = true; };
    parser.receive(argvWire + blobWire + endWire + "3.ack,1.0,2.OK,1.0;8.required,8.password;");
    EXPECT_TRUE(!errSeen);
    EXPECT_EQ(parsed.size(), static_cast<size_t>(5));
    EXPECT_EQ(parsed[0].opcode, std::string("argv"));
    EXPECT_EQ(parsed[0].args[0], std::string("0"));
    EXPECT_EQ(parsed[0].args[2], std::string("password"));
    EXPECT_EQ(parsed[1].opcode, std::string("blob"));
    EXPECT_EQ(parsed[1].args[0], std::string("0"));
    EXPECT_EQ(parsed[2].opcode, std::string("end"));
    EXPECT_EQ(parsed[2].args[0], std::string("0"));
    EXPECT_EQ(parsed[3].opcode, std::string("ack"));
    EXPECT_EQ(parsed[3].args[2], std::string("0"));
    EXPECT_EQ(parsed[4].opcode, std::string("required"));
    EXPECT_EQ(parsed[4].args[0], std::string("password"));

    // 4. Guacamole close reason "0" parses to kSuccess (0) for pre-connect close handling
    const auto zeroCode = omg::parseGuacCloseReasonCode("0");
    EXPECT_TRUE(zeroCode.has_value());
    EXPECT_EQ(*zeroCode, omg::guac_status::kSuccess);
}

void testOpaqueCursorMatteSanitization()
{
    omg::Framebuffer fb;
    EXPECT_TRUE(!fb.hasVisibleCursor());

    // 1. Opaque #000000 matte (TightVNC/guacd style) around a 4x4 white block in a 12x12 cursor
    constexpr int W = 12;
    constexpr int H = 12;
    fb.resizeLayer(-1, W, H);
    fb.fillRectOnLayer(-1, 0, 0, W, H, 0, 0, 0, 255, false);
    fb.fillRectOnLayer(-1, 4, 4, 4, 4, 255, 255, 255, 255, false);
    fb.setCursorFromLayer(4, 4, -1, 0, 0, W, H);

    EXPECT_TRUE(fb.hasVisibleCursor());
    auto cur = fb.cursorSnapshot();
    EXPECT_EQ(cur.width, W);
    EXPECT_EQ(cur.height, H);
    auto pxAlpha = [&](int x, int y) -> uint8_t {
        return cur.bgra[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u + 3u];
    };
    auto pxBlue = [&](int x, int y) -> uint8_t {
        return cur.bgra[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u + 0u];
    };
    // Far exterior matte must be stripped to fully transparent (0,0,0,0)
    EXPECT_EQ(pxAlpha(0, 0), static_cast<uint8_t>(0));
    EXPECT_EQ(pxAlpha(11, 11), static_cast<uint8_t>(0));
    // 1 px outline around bright white block must be crisp dark (0,0,0,230)
    EXPECT_EQ(pxAlpha(3, 3), static_cast<uint8_t>(230));
    EXPECT_EQ(pxBlue(3, 3), static_cast<uint8_t>(0));
    EXPECT_EQ(pxAlpha(8, 5), static_cast<uint8_t>(230));
    // White foreground interior must remain untouched opaque white
    EXPECT_EQ(pxAlpha(5, 5), static_cast<uint8_t>(255));
    EXPECT_EQ(pxBlue(5, 5), static_cast<uint8_t>(255));

    // 2. Direct VNC setCursorRgba path must also strip opaque black matte
    std::vector<uint8_t> rgba(static_cast<size_t>(W) * static_cast<size_t>(H) * 4u, 0u);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const size_t o = (static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u;
            const bool inside = (x >= 4 && x < 8 && y >= 4 && y < 8);
            rgba[o + 0] = inside ? 255 : 0;
            rgba[o + 1] = inside ? 255 : 0;
            rgba[o + 2] = inside ? 255 : 0;
            rgba[o + 3] = 255;
        }
    }
    fb.setCursorRgba(4, 4, W, H, rgba.data());
    cur = fb.cursorSnapshot();
    EXPECT_EQ(cur.bgra[3], static_cast<uint8_t>(0));
    EXPECT_EQ(cur.bgra[(3u * W + 3u) * 4u + 3u], static_cast<uint8_t>(230));
    EXPECT_EQ(cur.bgra[(5u * W + 5u) * 4u + 3u], static_cast<uint8_t>(255));

    // 3. Cursor with existing alpha transparency must be left 100% untouched
    rgba[3] = 0; // Corner already transparent
    rgba[(0u * W + 1u) * 4u + 3u] = 255; // Adjacent black border pixel intentionally opaque
    fb.setCursorRgba(0, 0, W, H, rgba.data());
    cur = fb.cursorSnapshot();
    EXPECT_EQ(cur.bgra[3], static_cast<uint8_t>(0));
    EXPECT_EQ(cur.bgra[(0u * W + 1u) * 4u + 3u], static_cast<uint8_t>(255));

    // 4. Clearing cursor via invalid dimensions hides it cleanly
    fb.setCursorRgba(0, 0, 0, 0, nullptr);
    EXPECT_TRUE(!fb.hasVisibleCursor());
}

} // namespace

int main()
{
    runTest("JsonRoundTripAndSecurity", testJsonRoundTripAndSecurity);
    runTest("Base64AndUtf8", testBase64AndUtf8);
    runTest("CryptoSha256SecretsAndVncDes", testCryptoSha256SecretsAndVncDes);
    runTest("ZlibInflateAndHardening", testZlibInflateAndHardening);
    runTest("GuacParserStreamingAndLimits", testGuacParserStreamingAndLimits);
    runTest("GuacUrlNormalization", testGuacUrlNormalization);
    runTest("KeysymsAndSyncGovernor", testKeysymsAndSyncGovernor);
    runTest("FramebufferDamageAndGuacCompClear", testFramebufferDamageAndGuacCompClear);
    runTest("ConfigStorePinsAndProfiles", testConfigStorePinsAndProfiles);
    runTest("RfbHandshakeAndSecurityHardening", testRfbHandshakeAndSecurityHardening);
    runTest("GuacStatusMapping", testGuacStatusMapping);
    runTest("CredentialPromptAndAntiLoop", testCredentialPromptAndAntiLoop);
    runTest("GuacParserStopLimitsAndInternalOpcodes", testGuacParserStopLimitsAndInternalOpcodes);
    runTest("VaultAeadSecureStringAndCsprng", testVaultAeadSecureStringAndCsprng);
    runTest("ConfigStoreRememberedParamsAndPins", testConfigStoreRememberedParamsAndPins);
    runTest("FramebufferAutosizeRopsAndLimits", testFramebufferAutosizeRopsAndLimits);
    runTest("RfbRefusesSilentNoneDowngrade", testRfbRefusesSilentNoneDowngrade);
    runTest("DiagnosticLogRedaction", testDiagnosticLogRedaction);
    runTest("GuacSessionStreamIdsAndPreConnectSafety", testGuacSessionStreamIdsAndPreConnectSafety);
    runTest("OpaqueCursorMatteSanitization", testOpaqueCursorMatteSanitization);

    std::printf("\nResult: %d passed, %d failed\n", gPassed, gFailed);
    return (gFailed == 0) ? 0 : 1;
}
