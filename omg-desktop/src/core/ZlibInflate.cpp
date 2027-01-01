#include "core/ZlibInflate.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace omg {

namespace {

constexpr uint8_t kClOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
};

constexpr uint16_t kLenBase[29] = {
    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
};

constexpr uint8_t kLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
};

constexpr uint16_t kDistBase[30] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
};

constexpr uint8_t kDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
};

uint32_t reverseBits10(uint32_t v) noexcept
{
    uint32_t r = 0;
    for (int i = 0; i < 10; ++i) {
        r = (r << 1) | (v & 1u);
        v >>= 1;
    }
    return r;
}

uint32_t adler32(const uint8_t* data, size_t len) noexcept
{
    uint32_t s1 = 1;
    uint32_t s2 = 0;
    for (size_t i = 0; i < len; ++i) {
        s1 = (s1 + data[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    return (s2 << 16) | s1;
}

} // namespace

bool ZlibInflater::HuffmanTable::build(const uint8_t* lengths, int numSymbols)
{
    std::memset(counts, 0, sizeof(counts));
    std::memset(fast, 0, sizeof(fast));
    maxBits = 0;

    for (int i = 0; i < numSymbols; ++i) {
        const uint8_t len = lengths[i];
        if (len > 15) return false;
        if (len > 0) {
            counts[len]++;
            if (len > maxBits) maxBits = len;
        }
    }

    if (maxBits == 0) {
        return true;
    }

    // Kraft inequality check: reject over-subscribed Huffman trees
    int left = 1;
    for (int bits = 1; bits <= maxBits; ++bits) {
        left = (left << 1) - static_cast<int>(counts[bits]);
        if (left < 0) return false;
    }

    uint16_t offsets[16]{};
    uint16_t total = 0;
    for (int bits = 1; bits <= 15; ++bits) {
        offsets[bits] = total;
        total = static_cast<uint16_t>(total + counts[bits]);
    }
    if (total > 320) return false;

    uint16_t nextOff[16]{};
    std::memcpy(nextOff, offsets, sizeof(offsets));
    for (int sym = 0; sym < numSymbols; ++sym) {
        const uint8_t len = lengths[sym];
        if (len > 0) {
            symbols[nextOff[len]++] = static_cast<uint16_t>(sym);
        }
    }

    uint32_t code = 0;
    int symIdx = 0;
    for (int bits = 1; bits <= maxBits; ++bits) {
        code <<= 1;
        const int cnt = counts[bits];
        if (bits <= kFastBits) {
            const int shift = kFastBits - bits;
            const uint32_t step = 1u << bits;
            for (int i = 0; i < cnt; ++i) {
                const uint32_t sym = symbols[symIdx++];
                const uint32_t entry = (static_cast<uint32_t>(bits) << 16) | sym;
                const uint32_t rev = reverseBits10(code << shift) & (step - 1u);
                for (uint32_t fill = rev; fill < kFastSize; fill += step) {
                    fast[fill] = entry;
                }
                ++code;
            }
        } else {
            symIdx += cnt;
            code += static_cast<uint32_t>(cnt);
        }
    }
    return true;
}

bool ZlibInflater::BitReader::decodeSymbol(const HuffmanTable& table, int& outSym) noexcept
{
    if (bitCount < 15) {
        refill();
    }
    if (bitCount == 0) {
        return false;
    }

    const uint32_t entry = table.fast[bitBuf & HuffmanTable::kFastMask];
    if (entry != 0) {
        const int len = static_cast<int>(entry >> 16);
        if (bitCount < len) {
            return false;
        }
        bitBuf >>= len;
        bitCount -= len;
        outSym = static_cast<int>(entry & 0xFFFFu);
        return true;
    }

    // Slow path for codes > 10 bits (up to 15 bits)
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= table.maxBits; ++len) {
        if (bitCount == 0) {
            refill();
            if (bitCount == 0) return false;
        }
        code = (code << 1) | static_cast<int>(bitBuf & 1u);
        bitBuf >>= 1;
        --bitCount;
        const int count = table.counts[len];
        if (code - count < first) {
            outSym = table.symbols[index + (code - first)];
            return true;
        }
        index += count;
        first = (first + count) << 1;
    }
    return false;
}

const ZlibInflater::HuffmanTable& ZlibInflater::fixedLitTable()
{
    static const HuffmanTable table = [] {
        HuffmanTable t;
        uint8_t lens[288];
        for (int i = 0; i < 144; ++i) lens[i] = 8;
        for (int i = 144; i < 256; ++i) lens[i] = 9;
        for (int i = 256; i < 280; ++i) lens[i] = 7;
        for (int i = 280; i < 288; ++i) lens[i] = 8;
        t.build(lens, 288);
        return t;
    }();
    return table;
}

const ZlibInflater::HuffmanTable& ZlibInflater::fixedDistTable()
{
    static const HuffmanTable table = [] {
        HuffmanTable t;
        uint8_t lens[32];
        std::memset(lens, 5, sizeof(lens));
        t.build(lens, 32);
        return t;
    }();
    return table;
}

ZlibInflater::ZlibInflater()
{
    window_.reserve(kWindowSize * 2);
}

void ZlibInflater::reset()
{
    headerParsed_ = false;
    finished_ = false;
    window_.clear();
}

bool ZlibInflater::inflate(
    const uint8_t* input,
    size_t inputLen,
    std::vector<uint8_t>& out,
    size_t maxOutputBytes)
{
    if (!input || inputLen == 0) {
        return true;
    }
    if (finished_) {
        return false;
    }

    size_t startPos = 0;
    if (!headerParsed_) {
        if (inputLen < 2) return false;
        const uint8_t cmf = input[0];
        const uint8_t flg = input[1];
        if ((cmf & 0x0Fu) != 8u || (((static_cast<uint32_t>(cmf) << 8) | flg) % 31u) != 0u) {
            return false;
        }
        startPos = 2;
        if ((flg & 0x20u) != 0u) {
            if (inputLen < 6) return false;
            startPos = 6;
        }
        headerParsed_ = true;
    }

    BitReader br;
    br.data = input;
    br.len = inputLen;
    br.pos = startPos;

    const size_t historySize = window_.size();
    std::vector<uint8_t>& buf = window_;
    const size_t outStart = historySize;
    auto rollback = [&]() {
        buf.resize(historySize);
        return false;
    };

    while (!finished_) {
        if (!br.ensureBits(3)) {
            break; // End of Z_SYNC_FLUSH chunk
        }
        const uint32_t bfinal = br.readBits(1);
        const uint32_t btype = br.readBits(2);

        if (btype == 0) {
            br.alignToByte();
            // Return remaining buffered full bytes back to pos
            const size_t unreadBytes = static_cast<size_t>(br.bitCount / 8);
            br.pos -= unreadBytes;
            br.bitBuf = 0;
            br.bitCount = 0;

            if (br.pos + 4 > br.len) return rollback();
            const uint16_t len = static_cast<uint16_t>(br.data[br.pos] | (br.data[br.pos + 1] << 8));
            const uint16_t nlen = static_cast<uint16_t>(br.data[br.pos + 2] | (br.data[br.pos + 3] << 8));
            br.pos += 4;
            if (static_cast<uint16_t>(len ^ 0xFFFFu) != nlen) return rollback();
            if (br.pos + len > br.len) return rollback();
            if ((buf.size() - outStart) + len > maxOutputBytes) return rollback();

            if (len > 0) {
                const size_t oldSz = buf.size();
                buf.resize(oldSz + len);
                std::memcpy(buf.data() + oldSz, br.data + br.pos, len);
                br.pos += len;
            }
            if (bfinal) finished_ = true;
            // Z_SYNC_FLUSH ends with an empty stored block (len == 0) at byte boundary.
            if (len == 0 && br.pos >= br.len) {
                break;
            }
            continue;
        }

        const HuffmanTable* litTbl = nullptr;
        const HuffmanTable* distTbl = nullptr;

        if (btype == 1) {
            litTbl = &fixedLitTable();
            distTbl = &fixedDistTable();
        } else if (btype == 2) {
            if (!br.ensureBits(14)) return rollback();
            const int hlit = static_cast<int>(br.readBits(5)) + 257;
            const int hdist = static_cast<int>(br.readBits(5)) + 1;
            const int hclen = static_cast<int>(br.readBits(4)) + 4;
            if (hlit > 286 || hdist > 32) return rollback();

            uint8_t clLens[19]{};
            for (int i = 0; i < hclen; ++i) {
                if (!br.ensureBits(3)) return rollback();
                clLens[kClOrder[i]] = static_cast<uint8_t>(br.readBits(3));
            }
            if (!clTable_.build(clLens, 19)) return rollback();

            uint8_t allLens[320]{};
            const int totalCodes = hlit + hdist;
            int idx = 0;
            while (idx < totalCodes) {
                int sym = 0;
                if (!br.decodeSymbol(clTable_, sym)) return rollback();
                if (sym < 16) {
                    allLens[idx++] = static_cast<uint8_t>(sym);
                } else if (sym == 16) {
                    if (idx == 0 || !br.ensureBits(2)) return rollback();
                    const int rep = static_cast<int>(br.readBits(2)) + 3;
                    if (idx + rep > totalCodes) return rollback();
                    const uint8_t prev = allLens[idx - 1];
                    for (int r = 0; r < rep; ++r) allLens[idx++] = prev;
                } else if (sym == 17) {
                    if (!br.ensureBits(3)) return rollback();
                    const int rep = static_cast<int>(br.readBits(3)) + 3;
                    if (idx + rep > totalCodes) return rollback();
                    for (int r = 0; r < rep; ++r) allLens[idx++] = 0;
                } else if (sym == 18) {
                    if (!br.ensureBits(7)) return rollback();
                    const int rep = static_cast<int>(br.readBits(7)) + 11;
                    if (idx + rep > totalCodes) return rollback();
                    for (int r = 0; r < rep; ++r) allLens[idx++] = 0;
                } else {
                    return rollback();
                }
            }

            if (!dynLit_.build(allLens, hlit)) return rollback();
            if (!dynDist_.build(allLens + hlit, hdist)) return rollback();
            litTbl = &dynLit_;
            distTbl = &dynDist_;
        } else {
            return rollback();
        }

        while (true) {
            int sym = 0;
            if (!br.decodeSymbol(*litTbl, sym)) return rollback();
            if (sym < 256) {
                if ((buf.size() - outStart) + 1 > maxOutputBytes) return rollback();
                buf.push_back(static_cast<uint8_t>(sym));
            } else if (sym == 256) {
                break;
            } else {
                const int lenIdx = sym - 257;
                if (lenIdx < 0 || lenIdx >= 29) return rollback();
                const uint8_t extraL = kLenExtra[lenIdx];
                if (extraL > 0 && !br.ensureBits(extraL)) return rollback();
                const size_t length = static_cast<size_t>(kLenBase[lenIdx]) + br.readBits(extraL);

                int dSym = 0;
                if (!br.decodeSymbol(*distTbl, dSym)) return rollback();
                if (dSym < 0 || dSym >= 30) return rollback();
                const uint8_t extraD = kDistExtra[dSym];
                if (extraD > 0 && !br.ensureBits(extraD)) return rollback();
                const size_t dist = static_cast<size_t>(kDistBase[dSym]) + br.readBits(extraD);

                if (dist == 0 || dist > buf.size()) return rollback();
                if ((buf.size() - outStart) + length > maxOutputBytes) return rollback();

                const size_t writePos = buf.size();
                buf.resize(writePos + length);
                uint8_t* dst = buf.data() + writePos;
                const uint8_t* src = dst - dist;
                if (dist == 1) {
                    std::memset(dst, src[0], length);
                } else if (dist >= length) {
                    std::memcpy(dst, src, length);
                } else {
                    for (size_t k = 0; k < length; ++k) {
                        dst[k] = src[k];
                    }
                }
            }
        }

        if (bfinal) {
            finished_ = true;
        }
    }

    const size_t produced = buf.size() - outStart;
    if (produced > 0) {
        const size_t prevOut = out.size();
        out.resize(prevOut + produced);
        std::memcpy(out.data() + prevOut, buf.data() + outStart, produced);
    }

    // Retain at most the last 32 KiB as persistent sliding dictionary for the next chunk.
    if (buf.size() > kWindowSize) {
        const size_t keepStart = buf.size() - kWindowSize;
        std::memmove(buf.data(), buf.data() + keepStart, kWindowSize);
        buf.resize(kWindowSize);
        if (buf.capacity() > 4u * 1024u * 1024u) {
            buf.shrink_to_fit();
        }
    }
    return true;
}

std::vector<uint8_t> deflateStoredZlib(const uint8_t* data, size_t len)
{
    std::vector<uint8_t> out;
    out.reserve(len + (len / 65535 + 1) * 5 + 6);
    // Standard zlib header (CMF=0x78, FLG=0x01)
    out.push_back(0x78);
    out.push_back(0x01);

    size_t offset = 0;
    do {
        const size_t chunk = std::min<size_t>(len - offset, 65535);
        const bool isFinal = (offset + chunk >= len);
        out.push_back(isFinal ? 0x01 : 0x00);
        const uint16_t l = static_cast<uint16_t>(chunk);
        const uint16_t nl = static_cast<uint16_t>(~l);
        out.push_back(static_cast<uint8_t>(l & 0xFFu));
        out.push_back(static_cast<uint8_t>(l >> 8));
        out.push_back(static_cast<uint8_t>(nl & 0xFFu));
        out.push_back(static_cast<uint8_t>(nl >> 8));
        if (chunk > 0) {
            out.insert(out.end(), data + offset, data + offset + chunk);
        }
        offset += chunk;
    } while (offset < len);

    const uint32_t sum = adler32(data, len);
    out.push_back(static_cast<uint8_t>((sum >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((sum >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((sum >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(sum & 0xFFu));
    return out;
}

} // namespace omg
