#pragma once

// Clean, self-contained RFC-1951 DEFLATE / ZLIB decompressor (no external zlib dependency).
// Handles stored blocks (type 0), fixed Huffman (type 1), and dynamic Huffman (type 2).

#include <cstdint>
#include <cstring>
#include <vector>

namespace p5s::tool {

namespace detail {

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t bytePos = 0;
    uint64_t bitBuf = 0;
    int bitCount = 0;

    void Refill() noexcept {
        while (bitCount <= 56 && bytePos < size) {
            bitBuf |= static_cast<uint64_t>(data[bytePos++]) << bitCount;
            bitCount += 8;
        }
    }

    uint32_t ReadBits(int n) noexcept {
        if (n == 0) return 0;
        if (bitCount < n) Refill();
        const uint32_t v = static_cast<uint32_t>(bitBuf & ((1ULL << n) - 1ULL));
        bitBuf >>= n;
        bitCount -= n;
        return v;
    }

    void AlignToByte() noexcept {
        const int drop = bitCount & 7;
        bitBuf >>= drop;
        bitCount -= drop;
    }

    bool ReadAlignedBytes(uint8_t* dst, size_t n) noexcept {
        AlignToByte();
        while (n > 0 && bitCount >= 8) {
            *dst++ = static_cast<uint8_t>(bitBuf & 0xFFu);
            bitBuf >>= 8;
            bitCount -= 8;
            --n;
        }
        if (bytePos + n > size) return false;
        if (n > 0) {
            std::memcpy(dst, data + bytePos, n);
            bytePos += n;
        }
        return true;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    int counts[kMaxBits + 1] = {};
    int symbols[288] = {};

    bool Build(const int* lengths, int numSymbols) noexcept {
        std::memset(counts, 0, sizeof(counts));
        for (int i = 0; i < numSymbols; ++i) {
            if (lengths[i] < 0 || lengths[i] > kMaxBits) return false;
            counts[lengths[i]]++;
        }
        if (counts[0] == numSymbols) return true;

        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= counts[len];
            if (left < 0) return false;
        }

        int offs[kMaxBits + 1] = {};
        for (int len = 1; len < kMaxBits; ++len) {
            offs[len + 1] = offs[len] + counts[len];
        }
        for (int sym = 0; sym < numSymbols; ++sym) {
            if (lengths[sym] != 0) {
                symbols[offs[lengths[sym]]++] = sym;
            }
        }
        return true;
    }

    int Decode(BitReader& br) const noexcept {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            code |= static_cast<int>(br.ReadBits(1));
            const int count = counts[len];
            if (code - count < first) {
                return symbols[index + (code - first)];
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return -1;
    }
};

inline bool InflateBlock(BitReader& br, const HuffTable& litLen, const HuffTable& distTbl, std::vector<uint8_t>& out) {
    static constexpr int kLenBase[29] = {
        3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
    };
    static constexpr int kLenExtra[29] = {
        0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
    };
    static constexpr int kDistBase[30] = {
        1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
        1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
    };
    static constexpr int kDistExtra[30] = {
        0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
    };

    for (;;) {
        const int sym = litLen.Decode(br);
        if (sym < 0) return false;
        if (sym < 256) {
            out.push_back(static_cast<uint8_t>(sym));
        } else if (sym == 256) {
            return true;
        } else {
            const int lenIdx = sym - 257;
            if (lenIdx < 0 || lenIdx >= 29) return false;
            const int length = kLenBase[lenIdx] + static_cast<int>(br.ReadBits(kLenExtra[lenIdx]));

            const int distSym = distTbl.Decode(br);
            if (distSym < 0 || distSym >= 30) return false;
            const int dist = kDistBase[distSym] + static_cast<int>(br.ReadBits(kDistExtra[distSym]));
            if (dist <= 0 || static_cast<size_t>(dist) > out.size()) return false;

            const size_t start = out.size() - static_cast<size_t>(dist);
            out.reserve(out.size() + static_cast<size_t>(length));
            for (int i = 0; i < length; ++i) {
                out.push_back(out[start + static_cast<size_t>(i)]);
            }
        }
    }
}

} // namespace detail

inline bool ZlibInflateAppend(const uint8_t* src, size_t srcSize, std::vector<uint8_t>& out) {
    if (!src || srcSize < 6) return false;
    // Skip 2-byte zlib header (CMF, FLG)
    detail::BitReader br{ src + 2, srcSize - 2, 0, 0, 0 };

    static bool s_fixedInit = false;
    static detail::HuffTable s_fixedLit;
    static detail::HuffTable s_fixedDist;
    if (!s_fixedInit) {
        int litLens[288];
        for (int i = 0; i <= 143; ++i) litLens[i] = 8;
        for (int i = 144; i <= 255; ++i) litLens[i] = 9;
        for (int i = 256; i <= 279; ++i) litLens[i] = 7;
        for (int i = 280; i <= 287; ++i) litLens[i] = 8;
        int distLens[32];
        for (int i = 0; i < 32; ++i) distLens[i] = 5;
        s_fixedLit.Build(litLens, 288);
        s_fixedDist.Build(distLens, 32);
        s_fixedInit = true;
    }

    static constexpr int kOrder[19] = { 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15 };

    for (;;) {
        const uint32_t bfinal = br.ReadBits(1);
        const uint32_t btype = br.ReadBits(2);
        if (btype == 0) {
            uint8_t hdr[4];
            if (!br.ReadAlignedBytes(hdr, 4)) return false;
            const uint16_t len = static_cast<uint16_t>(hdr[0] | (hdr[1] << 8));
            const uint16_t nlen = static_cast<uint16_t>(hdr[2] | (hdr[3] << 8));
            if (static_cast<uint16_t>(~len) != nlen) return false;
            const size_t prev = out.size();
            out.resize(prev + len);
            if (len > 0 && !br.ReadAlignedBytes(out.data() + prev, len)) return false;
        } else if (btype == 1) {
            if (!detail::InflateBlock(br, s_fixedLit, s_fixedDist, out)) return false;
        } else if (btype == 2) {
            const int hlit  = static_cast<int>(br.ReadBits(5)) + 257;
            const int hdist = static_cast<int>(br.ReadBits(5)) + 1;
            const int hclen = static_cast<int>(br.ReadBits(4)) + 4;
            if (hlit > 286 || hdist > 30) return false;

            int codeLens[19] = {};
            for (int i = 0; i < hclen; ++i) {
                codeLens[kOrder[i]] = static_cast<int>(br.ReadBits(3));
            }
            detail::HuffTable codeTbl;
            if (!codeTbl.Build(codeLens, 19)) return false;

            int lengths[320] = {};
            int idx = 0;
            const int total = hlit + hdist;
            while (idx < total) {
                const int sym = codeTbl.Decode(br);
                if (sym < 0) return false;
                if (sym < 16) {
                    lengths[idx++] = sym;
                } else {
                    int repLen = 0;
                    int repVal = 0;
                    if (sym == 16) {
                        if (idx == 0) return false;
                        repVal = lengths[idx - 1];
                        repLen = 3 + static_cast<int>(br.ReadBits(2));
                    } else if (sym == 17) {
                        repLen = 3 + static_cast<int>(br.ReadBits(3));
                    } else if (sym == 18) {
                        repLen = 11 + static_cast<int>(br.ReadBits(7));
                    } else {
                        return false;
                    }
                    if (idx + repLen > total) return false;
                    while (repLen-- > 0) lengths[idx++] = repVal;
                }
            }

            detail::HuffTable litTbl, distTbl;
            if (!litTbl.Build(lengths, hlit)) return false;
            if (!distTbl.Build(lengths + hlit, hdist)) return false;
            if (!detail::InflateBlock(br, litTbl, distTbl, out)) return false;
        } else {
            return false;
        }

        if (bfinal) break;
    }
    return true;
}

} // namespace p5s::tool
