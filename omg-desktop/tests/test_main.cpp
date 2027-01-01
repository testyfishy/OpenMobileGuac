#include "core/ConfigStore.h"
#include "core/Crypto.h"
#include "core/Json.h"
#include "core/Keysyms.h"
#include "core/SyncGovernor.h"
#include "core/Utf8.h"
#include "core/ZlibInflate.h"
#include "net/GuacApi.h"
#include "net/GuacParser.h"
#include "net/RfbClient.h"
#include "render/Framebuffer.h"

#include <cstdio>
#include <cstring>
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

    // OS-protected secret round-trip (DPAPI on Windows, Encrypt-then-MAC AES+HMAC on macOS)
    auto enc = omg::protectSecretToBase64("super-secret-password!");
    EXPECT_TRUE(enc.has_value() && !enc->empty());
    auto dec = omg::unprotectSecretFromBase64(*enc);
    EXPECT_TRUE(dec.has_value());
    EXPECT_EQ(*dec, std::string("super-secret-password!"));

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

    // Fixed Huffman compressed "AAAA" (zlib header 78 9c, fixed block, 'A', match len=3 dist=1, EOB)
    const uint8_t fixedZlib[] = {0x78, 0x9C, 0x73, 0x74, 0x84, 0x00, 0x00, 0x02, 0x14, 0x01, 0x05};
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
    EXPECT_TRUE(cands.size() >= 2);
    EXPECT_EQ(cands[0], std::string("https://home.example.ts.net:8459/guacamole/"));
    EXPECT_EQ(cands[1], std::string("https://home.example.ts.net:8459/"));

    const std::string ws = omg::buildGuacWebSocketUrl(
        "https://host.local/guacamole/", "tok123", "1", "postgresql", 1920, 1080, 144, true);
    EXPECT_TRUE(ws.rfind("wss://host.local/guacamole/websocket-tunnel?", 0) == 0);
    EXPECT_TRUE(ws.find("GUAC_WIDTH=1920") != std::string::npos);
    EXPECT_TRUE(ws.find("GUAC_DPI=144") != std::string::npos);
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

    std::printf("\nResult: %d passed, %d failed\n", gPassed, gFailed);
    return (gFailed == 0) ? 0 : 1;
}
