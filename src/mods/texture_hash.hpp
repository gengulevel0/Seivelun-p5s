#pragma once

#include <dxgiformat.h>
#include <cstdint>
#include <cstddef>
#include <cstring>

namespace p5s::mods {

struct FormatLayout {
    bool supported = false;
    bool blockCompressed = false;
    uint32_t bytesPerUnit = 0; // bytes per pixel (uncompressed) or bytes per 4x4 block (BC)
};

inline FormatLayout GetFormatLayout(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            return { true, true, 8u };

        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return { true, true, 16u };

        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            return { true, false, 4u };

        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_A8_UNORM:
            return { true, false, 1u };

        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
            return { true, false, 2u };

        default:
            return { false, false, 0u };
    }
}

inline void ComputeMipRowLayout(uint32_t width, uint32_t height, FormatLayout layout,
                                uint32_t& outRowBytes, uint32_t& outNumRows) noexcept {
    if (!layout.supported || width == 0 || height == 0) {
        outRowBytes = 0;
        outNumRows = 0;
        return;
    }
    if (layout.blockCompressed) {
        const uint32_t blocksX = (width + 3u) / 4u;
        const uint32_t blocksY = (height + 3u) / 4u;
        outRowBytes = blocksX * layout.bytesPerUnit;
        outNumRows = blocksY;
    } else {
        outRowBytes = width * layout.bytesPerUnit;
        outNumRows = height;
    }
}

// Fast, deterministic, pitch-independent, format-agnostic 64-bit canonical mip0 hash.
// Identical code is compiled into both Seivelun runtime and offline p5s_asset_tool.
// Uses SplitMix/WyHash-inspired 64-bit word mixing (much faster than byte-by-byte FNV1a
// on 2K/4K textures while preserving full avalanche quality).
inline uint64_t MixHash64(uint64_t h, uint64_t v) noexcept {
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    return h ^ (h >> 31);
}

inline uint64_t ComputeCanonicalMip0Hash(
    uint32_t width,
    uint32_t height,
    FormatLayout layout,
    const uint8_t* mip0Data,
    uint32_t rowPitch) noexcept {
    if (!mip0Data || !layout.supported || width == 0 || height == 0) {
        return 0;
    }
    uint32_t rowBytes = 0;
    uint32_t numRows = 0;
    ComputeMipRowLayout(width, height, layout, rowBytes, numRows);
    if (rowBytes == 0 || numRows == 0) {
        return 0;
    }
    const uint32_t effectivePitch = (rowPitch >= rowBytes) ? rowPitch : rowBytes;
    const uint64_t totalTightBytes = static_cast<uint64_t>(rowBytes) * static_cast<uint64_t>(numRows);

    // Seed with dimensions & tight byte length (intentionally independent of sRGB/UNORM/TYPELESS)
    uint64_t h = 0x5E17E100C0DE4B01ULL;
    h = MixHash64(h, (static_cast<uint64_t>(width) << 32) | static_cast<uint64_t>(height));
    h = MixHash64(h, totalTightBytes);

    // Fast FNV-1a-64 over 64-bit words per row (unaligned load is native single instruction on x64)
    constexpr uint64_t kPrime = 0x100000001B3ULL;
    for (uint32_t r = 0; r < numRows; ++r) {
        const uint8_t* row = mip0Data + static_cast<size_t>(r) * static_cast<size_t>(effectivePitch);
        uint32_t i = 0;
        for (; i + 8u <= rowBytes; i += 8u) {
            uint64_t word = 0;
            // Compiler compiles fixed-size std::memcpy to a single mov reg, [mem] on x64
            std::memcpy(&word, row + i, 8);
            h ^= word;
            h *= kPrime;
        }
        for (; i < rowBytes; ++i) {
            h ^= static_cast<uint64_t>(row[i]);
            h *= kPrime;
        }
    }

    // Final avalanche
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ULL;
    h ^= h >> 33;
    return h;
}

} // namespace p5s::mods
