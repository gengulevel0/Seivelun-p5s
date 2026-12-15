#include "mods/texture_override.hpp"
#include "mods/mod_manager.hpp"
#include "mods/texture_hash.hpp"
#include "hooks/hook_manager.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"

#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace p5s::mods {

namespace {

thread_local bool g_inTextureOverride = false;

constexpr uint32_t kDdsMagic = 0x20534444u; // "DDS "
constexpr uint32_t kFourCC_DXT1 = 0x31545844u;
constexpr uint32_t kFourCC_DXT3 = 0x33545844u;
constexpr uint32_t kFourCC_DXT5 = 0x35545844u;
constexpr uint32_t kFourCC_DX10 = 0x30315844u;

#pragma pack(push, 1)
struct DdsPixelFormat {
    uint32_t size;
    uint32_t flags;
    uint32_t fourCC;
    uint32_t rgbBitCount;
    uint32_t rBitMask;
    uint32_t gBitMask;
    uint32_t bBitMask;
    uint32_t aBitMask;
};

struct DdsHeader {
    uint32_t size;
    uint32_t flags;
    uint32_t height;
    uint32_t width;
    uint32_t pitchOrLinearSize;
    uint32_t depth;
    uint32_t mipMapCount;
    uint32_t reserved1[11];
    DdsPixelFormat ddspf;
    uint32_t caps;
    uint32_t caps2;
    uint32_t caps3;
    uint32_t caps4;
    uint32_t reserved2;
};

struct DdsHeaderDx10 {
    DXGI_FORMAT dxgiFormat;
    uint32_t resourceDimension;
    uint32_t miscFlag;
    uint32_t arraySize;
    uint32_t miscFlags2;
};
#pragma pack(pop)

bool IsSrgbFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return true;
        default:
            return false;
    }
}

bool IsTypelessFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8G8_TYPELESS:
            return true;
        default:
            return false;
    }
}

// Adapts our override texture format to match the game's sRGB/UNORM/TYPELESS expectation
DXGI_FORMAT AdaptTextureFormatForGame(DXGI_FORMAT fileFmt, DXGI_FORMAT gameOrigFmt) noexcept {
    const bool wantTypeless = IsTypelessFormat(gameOrigFmt);
    const bool wantSrgb = IsSrgbFormat(gameOrigFmt);

    switch (fileFmt) {
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            if (wantTypeless) return DXGI_FORMAT_BC7_TYPELESS;
            return wantSrgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;

        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
            if (wantTypeless) return DXGI_FORMAT_BC3_TYPELESS;
            return wantSrgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;

        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
            if (wantTypeless) return DXGI_FORMAT_BC1_TYPELESS;
            return wantSrgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;

        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            if (wantTypeless) return DXGI_FORMAT_R8G8B8A8_TYPELESS;
            return wantSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;

        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            if (wantTypeless) return DXGI_FORMAT_B8G8R8A8_TYPELESS;
            return wantSrgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;

        default:
            return fileFmt;
    }
}

// Adapts an SRV format to be 100% compatible with our override texture format
DXGI_FORMAT AdaptSrvFormatForOverride(DXGI_FORMAT texFmt, DXGI_FORMAT requestedSrvFmt) noexcept {
    const bool wantSrgb = IsSrgbFormat(requestedSrvFmt);
    switch (texFmt) {
        case DXGI_FORMAT_BC7_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
        case DXGI_FORMAT_BC3_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
        case DXGI_FORMAT_BC1_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            return wantSrgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
        default:
            return texFmt;
    }
}

uint64_t EstimateTextureVramBytes(uint32_t w, uint32_t h, DXGI_FORMAT fmt, uint32_t mips) noexcept {
    const FormatLayout layout = GetFormatLayout(fmt);
    if (!layout.supported) return 0;
    uint64_t total = 0;
    const uint32_t count = (mips == 0) ? 1u : mips;
    uint32_t mw = w, mh = h;
    for (uint32_t m = 0; m < count; ++m) {
        uint32_t rowB = 0, numR = 0;
        ComputeMipRowLayout(mw, mh, layout, rowB, numR);
        total += static_cast<uint64_t>(rowB) * static_cast<uint64_t>(numR);
        mw = std::max(1u, mw >> 1);
        mh = std::max(1u, mh >> 1);
    }
    return total;
}

struct LoadedImageData {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mipLevels = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::vector<uint8_t> storage;
    std::vector<D3D11_SUBRESOURCE_DATA> subresources;
};

bool LoadDdsFile(const std::filesystem::path& path, LoadedImageData& out) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    const auto sz = ifs.tellg();
    if (sz < static_cast<std::streamoff>(4 + sizeof(DdsHeader))) return false;
    ifs.seekg(0, std::ios::beg);

    out.storage.resize(static_cast<size_t>(sz));
    if (!ifs.read(reinterpret_cast<char*>(out.storage.data()), sz)) return false;

    uint32_t magic = 0;
    std::memcpy(&magic, out.storage.data(), 4);
    if (magic != kDdsMagic) return false;

    DdsHeader hdr{};
    std::memcpy(&hdr, out.storage.data() + 4, sizeof(DdsHeader));
    if (hdr.size != 124 || hdr.width == 0 || hdr.height == 0) return false;

    size_t dataOffset = 4 + sizeof(DdsHeader);
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;

    if ((hdr.ddspf.flags & 0x4u) != 0) { // DDPF_FOURCC
        if (hdr.ddspf.fourCC == kFourCC_DX10) {
            if (out.storage.size() < dataOffset + sizeof(DdsHeaderDx10)) return false;
            DdsHeaderDx10 dx10{};
            std::memcpy(&dx10, out.storage.data() + dataOffset, sizeof(DdsHeaderDx10));
            dataOffset += sizeof(DdsHeaderDx10);
            fmt = dx10.dxgiFormat;
        } else if (hdr.ddspf.fourCC == kFourCC_DXT1) {
            fmt = DXGI_FORMAT_BC1_UNORM;
        } else if (hdr.ddspf.fourCC == kFourCC_DXT3) {
            fmt = DXGI_FORMAT_BC2_UNORM;
        } else if (hdr.ddspf.fourCC == kFourCC_DXT5) {
            fmt = DXGI_FORMAT_BC3_UNORM;
        }
    } else if ((hdr.ddspf.flags & 0x40u) != 0 && hdr.ddspf.rgbBitCount == 32) { // DDPF_RGB
        if (hdr.ddspf.rBitMask == 0x000000FFu) {
            fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        } else if (hdr.ddspf.rBitMask == 0x00FF0000u) {
            fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        }
    }

    const FormatLayout layout = GetFormatLayout(fmt);
    if (!layout.supported) return false;

    const uint32_t declaredMips = std::max(1u, hdr.mipMapCount);
    out.width = hdr.width;
    out.height = hdr.height;
    out.format = fmt;
    out.subresources.clear();

    size_t cursor = dataOffset;
    uint32_t mw = hdr.width;
    uint32_t mh = hdr.height;
    for (uint32_t m = 0; m < declaredMips; ++m) {
        uint32_t rowB = 0, numR = 0;
        ComputeMipRowLayout(mw, mh, layout, rowB, numR);
        const size_t mipBytes = static_cast<size_t>(rowB) * static_cast<size_t>(numR);
        if (cursor + mipBytes > out.storage.size()) {
            break;
        }
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = out.storage.data() + cursor;
        sd.SysMemPitch = rowB;
        sd.SysMemSlicePitch = static_cast<UINT>(mipBytes);
        out.subresources.push_back(sd);
        cursor += mipBytes;
        mw = std::max(1u, mw >> 1);
        mh = std::max(1u, mh >> 1);
    }

    out.mipLevels = static_cast<uint32_t>(out.subresources.size());
    return out.mipLevels > 0;
}

bool LoadPngFileViaWic(const std::filesystem::path& path, LoadedImageData& out) {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInitCom = SUCCEEDED(comHr);

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf())
    );
    if (FAILED(hr) || !factory) {
        if (didInitCom) CoUninitialize();
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(
        path.wstring().c_str(),
        nullptr,
        GENERIC_READ,
        WICDecodeMetadataCacheOnLoad,
        decoder.GetAddressOf()
    );
    if (FAILED(hr) || !decoder) {
        if (didInitCom) CoUninitialize();
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.GetAddressOf());
    if (FAILED(hr) || !frame) {
        if (didInitCom) CoUninitialize();
        return false;
    }

    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    if (w == 0 || h == 0) {
        if (didInitCom) CoUninitialize();
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr) || !converter) {
        if (didInitCom) CoUninitialize();
        return false;
    }

    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppRGBA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0f,
        WICBitmapPaletteTypeCustom
    );
    if (FAILED(hr)) {
        if (didInitCom) CoUninitialize();
        return false;
    }

    const UINT stride = w * 4u;
    out.storage.resize(static_cast<size_t>(stride) * static_cast<size_t>(h));
    hr = converter->CopyPixels(nullptr, stride, static_cast<UINT>(out.storage.size()), out.storage.data());
    if (didInitCom) CoUninitialize();
    if (FAILED(hr)) return false;

    out.width = w;
    out.height = h;
    out.mipLevels = 1;
    out.format = DXGI_FORMAT_R8G8B8A8_UNORM;
    out.subresources.resize(1);
    out.subresources[0].pSysMem = out.storage.data();
    out.subresources[0].SysMemPitch = stride;
    out.subresources[0].SysMemSlicePitch = static_cast<UINT>(out.storage.size());
    return true;
}

bool ShouldConsiderTexture(const D3D11_TEXTURE2D_DESC& desc) noexcept {
    // Only shader-readable 2D non-MSAA textures (skip render targets, depth buffers, staging, tiny 1x1/4x4 LUTs)
    if ((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) return false;
    if ((desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) != 0) return false;
    if (desc.SampleDesc.Count > 1) return false;
    if (desc.ArraySize != 1) return false;
    if (desc.Width < 16 || desc.Height < 16) return false;
    return GetFormatLayout(desc.Format).supported;
}

std::string ToLowerExt(const std::filesystem::path& p) {
    std::string e = p.extension().string();
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

} // namespace

TextureOverrideEngine& TextureOverrideEngine::Get() {
    static TextureOverrideEngine instance;
    return instance;
}

void TextureOverrideEngine::SetDumpDirectory(const std::filesystem::path& dataDir) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_dumpDir = dataDir / "dump";
}

void TextureOverrideEngine::SetDumpEnabled(bool enabled) {
    m_dumpEnabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::error_code ec;
        if (!m_dumpDir.empty()) {
            std::filesystem::create_directories(m_dumpDir, ec);
        }
    }
}

TextureOverrideStats TextureOverrideEngine::GetStats() const {
    TextureOverrideStats s{};
    s.totalHashedTextures = m_totalHashed.load(std::memory_order_relaxed);
    s.overrideHitCount = m_overrideHits.load(std::memory_order_relaxed);
    s.overrideFailCount = m_overrideFails.load(std::memory_order_relaxed);
    s.dumpedCount = m_dumpedCount.load(std::memory_order_relaxed);
    s.extraVramBytes = m_extraVramBytes.load(std::memory_order_relaxed);
    return s;
}

bool TextureOverrideEngine::InstallHooks(ID3D11Device* sampleDevice, ID3D11DeviceContext* sampleContext) {
    if (m_hooksInstalled || !sampleDevice || !sampleContext) {
        return m_hooksInstalled;
    }

    auto** devVtbl = *reinterpret_cast<void***>(sampleDevice);
    auto** ctxVtbl = *reinterpret_cast<void***>(sampleContext);

    void* fnCreateTex2D = devVtbl[5];  // ID3D11Device::CreateTexture2D
    void* fnCreateSrv   = devVtbl[7];  // ID3D11Device::CreateShaderResourceView
    void* fnUpdateSub   = ctxVtbl[48]; // ID3D11DeviceContext::UpdateSubresource
    void* fnPSSetSrv    = ctxVtbl[8];  // ID3D11DeviceContext::PSSetShaderResources

    if (hooks::HookManager::CreateAndEnable(
            fnCreateTex2D,
            reinterpret_cast<void*>(&DetourCreateTexture2D),
            reinterpret_cast<void**>(&m_origCreateTexture2D),
            "ID3D11Device::CreateTexture2D")) {
        m_createTex2DTarget = fnCreateTex2D;
    }

    if (hooks::HookManager::CreateAndEnable(
            fnCreateSrv,
            reinterpret_cast<void*>(&DetourCreateShaderResourceView),
            reinterpret_cast<void**>(&m_origCreateSRV),
            "ID3D11Device::CreateShaderResourceView")) {
        m_createSrvTarget = fnCreateSrv;
    }

    if (hooks::HookManager::CreateAndEnable(
            fnUpdateSub,
            reinterpret_cast<void*>(&DetourUpdateSubresource),
            reinterpret_cast<void**>(&m_origUpdateSubresource),
            "ID3D11DeviceContext::UpdateSubresource")) {
        m_updateSubTarget = fnUpdateSub;
    }

    if (hooks::HookManager::CreateAndEnable(
            fnPSSetSrv,
            reinterpret_cast<void*>(&DetourPSSetShaderResources),
            reinterpret_cast<void**>(&m_origPSSetShaderResources),
            "ID3D11DeviceContext::PSSetShaderResources")) {
        m_psSetSrvTarget = fnPSSetSrv;
    }

    m_hooksInstalled = (m_createTex2DTarget != nullptr && m_createSrvTarget != nullptr);
    core::LogInfo(
        "[TextureOverride] D3D11 Texture Override hooks %s (CreateTex2D=%s, CreateSRV=%s, UpdateSub=%s, PSSetSRV=%s).",
        m_hooksInstalled ? "ARMED" : "FAILED",
        m_createTex2DTarget ? "OK" : "No",
        m_createSrvTarget ? "OK" : "No",
        m_updateSubTarget ? "OK" : "No",
        m_psSetSrvTarget ? "OK" : "No"
    );
    return m_hooksInstalled;
}

void TextureOverrideEngine::Shutdown() {
    auto unhook = [](void*& target, const char* name) {
        if (target) {
            hooks::HookManager::DisableAndRemove(target, name);
            target = nullptr;
        }
    };
    unhook(m_psSetSrvTarget,    "ID3D11DeviceContext::PSSetShaderResources");
    unhook(m_updateSubTarget,   "ID3D11DeviceContext::UpdateSubresource");
    unhook(m_createSrvTarget,   "ID3D11Device::CreateShaderResourceView");
    unhook(m_createTex2DTarget, "ID3D11Device::CreateTexture2D");

    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& kv : m_dynamicTexSwaps) {
        if (kv.second.srv4k) kv.second.srv4k->Release();
        if (kv.second.tex4k) kv.second.tex4k->Release();
    }
    m_dynamicTexSwaps.clear();
    m_srvSubstitutions.clear();
    m_hasSrvSubstitutions.store(false, std::memory_order_relaxed);
    m_overriddenTextures.clear();
    m_pendingTextures.clear();
    m_hooksInstalled = false;
}

bool TextureOverrideEngine::CreateOverrideTextureFromFile(
    ID3D11Device* device,
    const std::filesystem::path& filePath,
    const D3D11_TEXTURE2D_DESC& origDesc,
    ID3D11Texture2D** outTex,
    OverriddenTexMeta& outMeta) {
    LoadedImageData img;
    const std::string ext = ToLowerExt(filePath);
    const bool ok = (ext == ".dds") ? LoadDdsFile(filePath, img) : LoadPngFileViaWic(filePath, img);
    if (!ok || img.subresources.empty()) {
        core::LogWarn("[TextureOverride] Failed to decode override file: %s", filePath.string().c_str());
        return false;
    }

    D3D11_TEXTURE2D_DESC newDesc = origDesc;
    newDesc.Width = img.width;
    newDesc.Height = img.height;
    newDesc.MipLevels = img.mipLevels;
    newDesc.ArraySize = 1;
    newDesc.Format = AdaptTextureFormatForGame(img.format, origDesc.Format);
    newDesc.SampleDesc.Count = 1;
    newDesc.SampleDesc.Quality = 0;
    newDesc.Usage = D3D11_USAGE_IMMUTABLE;
    newDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    newDesc.CPUAccessFlags = 0;
    newDesc.MiscFlags = 0;

    HRESULT hr = m_origCreateTexture2D(device, &newDesc, img.subresources.data(), outTex);
    if (FAILED(hr) || !outTex || !*outTex) {
        // Fallback: try DEFAULT usage if driver rejected IMMUTABLE with game's flags
        newDesc.Usage = D3D11_USAGE_DEFAULT;
        hr = m_origCreateTexture2D(device, &newDesc, img.subresources.data(), outTex);
        if (FAILED(hr) || !outTex || !*outTex) {
            core::LogWarn(
                "[TextureOverride] D3D11 CreateTexture2D failed for '%s' (%ux%u, fmt=%d, mips=%u, hr=0x%08X)",
                filePath.filename().string().c_str(),
                newDesc.Width, newDesc.Height,
                static_cast<int>(newDesc.Format), newDesc.MipLevels,
                static_cast<unsigned int>(hr)
            );
            return false;
        }
    }

    const uint64_t origBytes = EstimateTextureVramBytes(origDesc.Width, origDesc.Height, origDesc.Format, origDesc.MipLevels);
    const uint64_t newBytes  = EstimateTextureVramBytes(newDesc.Width, newDesc.Height, newDesc.Format, newDesc.MipLevels);

    outMeta.origFormat = origDesc.Format;
    outMeta.overrideFormat = newDesc.Format;
    outMeta.origWidth = origDesc.Width;
    outMeta.origHeight = origDesc.Height;
    outMeta.overrideWidth = newDesc.Width;
    outMeta.overrideHeight = newDesc.Height;
    outMeta.overrideMipLevels = newDesc.MipLevels;
    outMeta.vramDeltaBytes = (newBytes > origBytes) ? (newBytes - origBytes) : 0;
    return true;
}

void TextureOverrideEngine::DumpRawTextureDDS(
    uint64_t hash,
    const D3D11_TEXTURE2D_DESC& desc,
    const void* mip0Data,
    UINT mip0RowPitch) {
    if (!mip0Data) return;
    std::filesystem::path outPath;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_dumpDir.empty()) return;
        if (!m_dumpedHashes.insert(hash).second) return;
        char fname[128];
        std::snprintf(fname, sizeof(fname), "%016llx_%ux%u_fmt%d.dds",
                      static_cast<unsigned long long>(hash),
                      desc.Width, desc.Height, static_cast<int>(desc.Format));
        outPath = m_dumpDir / fname;
    }

    const FormatLayout layout = GetFormatLayout(desc.Format);
    uint32_t rowBytes = 0, numRows = 0;
    ComputeMipRowLayout(desc.Width, desc.Height, layout, rowBytes, numRows);
    if (rowBytes == 0 || numRows == 0) return;

    DdsHeader hdr{};
    hdr.size = 124;
    hdr.flags = 0x1u | 0x2u | 0x4u | 0x1000u; // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    hdr.height = desc.Height;
    hdr.width = desc.Width;
    hdr.pitchOrLinearSize = layout.blockCompressed ? (rowBytes * numRows) : rowBytes;
    hdr.mipMapCount = 1;
    hdr.ddspf.size = 32;
    hdr.ddspf.flags = 0x4u; // DDPF_FOURCC
    hdr.ddspf.fourCC = kFourCC_DX10;
    hdr.caps = 0x1000u; // DDSCAPS_TEXTURE

    DdsHeaderDx10 dx10{};
    dx10.dxgiFormat = desc.Format;
    dx10.resourceDimension = 3; // TEXTURE2D
    dx10.arraySize = 1;

    std::ofstream ofs(outPath, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return;
    ofs.write(reinterpret_cast<const char*>(&kDdsMagic), 4);
    ofs.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    ofs.write(reinterpret_cast<const char*>(&dx10), sizeof(dx10));

    const uint32_t pitch = (mip0RowPitch >= rowBytes) ? mip0RowPitch : rowBytes;
    const auto* src = reinterpret_cast<const uint8_t*>(mip0Data);
    for (uint32_t r = 0; r < numRows; ++r) {
        ofs.write(reinterpret_cast<const char*>(src + static_cast<size_t>(r) * pitch), rowBytes);
    }
    m_dumpedCount.fetch_add(1, std::memory_order_relaxed);
}

HRESULT WINAPI TextureOverrideEngine::DetourCreateTexture2D(
    ID3D11Device* device,
    const D3D11_TEXTURE2D_DESC* pDesc,
    const D3D11_SUBRESOURCE_DATA* pInitialData,
    ID3D11Texture2D** ppTexture2D) {
    auto& self = TextureOverrideEngine::Get();
    if (g_inTextureOverride || !pDesc || !ppTexture2D) {
        return self.m_origCreateTexture2D(device, pDesc, pInitialData, ppTexture2D);
    }

    const bool modLoaderOn = core::ConfigManager::Get().enableModLoader;
    const bool hasOverrides = modLoaderOn && ModManager::Get().HasTextureOverrides();
    const bool dumping = self.m_dumpEnabled.load(std::memory_order_relaxed);

    if ((hasOverrides || dumping) && ShouldConsiderTexture(*pDesc)) {
        // Case A: Initial mip0 data supplied directly at CreateTexture2D
        if (pInitialData && pInitialData[0].pSysMem) {
            const FormatLayout layout = GetFormatLayout(pDesc->Format);
            const uint64_t hash = ComputeCanonicalMip0Hash(
                pDesc->Width, pDesc->Height, layout,
                reinterpret_cast<const uint8_t*>(pInitialData[0].pSysMem),
                pInitialData[0].SysMemPitch
            );
            if (hash != 0) {
                self.m_totalHashed.fetch_add(1, std::memory_order_relaxed);
                if (dumping) {
                    self.DumpRawTextureDDS(hash, *pDesc, pInitialData[0].pSysMem, pInitialData[0].SysMemPitch);
                }
                if (hasOverrides) {
                    if (auto overridePath = ModManager::Get().FindTextureByHash(hash)) {
                        g_inTextureOverride = true;
                        ID3D11Texture2D* tex4k = nullptr;
                        OverriddenTexMeta meta{};
                        const bool ok = self.CreateOverrideTextureFromFile(device, *overridePath, *pDesc, &tex4k, meta);
                        g_inTextureOverride = false;
                        if (ok && tex4k) {
                            *ppTexture2D = tex4k;
                            {
                                std::lock_guard<std::mutex> lock(self.m_mutex);
                                self.m_overriddenTextures[tex4k] = meta;
                                self.m_pendingTextures.erase(tex4k);
                            }
                            const uint64_t hits = self.m_overrideHits.fetch_add(1, std::memory_order_relaxed) + 1;
                            self.m_extraVramBytes.fetch_add(meta.vramDeltaBytes, std::memory_order_relaxed);
                            if (hits <= 20 || (hits % 100) == 0) {
                                core::LogInfo(
                                    "[TextureOverride] Swapped #%llu: hash=%016llx (%ux%u -> %ux%u, '%s')",
                                    static_cast<unsigned long long>(hits),
                                    static_cast<unsigned long long>(hash),
                                    meta.origWidth, meta.origHeight,
                                    meta.overrideWidth, meta.overrideHeight,
                                    overridePath->filename().string().c_str()
                                );
                            }
                            return S_OK;
                        }
                        self.m_overrideFails.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }

    const HRESULT hr = self.m_origCreateTexture2D(device, pDesc, pInitialData, ppTexture2D);
    if (SUCCEEDED(hr) && ppTexture2D && *ppTexture2D) {
        std::lock_guard<std::mutex> lock(self.m_mutex);
        // Clear any recycled COM pointer metadata
        self.m_overriddenTextures.erase(*ppTexture2D);
        auto itDyn = self.m_dynamicTexSwaps.find(*ppTexture2D);
        if (itDyn != self.m_dynamicTexSwaps.end()) {
            if (itDyn->second.srv4k) itDyn->second.srv4k->Release();
            if (itDyn->second.tex4k) itDyn->second.tex4k->Release();
            self.m_dynamicTexSwaps.erase(itDyn);
        }

        // Case B: Empty texture that may receive mip0 later via UpdateSubresource
        if (!pInitialData && (hasOverrides || dumping) && ShouldConsiderTexture(*pDesc)) {
            self.m_pendingTextures[*ppTexture2D] = {
                pDesc->Width, pDesc->Height, pDesc->Format, pDesc->MipLevels
            };
        } else {
            self.m_pendingTextures.erase(*ppTexture2D);
        }
    }
    return hr;
}

HRESULT WINAPI TextureOverrideEngine::DetourCreateShaderResourceView(
    ID3D11Device* device,
    ID3D11Resource* pResource,
    const D3D11_SHADER_RESOURCE_VIEW_DESC* pDesc,
    ID3D11ShaderResourceView** ppSRView) {
    auto& self = TextureOverrideEngine::Get();
    if (g_inTextureOverride || !pResource || !ppSRView) {
        return self.m_origCreateSRV(device, pResource, pDesc, ppSRView);
    }

    OverriddenTexMeta meta{};
    bool isOverridden = false;
    ID3D11Texture2D* dynTex4k = nullptr;
    DXGI_FORMAT dynFmt = DXGI_FORMAT_UNKNOWN;
    UINT dynMips = 1;

    {
        std::lock_guard<std::mutex> lock(self.m_mutex);
        auto it = self.m_overriddenTextures.find(pResource);
        if (it != self.m_overriddenTextures.end()) {
            meta = it->second;
            isOverridden = true;
        } else {
            auto itDyn = self.m_dynamicTexSwaps.find(pResource);
            if (itDyn != self.m_dynamicTexSwaps.end() && itDyn->second.tex4k) {
                dynTex4k = itDyn->second.tex4k;
                dynTex4k->AddRef();
                dynFmt = itDyn->second.overrideFormat;
                dynMips = itDyn->second.overrideMipLevels;
            }
        }
    }

    if (isOverridden) {
        if (pDesc) {
            D3D11_SHADER_RESOURCE_VIEW_DESC adapted = *pDesc;
            adapted.Format = AdaptSrvFormatForOverride(meta.overrideFormat, pDesc->Format);
            if (adapted.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
                adapted.Texture2D.MostDetailedMip = 0;
                adapted.Texture2D.MipLevels = static_cast<UINT>(-1);
            }
            return self.m_origCreateSRV(device, pResource, &adapted, ppSRView);
        }
        if (IsTypelessFormat(meta.overrideFormat)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC adapted{};
            adapted.Format = AdaptSrvFormatForOverride(meta.overrideFormat, meta.origFormat);
            adapted.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            adapted.Texture2D.MostDetailedMip = 0;
            adapted.Texture2D.MipLevels = static_cast<UINT>(-1);
            return self.m_origCreateSRV(device, pResource, &adapted, ppSRView);
        }
        return self.m_origCreateSRV(device, pResource, nullptr, ppSRView);
    }

    if (dynTex4k) {
        D3D11_SHADER_RESOURCE_VIEW_DESC adapted{};
        if (pDesc) {
            adapted = *pDesc;
            adapted.Format = AdaptSrvFormatForOverride(dynFmt, pDesc->Format);
        } else {
            adapted.Format = AdaptSrvFormatForOverride(dynFmt, dynFmt);
            adapted.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        }
        if (adapted.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
            adapted.Texture2D.MostDetailedMip = 0;
            adapted.Texture2D.MipLevels = dynMips;
        }
        const HRESULT hr = self.m_origCreateSRV(device, dynTex4k, &adapted, ppSRView);
        dynTex4k->Release();
        return hr;
    }

    const HRESULT hr = self.m_origCreateSRV(device, pResource, pDesc, ppSRView);
    if (SUCCEEDED(hr) && *ppSRView) {
        // Erase recycled SRV pointer if previously mapped
        if (self.m_hasSrvSubstitutions.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(self.m_mutex);
            self.m_srvSubstitutions.erase(*ppSRView);
        }
    }
    return hr;
}

void WINAPI TextureOverrideEngine::DetourUpdateSubresource(
    ID3D11DeviceContext* context,
    ID3D11Resource* pDstResource,
    UINT DstSubresource,
    const D3D11_BOX* pDstBox,
    const void* pSrcData,
    UINT SrcRowPitch,
    UINT SrcDepthPitch) {
    auto& self = TextureOverrideEngine::Get();
    self.m_origUpdateSubresource(context, pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);

    // Only inspect full mip0 uploads on tracked empty textures
    if (g_inTextureOverride || !pDstResource || DstSubresource != 0 || pDstBox != nullptr || !pSrcData) {
        return;
    }

    PendingTexMeta pending{};
    {
        std::lock_guard<std::mutex> lock(self.m_mutex);
        auto it = self.m_pendingTextures.find(pDstResource);
        if (it == self.m_pendingTextures.end()) {
            return;
        }
        pending = it->second;
        self.m_pendingTextures.erase(it);
    }

    const FormatLayout layout = GetFormatLayout(pending.format);
    const uint64_t hash = ComputeCanonicalMip0Hash(
        pending.width, pending.height, layout,
        reinterpret_cast<const uint8_t*>(pSrcData),
        SrcRowPitch
    );
    if (hash == 0) return;

    self.m_totalHashed.fetch_add(1, std::memory_order_relaxed);
    if (self.m_dumpEnabled.load(std::memory_order_relaxed)) {
        D3D11_TEXTURE2D_DESC fakeDesc{};
        fakeDesc.Width = pending.width;
        fakeDesc.Height = pending.height;
        fakeDesc.Format = pending.format;
        fakeDesc.MipLevels = pending.mipLevels;
        self.DumpRawTextureDDS(hash, fakeDesc, pSrcData, SrcRowPitch);
    }

    if (!core::ConfigManager::Get().enableModLoader) return;
    auto overridePath = ModManager::Get().FindTextureByHash(hash);
    if (!overridePath) return;

    ComPtr<ID3D11Device> dev;
    context->GetDevice(dev.GetAddressOf());
    if (!dev) return;

    D3D11_TEXTURE2D_DESC origDesc{};
    origDesc.Width = pending.width;
    origDesc.Height = pending.height;
    origDesc.Format = pending.format;
    origDesc.MipLevels = pending.mipLevels;
    origDesc.ArraySize = 1;
    origDesc.SampleDesc.Count = 1;
    origDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    g_inTextureOverride = true;
    ID3D11Texture2D* tex4k = nullptr;
    OverriddenTexMeta meta{};
    const bool ok = self.CreateOverrideTextureFromFile(dev.Get(), *overridePath, origDesc, &tex4k, meta);
    ID3D11ShaderResourceView* srv4k = nullptr;
    if (ok && tex4k) {
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = AdaptSrvFormatForOverride(meta.overrideFormat, origDesc.Format);
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MostDetailedMip = 0;
        srvDesc.Texture2D.MipLevels = meta.overrideMipLevels;
        self.m_origCreateSRV(dev.Get(), tex4k, &srvDesc, &srv4k);
    }
    g_inTextureOverride = false;

    if (ok && tex4k && srv4k) {
        std::lock_guard<std::mutex> lock(self.m_mutex);
        self.m_dynamicTexSwaps[pDstResource] = { tex4k, srv4k, meta.overrideFormat, meta.overrideMipLevels };
        self.m_overrideHits.fetch_add(1, std::memory_order_relaxed);
        self.m_extraVramBytes.fetch_add(meta.vramDeltaBytes, std::memory_order_relaxed);
    } else {
        if (srv4k) srv4k->Release();
        if (tex4k) tex4k->Release();
        self.m_overrideFails.fetch_add(1, std::memory_order_relaxed);
    }
}

void WINAPI TextureOverrideEngine::DetourPSSetShaderResources(
    ID3D11DeviceContext* context,
    UINT StartSlot,
    UINT NumViews,
    ID3D11ShaderResourceView* const* ppShaderResourceViews) {
    auto& self = TextureOverrideEngine::Get();
    // Ultra-fast zero-overhead path when no dynamic SRV swaps are active
    if (!self.m_hasSrvSubstitutions.load(std::memory_order_relaxed) || !ppShaderResourceViews || NumViews == 0 || NumViews > 16) {
        self.m_origPSSetShaderResources(context, StartSlot, NumViews, ppShaderResourceViews);
        return;
    }

    ID3D11ShaderResourceView* patched[16];
    bool anyReplaced = false;
    {
        std::lock_guard<std::mutex> lock(self.m_mutex);
        for (UINT i = 0; i < NumViews; ++i) {
            ID3D11ShaderResourceView* v = ppShaderResourceViews[i];
            if (v) {
                auto it = self.m_srvSubstitutions.find(v);
                if (it != self.m_srvSubstitutions.end() && it->second) {
                    patched[i] = it->second;
                    anyReplaced = true;
                    continue;
                }
            }
            patched[i] = v;
        }
    }

    self.m_origPSSetShaderResources(context, StartSlot, NumViews, anyReplaced ? patched : ppShaderResourceViews);
}

} // namespace p5s::mods
