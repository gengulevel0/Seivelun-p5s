// Seivelun Offline Asset Tool for Persona 5 Strikers (Steam PC)
// - Extracts & hashes all UI textures from ScreenLayout.rdb (+ optional system.rdb) using
//   the EXACT same canonical mip0 hash header as Seivelun runtime (src/mods/texture_hash.hpp)
// - Performs RGB edge-dilation + alpha separation for halo-free AI 4K upscaling
// - Recombines upscaled RGB + Alpha PNGs into crisp 4K RGBA PNGs ready for GPU BC7 DDS encoding

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "mods/texture_hash.hpp"
#include "deflate_inflate.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

// ============================================================================
// Koei Tecmo RDB v2 xorshift32 + chunked zlib decompression (verified from game.exe)
// ============================================================================
uint32_t ComputeKtidSeed(uint32_t ktid) noexcept {
    uint32_t seed = ~ktid;
    uint32_t rounds = (ktid >> 5) & 7u;
    if (rounds == 0) rounds = 1u;
    for (uint32_t i = 0; i < rounds; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
    }
    return seed;
}

void XorShiftDecrypt(uint8_t* buf, size_t len, uint32_t seed) noexcept {
    uint32_t s = seed;
    for (size_t i = 0; i < len; ++i) {
        buf[i] ^= static_cast<uint8_t>(s & 0xFFu);
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
    }
}

bool DecompressRdbPayload(const uint8_t* inner, size_t innerLen, uint32_t fileKtid,
                          uint64_t expectedUncompSize, std::vector<uint8_t>& out) {
    if (innerLen < 56 || std::memcmp(inner, "IDRK0000", 8) != 0) return false;

    uint64_t entrySz = 0, payloadSz = 0;
    uint32_t flags = 0;
    std::memcpy(&entrySz, inner + 8, 8);
    std::memcpy(&payloadSz, inner + 16, 8);
    std::memcpy(&flags, inner + 44, 4);

    if (entrySz > innerLen || payloadSz > entrySz) return false;
    size_t pos = static_cast<size_t>(entrySz - payloadSz);
    const size_t end = static_cast<size_t>(entrySz);

    const bool encrypted = (flags & 0x200000u) != 0;
    const bool compressed = (flags & 0x100000u) != 0;
    const uint32_t seed = encrypted ? ComputeKtidSeed(fileKtid) : 0u;

    out.clear();
    out.reserve(static_cast<size_t>(expectedUncompSize));

    if (!compressed) {
        out.assign(inner + pos, inner + end);
        if (encrypted) XorShiftDecrypt(out.data(), out.size(), seed);
        return true;
    }

    std::vector<uint8_t> chunkBuf;
    while (pos + 4 <= end && out.size() < expectedUncompSize) {
        uint8_t szBytes[4];
        std::memcpy(szBytes, inner + pos, 4);
        pos += 4;
        if (encrypted) XorShiftDecrypt(szBytes, 4, seed);

        uint32_t chunkSz = 0;
        std::memcpy(&chunkSz, szBytes, 4);
        if (chunkSz == 0 || pos + chunkSz > end) break;

        chunkBuf.assign(inner + pos, inner + pos + chunkSz);
        pos += chunkSz;
        if (encrypted) XorShiftDecrypt(chunkBuf.data(), chunkBuf.size(), seed);

        if (!p5s::tool::ZlibInflateAppend(chunkBuf.data(), chunkBuf.size(), out)) {
            return false;
        }
    }
    return out.size() == expectedUncompSize;
}

// ============================================================================
// Software BC3 (DXT5) & BC1 (DXT1) decoder -> straight 32-bit RGBA8
// ============================================================================
void DecodeRgb565(uint16_t c, uint8_t& r, uint8_t& g, uint8_t& b) noexcept {
    r = static_cast<uint8_t>(((c >> 11) & 31) * 255 / 31);
    g = static_cast<uint8_t>(((c >> 5)  & 63) * 255 / 63);
    b = static_cast<uint8_t>(( c        & 31) * 255 / 31);
}

void DecodeBc3ToRgba(const uint8_t* src, uint32_t width, uint32_t height, std::vector<uint8_t>& rgba) {
    rgba.assign(static_cast<size_t>(width) * height * 4u, 0);
    const uint32_t bxCount = (width + 3u) / 4u;
    const uint32_t byCount = (height + 3u) / 4u;

    for (uint32_t by = 0; by < byCount; ++by) {
        for (uint32_t bx = 0; bx < bxCount; ++bx) {
            const uint8_t* blk = src + (static_cast<size_t>(by) * bxCount + bx) * 16u;

            // Alpha block (bytes 0..7)
            uint8_t a[8];
            a[0] = blk[0];
            a[1] = blk[1];
            if (a[0] > a[1]) {
                for (int i = 1; i <= 6; ++i)
                    a[i + 1] = static_cast<uint8_t>(((7 - i) * a[0] + i * a[1] + 3) / 7);
            } else {
                for (int i = 1; i <= 4; ++i)
                    a[i + 1] = static_cast<uint8_t>(((5 - i) * a[0] + i * a[1] + 2) / 5);
                a[6] = 0;
                a[7] = 255;
            }
            uint64_t aBits = 0;
            for (int i = 0; i < 6; ++i) aBits |= static_cast<uint64_t>(blk[2 + i]) << (i * 8);

            // Color block (bytes 8..15)
            const uint16_t c0 = static_cast<uint16_t>(blk[8] | (blk[9] << 8));
            const uint16_t c1 = static_cast<uint16_t>(blk[10] | (blk[11] << 8));
            uint8_t rgb[4][3];
            DecodeRgb565(c0, rgb[0][0], rgb[0][1], rgb[0][2]);
            DecodeRgb565(c1, rgb[1][0], rgb[1][1], rgb[1][2]);
            for (int ch = 0; ch < 3; ++ch) {
                rgb[2][ch] = static_cast<uint8_t>((2 * rgb[0][ch] + rgb[1][ch] + 1) / 3);
                rgb[3][ch] = static_cast<uint8_t>((rgb[0][ch] + 2 * rgb[1][ch] + 1) / 3);
            }
            const uint32_t cBits = static_cast<uint32_t>(blk[12]) |
                                   (static_cast<uint32_t>(blk[13]) << 8) |
                                   (static_cast<uint32_t>(blk[14]) << 16) |
                                   (static_cast<uint32_t>(blk[15]) << 24);

            for (uint32_t py = 0; py < 4u; ++py) {
                const uint32_t y = by * 4u + py;
                if (y >= height) continue;
                for (uint32_t px = 0; px < 4u; ++px) {
                    const uint32_t x = bx * 4u + px;
                    if (x >= width) continue;
                    const uint32_t idx = py * 4u + px;
                    const uint32_t ci = (cBits >> (idx * 2u)) & 3u;
                    const uint32_t ai = static_cast<uint32_t>((aBits >> (idx * 3u)) & 7u);
                    uint8_t* dst = rgba.data() + (static_cast<size_t>(y) * width + x) * 4u;
                    dst[0] = rgb[ci][0];
                    dst[1] = rgb[ci][1];
                    dst[2] = rgb[ci][2];
                    dst[3] = a[ai];
                }
            }
        }
    }
}

void DecodeBgraToRgba(const uint8_t* src, uint32_t width, uint32_t height, std::vector<uint8_t>& rgba) {
    const size_t count = static_cast<size_t>(width) * height;
    rgba.resize(count * 4u);
    for (size_t i = 0; i < count; ++i) {
        rgba[i * 4 + 0] = src[i * 4 + 2]; // R
        rgba[i * 4 + 1] = src[i * 4 + 1]; // G
        rgba[i * 4 + 2] = src[i * 4 + 0]; // B
        rgba[i * 4 + 3] = src[i * 4 + 3]; // A
    }
}

// Iterative RGB edge dilation into transparent (A==0) pixels so AI upscaling has ZERO edge halos!
void DilateRgbIntoTransparent(std::vector<uint8_t>& rgbOut, const std::vector<uint8_t>& rgba,
                              uint32_t w, uint32_t h, int passes) {
    const size_t n = static_cast<size_t>(w) * h;
    rgbOut.resize(n * 3u);
    std::vector<uint8_t> valid(n, 0);
    std::vector<uint8_t> nextRgb(n * 3u);
    std::vector<uint8_t> nextValid(n, 0);

    for (size_t i = 0; i < n; ++i) {
        rgbOut[i * 3 + 0] = rgba[i * 4 + 0];
        rgbOut[i * 3 + 1] = rgba[i * 4 + 1];
        rgbOut[i * 3 + 2] = rgba[i * 4 + 2];
        valid[i] = (rgba[i * 4 + 3] > 0) ? 1 : 0;
    }

    static constexpr int kDx[8] = { -1, 0, 1, -1, 1, -1, 0, 1 };
    static constexpr int kDy[8] = { -1,-1,-1,  0, 0,  1, 1, 1 };

    for (int p = 0; p < passes; ++p) {
        nextRgb = rgbOut;
        nextValid = valid;
        bool anyFilled = false;
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const size_t idx = static_cast<size_t>(y) * w + x;
                if (valid[idx]) continue;
                uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                for (int d = 0; d < 8; ++d) {
                    const int nx = static_cast<int>(x) + kDx[d];
                    const int ny = static_cast<int>(y) + kDy[d];
                    if (nx < 0 || ny < 0 || nx >= static_cast<int>(w) || ny >= static_cast<int>(h)) continue;
                    const size_t nidx = static_cast<size_t>(ny) * w + static_cast<size_t>(nx);
                    if (valid[nidx]) {
                        sr += rgbOut[nidx * 3 + 0];
                        sg += rgbOut[nidx * 3 + 1];
                        sb += rgbOut[nidx * 3 + 2];
                        ++cnt;
                    }
                }
                if (cnt > 0) {
                    nextRgb[idx * 3 + 0] = static_cast<uint8_t>(sr / cnt);
                    nextRgb[idx * 3 + 1] = static_cast<uint8_t>(sg / cnt);
                    nextRgb[idx * 3 + 2] = static_cast<uint8_t>(sb / cnt);
                    nextValid[idx] = 1;
                    anyFilled = true;
                }
            }
        }
        rgbOut.swap(nextRgb);
        valid.swap(nextValid);
        if (!anyFilled) break;
    }
}

// ============================================================================
// WIC PNG Save & Load helpers (thread-local factory)
// ============================================================================
IWICImagingFactory* GetThreadWicFactory() {
    thread_local ComPtr<IWICImagingFactory> s_factory;
    if (!s_factory) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(s_factory.GetAddressOf()));
    }
    return s_factory.Get();
}

bool SavePng(const fs::path& path, uint32_t w, uint32_t h, const uint8_t* pixels,
             const WICPixelFormatGUID& pixFmt, uint32_t stride) {
    auto* fac = GetThreadWicFactory();
    if (!fac) return false;

    // Windows WIC PNG encoder natively expects BGR / BGRA (passing 24bppRGB or 32bppRGBA
    // silently negotiates down to 24bppBGR / 32bppBGRA without swapping channels!).
    std::vector<uint8_t> bgrBuf;
    const uint8_t* writePtr = pixels;
    WICPixelFormatGUID fmt = pixFmt;

    if (IsEqualGUID(pixFmt, GUID_WICPixelFormat24bppRGB)) {
        fmt = GUID_WICPixelFormat24bppBGR;
        const size_t total = static_cast<size_t>(stride) * h;
        bgrBuf.resize(total);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* sRow = pixels + static_cast<size_t>(y) * stride;
            uint8_t* dRow = bgrBuf.data() + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < w; ++x) {
                dRow[x * 3 + 0] = sRow[x * 3 + 2]; // B
                dRow[x * 3 + 1] = sRow[x * 3 + 1]; // G
                dRow[x * 3 + 2] = sRow[x * 3 + 0]; // R
            }
        }
        writePtr = bgrBuf.data();
    } else if (IsEqualGUID(pixFmt, GUID_WICPixelFormat32bppRGBA)) {
        fmt = GUID_WICPixelFormat32bppBGRA;
        const size_t total = static_cast<size_t>(stride) * h;
        bgrBuf.resize(total);
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* sRow = pixels + static_cast<size_t>(y) * stride;
            uint8_t* dRow = bgrBuf.data() + static_cast<size_t>(y) * stride;
            for (uint32_t x = 0; x < w; ++x) {
                dRow[x * 4 + 0] = sRow[x * 4 + 2]; // B
                dRow[x * 4 + 1] = sRow[x * 4 + 1]; // G
                dRow[x * 4 + 2] = sRow[x * 4 + 0]; // R
                dRow[x * 4 + 3] = sRow[x * 4 + 3]; // A
            }
        }
        writePtr = bgrBuf.data();
    }

    ComPtr<IWICStream> stream;
    if (FAILED(fac->CreateStream(stream.GetAddressOf()))) return false;
    if (FAILED(stream->InitializeFromFilename(path.wstring().c_str(), GENERIC_WRITE))) return false;

    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, enc.GetAddressOf()))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(enc->CreateNewFrame(frame.GetAddressOf(), nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    if (FAILED(frame->SetSize(w, h))) return false;

    if (FAILED(frame->SetPixelFormat(&fmt))) return false;
    if (FAILED(frame->WritePixels(h, stride, stride * h, const_cast<BYTE*>(writePtr)))) return false;
    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

bool LoadPngRgba(const fs::path& path, uint32_t targetW, uint32_t targetH,
                 uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba) {
    auto* fac = GetThreadWicFactory();
    if (!fac) return false;

    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(fac->CreateDecoderFromFilename(path.wstring().c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnLoad, dec.GetAddressOf()))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, frame.GetAddressOf()))) return false;

    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    if (w == 0 || h == 0) return false;

    ComPtr<IWICBitmapSource> src = frame;
    if (targetW > 0 && targetH > 0 && (w != targetW || h != targetH)) {
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(fac->CreateBitmapScaler(scaler.GetAddressOf()))) return false;
        if (FAILED(scaler->Initialize(src.Get(), targetW, targetH, WICBitmapInterpolationModeHighQualityCubic))) return false;
        src = scaler;
        w = targetW;
        h = targetH;
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(fac->CreateFormatConverter(conv.GetAddressOf()))) return false;
    if (FAILED(conv->Initialize(src.Get(), GUID_WICPixelFormat32bppRGBA,
                                WICBitmapDitherTypeNone, nullptr, 0.0f, WICBitmapPaletteTypeCustom))) return false;

    outW = w;
    outH = h;
    outRgba.resize(static_cast<size_t>(w) * h * 4u);
    return SUCCEEDED(conv->CopyPixels(nullptr, w * 4u, static_cast<UINT>(outRgba.size()), outRgba.data()));
}

// ============================================================================
// Command 1: extract-ui <motor_rsc_dir> <work_dir> [--limit N]
// ============================================================================
struct RdbTask {
    uint32_t fileKtid = 0;
    uint64_t uncompSize = 0;
    uint64_t binOffset = 0;
    uint32_t compSize = 0;
};

struct ManifestRow {
    uint64_t hash = 0;
    uint32_t ktid = 0;
    uint32_t subIdx = 0;
    uint32_t origW = 0;
    uint32_t origH = 0;
    uint32_t targetW = 0;
    uint32_t targetH = 0;
    uint8_t g1tFmt = 0;
    bool hasAlpha = false;
};

int CmdExtractUi(const fs::path& rscDir, const fs::path& workDir, int limitCount,
                 uint32_t filterKtid, uint32_t minMaxDim) {
    const fs::path rdbPath = rscDir / "ScreenLayout.rdb";
    const fs::path binPath = rscDir / "ScreenLayout.rdb.bin";

    std::ifstream rdbFile(rdbPath, std::ios::binary | std::ios::ate);
    if (!rdbFile.is_open()) {
        std::fprintf(stderr, "ERROR: Cannot open %s\n", rdbPath.string().c_str());
        return 1;
    }
    const size_t rdbLen = static_cast<size_t>(rdbFile.tellg());
    rdbFile.seekg(0);
    std::vector<uint8_t> rdb(rdbLen);
    rdbFile.read(reinterpret_cast<char*>(rdb.data()), static_cast<std::streamsize>(rdbLen));
    rdbFile.close();

    uint32_t hdrSize = 0, entryCount = 0;
    std::memcpy(&hdrSize, rdb.data() + 8, 4);
    std::memcpy(&entryCount, rdb.data() + 16, 4);

    std::vector<RdbTask> tasks;
    size_t pos = hdrSize;
    for (uint32_t i = 0; i < entryCount && pos + 48 <= rdbLen; ++i) {
        uint64_t entrySize = 0, strSize = 0, uncompSize = 0;
        uint32_t fileKtid = 0, typeKtid = 0;
        std::memcpy(&entrySize, rdb.data() + pos + 8, 8);
        std::memcpy(&strSize, rdb.data() + pos + 16, 8);
        std::memcpy(&uncompSize, rdb.data() + pos + 24, 8);
        std::memcpy(&fileKtid, rdb.data() + pos + 36, 4);
        std::memcpy(&typeKtid, rdb.data() + pos + 40, 4);

        if (typeKtid == 0xAFBEC60Cu) {
            if (filterKtid != 0 && fileKtid != filterKtid) {
                pos += static_cast<size_t>((entrySize + 3ULL) & ~3ULL);
                continue;
            }
            std::string loc(reinterpret_cast<const char*>(rdb.data() + pos + entrySize - strSize),
                            static_cast<size_t>(strSize));
            while (!loc.empty() && loc.back() == '\0') loc.pop_back();
            const size_t at = loc.find('@');
            if (at != std::string::npos) {
                const uint64_t binOff = std::stoull(loc.substr(0, at), nullptr, 16);
                std::string compPart = loc.substr(at + 1);
                const size_t amp = compPart.find('&');
                if (amp != std::string::npos) compPart.resize(amp);
                const uint32_t compSz = static_cast<uint32_t>(std::stoul(compPart, nullptr, 16));
                tasks.push_back({ fileKtid, uncompSize, binOff, compSz });
            }
        }
        pos += static_cast<size_t>((entrySize + 3ULL) & ~3ULL);
    }

    if (limitCount > 0 && static_cast<int>(tasks.size()) > limitCount) {
        tasks.resize(static_cast<size_t>(limitCount));
    }

    fs::create_directories(workDir / "rgb");
    fs::create_directories(workDir / "alpha");

    std::printf("[extract-ui] Found %zu G1T entries in ScreenLayout.rdb. Extracting with %u threads...\n",
                tasks.size(), std::thread::hardware_concurrency());

    // Load ScreenLayout.rdb.bin into memory (only 344 MB!) for blazing-fast lock-free parallel reads
    std::ifstream binFile(binPath, std::ios::binary | std::ios::ate);
    if (!binFile.is_open()) {
        std::fprintf(stderr, "ERROR: Cannot open %s\n", binPath.string().c_str());
        return 1;
    }
    const size_t binLen = static_cast<size_t>(binFile.tellg());
    binFile.seekg(0);
    std::vector<uint8_t> binData(binLen);
    binFile.read(reinterpret_cast<char*>(binData.data()), static_cast<std::streamsize>(binLen));
    binFile.close();

    std::atomic<size_t> nextIdx{0};
    std::atomic<uint32_t> exportedCount{0};
    std::atomic<uint32_t> skippedTiny{0};
    std::atomic<uint32_t> skippedDup{0};
    std::atomic<uint32_t> decompErrors{0};

    std::mutex outMutex;
    std::unordered_set<uint64_t> seenHashes;
    std::vector<ManifestRow> manifest;
    manifest.reserve(3000);

    const unsigned numThreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    std::vector<std::thread> workers;
    workers.reserve(numThreads);

    for (unsigned t = 0; t < numThreads; ++t) {
        workers.emplace_back([&]() {
            std::vector<uint8_t> g1t;
            std::vector<uint8_t> rgba;
            std::vector<uint8_t> rgbDilated;
            std::vector<uint8_t> alphaRgb;

            for (;;) {
                const size_t idx = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= tasks.size()) break;
                const auto& task = tasks[idx];
                if (task.binOffset + task.compSize > binData.size()) {
                    decompErrors.fetch_add(1);
                    continue;
                }
                if (!DecompressRdbPayload(binData.data() + task.binOffset, task.compSize,
                                          task.fileKtid, task.uncompSize, g1t)) {
                    decompErrors.fetch_add(1);
                    continue;
                }
                if (g1t.size() < 0x20 || std::memcmp(g1t.data(), "GT1G", 4) != 0) continue;

                uint32_t tblOff = 0, nTex = 0;
                std::memcpy(&tblOff, g1t.data() + 12, 4);
                std::memcpy(&nTex, g1t.data() + 16, 4);

                for (uint32_t s = 0; s < nTex; ++s) {
                    if (tblOff + s * 4u + 4u > g1t.size()) break;
                    uint32_t relOff = 0;
                    std::memcpy(&relOff, g1t.data() + tblOff + s * 4u, 4);
                    const size_t tp = static_cast<size_t>(tblOff) + relOff;
                    if (tp + 8 > g1t.size()) continue;

                    const uint8_t fmt = g1t[tp + 1];
                    const uint8_t dxdy = g1t[tp + 2];
                    const uint8_t extraFlag = g1t[tp + 7];

                    uint32_t w = 1u << (dxdy & 0xFu);
                    uint32_t h = 1u << ((dxdy >> 4) & 0xFu);
                    size_t dataOff = tp + 8;

                    if (extraFlag >= 0x10 && tp + 12 <= g1t.size()) {
                        uint32_t extSz = 0;
                        std::memcpy(&extSz, g1t.data() + tp + 8, 4);
                        if (extSz >= 0x14 && tp + 8 + 20 <= g1t.size()) {
                            uint32_t ew = 0, eh = 0;
                            std::memcpy(&ew, g1t.data() + tp + 8 + 12, 4);
                            std::memcpy(&eh, g1t.data() + tp + 8 + 16, 4);
                            if (ew > 0 && eh > 0) { w = ew; h = eh; }
                        }
                        dataOff = tp + 8 + extSz;
                    }

                    // Skip tiny placeholder/solid textures (< 32px) or already >= 8192px
                    if (w < 32 || h < 32 || std::max(w, h) >= 8192 ||
                        (minMaxDim > 0 && std::max(w, h) < minMaxDim)) {
                        skippedTiny.fetch_add(1);
                        continue;
                    }

                    DXGI_FORMAT dxgiFmt = DXGI_FORMAT_UNKNOWN;
                    if (fmt == 0x5B) dxgiFmt = DXGI_FORMAT_BC3_UNORM;
                    else if (fmt == 0x01) dxgiFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
                    else continue;

                    const auto layout = p5s::mods::GetFormatLayout(dxgiFmt);
                    uint32_t rowBytes = 0, numRows = 0;
                    p5s::mods::ComputeMipRowLayout(w, h, layout, rowBytes, numRows);
                    const size_t mip0Bytes = static_cast<size_t>(rowBytes) * numRows;
                    if (dataOff + mip0Bytes > g1t.size()) continue;

                    const uint64_t hash = p5s::mods::ComputeCanonicalMip0Hash(
                        w, h, layout, g1t.data() + dataOff, rowBytes
                    );
                    if (hash == 0) continue;

                    {
                        std::lock_guard<std::mutex> lock(outMutex);
                        if (!seenHashes.insert(hash).second) {
                            skippedDup.fetch_add(1);
                            continue;
                        }
                    }

                    // Decode to 32-bit RGBA
                    if (fmt == 0x5B) {
                        DecodeBc3ToRgba(g1t.data() + dataOff, w, h, rgba);
                    } else {
                        DecodeBgraToRgba(g1t.data() + dataOff, w, h, rgba);
                    }

                    // Detect whether texture has meaningful alpha
                    uint8_t minA = 255, maxA = 0;
                    const size_t pxCount = static_cast<size_t>(w) * h;
                    for (size_t p = 0; p < pxCount; ++p) {
                        const uint8_t a = rgba[p * 4 + 3];
                        if (a < minA) minA = a;
                        if (a > maxA) maxA = a;
                    }
                    // Skip completely blank/empty transparent sheets
                    if (maxA == 0) {
                        skippedTiny.fetch_add(1);
                        continue;
                    }

                    const bool hasAlpha = (minA < 252);
                    const uint32_t targetW = w * 2u;
                    const uint32_t targetH = h * 2u;

                    char hexName[32];
                    std::snprintf(hexName, sizeof(hexName), "%016llx.png", static_cast<unsigned long long>(hash));

                    if (hasAlpha) {
                        // Dilate RGB into transparent pixels (10 passes) so AI upscaler creates ZERO edge halos!
                        DilateRgbIntoTransparent(rgbDilated, rgba, w, h, 10);
                        SavePng(workDir / "rgb" / hexName, w, h, rgbDilated.data(), GUID_WICPixelFormat24bppRGB, w * 3u);

                        alphaRgb.resize(pxCount * 3u);
                        for (size_t p = 0; p < pxCount; ++p) {
                            const uint8_t a = rgba[p * 4 + 3];
                            alphaRgb[p * 3 + 0] = a;
                            alphaRgb[p * 3 + 1] = a;
                            alphaRgb[p * 3 + 2] = a;
                        }
                        SavePng(workDir / "alpha" / hexName, w, h, alphaRgb.data(), GUID_WICPixelFormat24bppRGB, w * 3u);
                    } else {
                        rgbDilated.resize(pxCount * 3u);
                        for (size_t p = 0; p < pxCount; ++p) {
                            rgbDilated[p * 3 + 0] = rgba[p * 4 + 0];
                            rgbDilated[p * 3 + 1] = rgba[p * 4 + 1];
                            rgbDilated[p * 3 + 2] = rgba[p * 4 + 2];
                        }
                        SavePng(workDir / "rgb" / hexName, w, h, rgbDilated.data(), GUID_WICPixelFormat24bppRGB, w * 3u);
                    }

                    {
                        std::lock_guard<std::mutex> lock(outMutex);
                        manifest.push_back({ hash, task.fileKtid, s, w, h, targetW, targetH, fmt, hasAlpha });
                    }
                    const uint32_t done = exportedCount.fetch_add(1) + 1;
                    if ((done % 250) == 0) {
                        std::printf("  Extracted %u UI textures...\n", done);
                    }
                }
            }
        });
    }

    for (auto& th : workers) th.join();

    // Write manifest.csv
    std::ofstream mf(workDir / "manifest.csv", std::ios::trunc);
    mf << "hash16,ktid,subIdx,origW,origH,targetW,targetH,g1tFmt,hasAlpha\n";
    for (const auto& r : manifest) {
        char line[160];
        std::snprintf(line, sizeof(line), "%016llx,0x%08x,%u,%u,%u,%u,%u,0x%02x,%d\n",
                      static_cast<unsigned long long>(r.hash), r.ktid, r.subIdx,
                      r.origW, r.origH, r.targetW, r.targetH, r.g1tFmt, r.hasAlpha ? 1 : 0);
        mf << line;
    }

    std::printf("[extract-ui] DONE! Exported=%u, SkippedTiny/Empty=%u, SkippedDup=%u, Errors=%u\n",
                exportedCount.load(), skippedTiny.load(), skippedDup.load(), decompErrors.load());
    return 0;
}

// ============================================================================
// Command 2: merge-rgba <work_dir>
// Merges work_dir/up_rgb/<hash>.png + work_dir/up_alpha/<hash>.png -> work_dir/merged_rgba/<hash>.png
// ============================================================================
int CmdMergeRgba(const fs::path& workDir) {
    std::ifstream mf(workDir / "manifest.csv");
    if (!mf.is_open()) {
        std::fprintf(stderr, "ERROR: Cannot open manifest.csv in %s\n", workDir.string().c_str());
        return 1;
    }

    struct MergeTask {
        std::string hash16;
        uint32_t targetW = 0;
        uint32_t targetH = 0;
        bool hasAlpha = false;
    };
    std::vector<MergeTask> tasks;
    std::string line;
    std::getline(mf, line); // header
    while (std::getline(mf, line)) {
        if (line.empty()) continue;
        std::stringstream ss(line);
        std::string tok;
        std::vector<std::string> cols;
        while (std::getline(ss, tok, ',')) cols.push_back(tok);
        if (cols.size() < 9) continue;
        tasks.push_back({
            cols[0],
            static_cast<uint32_t>(std::stoul(cols[5])),
            static_cast<uint32_t>(std::stoul(cols[6])),
            (cols[8] == "1")
        });
    }

    fs::create_directories(workDir / "merged_rgba");
    std::printf("[merge-rgba] Merging %zu upscaled UI textures into 4K RGBA PNGs...\n", tasks.size());

    std::atomic<size_t> nextIdx{0};
    std::atomic<uint32_t> mergedOk{0};
    std::atomic<uint32_t> mergeFail{0};

    const unsigned numThreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    std::vector<std::thread> workers;
    for (unsigned t = 0; t < numThreads; ++t) {
        workers.emplace_back([&]() {
            std::vector<uint8_t> rgbBuf, aBuf;
            for (;;) {
                const size_t i = nextIdx.fetch_add(1, std::memory_order_relaxed);
                if (i >= tasks.size()) break;
                const auto& tk = tasks[i];
                const std::string fname = tk.hash16 + ".png";
                const fs::path rgbPath = workDir / "up_rgb" / fname;
                const fs::path alphaPath = workDir / "up_alpha" / fname;
                const fs::path outPath = workDir / "merged_rgba" / fname;

                uint32_t w = 0, h = 0;
                if (!LoadPngRgba(rgbPath, tk.targetW, tk.targetH, w, h, rgbBuf)) {
                    mergeFail.fetch_add(1);
                    continue;
                }

                if (tk.hasAlpha) {
                    uint32_t aw = 0, ah = 0;
                    if (LoadPngRgba(alphaPath, w, h, aw, ah, aBuf) && aw == w && ah == h) {
                        const size_t pxCount = static_cast<size_t>(w) * h;
                        for (size_t p = 0; p < pxCount; ++p) {
                            // Use green channel of grayscale upscaled alpha
                            rgbBuf[p * 4 + 3] = aBuf[p * 4 + 1];
                        }
                    }
                } else {
                    const size_t pxCount = static_cast<size_t>(w) * h;
                    for (size_t p = 0; p < pxCount; ++p) {
                        rgbBuf[p * 4 + 3] = 255;
                    }
                }

                if (SavePng(outPath, w, h, rgbBuf.data(), GUID_WICPixelFormat32bppRGBA, w * 4u)) {
                    const uint32_t done = mergedOk.fetch_add(1) + 1;
                    if ((done % 250) == 0) std::printf("  Merged %u textures...\n", done);
                } else {
                    mergeFail.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : workers) th.join();

    std::printf("[merge-rgba] DONE! Merged=%u, Failed=%u\n", mergedOk.load(), mergeFail.load());
    return (mergeFail.load() == 0) ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("Usage:\n");
        std::printf("  p5s_asset_tool extract-ui <motor_rsc_dir> <work_dir> [--limit N] [--ktid 0xHEX] [--min-maxdim N]\n");
        std::printf("  p5s_asset_tool merge-rgba <work_dir>\n");
        return 1;
    }

    const std::string cmd = argv[1];
    if (cmd == "extract-ui" && argc >= 4) {
        int limit = 0;
        uint32_t filterKtid = 0;
        uint32_t minMaxDim = 0;
        for (int i = 4; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--limit" && i + 1 < argc) {
                limit = std::stoi(argv[++i]);
            } else if (arg == "--ktid" && i + 1 < argc) {
                filterKtid = static_cast<uint32_t>(std::stoul(argv[++i], nullptr, 0));
            } else if (arg == "--min-maxdim" && i + 1 < argc) {
                minMaxDim = static_cast<uint32_t>(std::stoul(argv[++i], nullptr, 10));
            }
        }
        return CmdExtractUi(argv[2], argv[3], limit, filterKtid, minMaxDim);
    }
    if (cmd == "merge-rgba" && argc >= 3) {
        return CmdMergeRgba(argv[2]);
    }

    std::fprintf(stderr, "Unknown command: %s\n", cmd.c_str());
    return 1;
}
