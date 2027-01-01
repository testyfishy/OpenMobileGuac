#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace omg {

// Synchronous RFC 1950 (zlib) + RFC 1951 (DEFLATE) persistent-dictionary inflater.
// Designed for RFB/VNC ZRLE (1 persistent stream) and Tight (4 persistent resettable streams)
// using Z_SYNC_FLUSH boundaries and a 32 KiB sliding window. Zero external dependencies.
class ZlibInflater {
public:
    ZlibInflater();

    void reset();

    // Inflates a compressed chunk (including zlib header on the very first call after reset)
    // and appends the decompressed bytes to `out`. Returns false on corrupt stream.
    bool inflate(const uint8_t* input, size_t inputLen, std::vector<uint8_t>& out,
                 size_t maxOutputBytes = 64u * 1024u * 1024u);

private:
    struct HuffmanTable {
        static constexpr int kFastBits = 10;
        static constexpr int kFastSize = 1 << kFastBits;
        static constexpr uint32_t kFastMask = kFastSize - 1;

        uint32_t fast[kFastSize]{};
        uint16_t counts[16]{};
        uint16_t symbols[320]{};
        int maxBits = 0;

        bool build(const uint8_t* lengths, int numSymbols);
    };

    struct BitReader {
        const uint8_t* data = nullptr;
        size_t len = 0;
        size_t pos = 0;
        uint64_t bitBuf = 0;
        int bitCount = 0;

        void refill() noexcept
        {
            while (bitCount <= 56 && pos < len) {
                bitBuf |= static_cast<uint64_t>(data[pos++]) << bitCount;
                bitCount += 8;
            }
        }

        bool ensureBits(int n) noexcept
        {
            if (bitCount < n) {
                refill();
            }
            return bitCount >= n;
        }

        uint32_t readBits(int n) noexcept
        {
            if (n == 0) return 0;
            if (bitCount < n) refill();
            const uint32_t v = static_cast<uint32_t>(bitBuf & ((1ULL << n) - 1ULL));
            bitBuf >>= n;
            bitCount -= n;
            return v;
        }

        void alignToByte() noexcept
        {
            const int drop = bitCount & 7;
            bitBuf >>= drop;
            bitCount -= drop;
        }

        bool decodeSymbol(const HuffmanTable& table, int& outSym) noexcept;
    };

    static const HuffmanTable& fixedLitTable();
    static const HuffmanTable& fixedDistTable();

    static constexpr size_t kWindowSize = 32768;

    bool headerParsed_ = false;
    bool finished_ = false;
    std::vector<uint8_t> window_; // Flat buffer: [0..windowLen_) holds up to 32 KiB sliding history
    HuffmanTable dynLit_;
    HuffmanTable dynDist_;
    HuffmanTable clTable_;
};

// Wraps uncompressed bytes in a valid RFC 1950 zlib stored block (used by ExtendedClipboard).
std::vector<uint8_t> deflateStoredZlib(const uint8_t* data, size_t len);

} // namespace omg
