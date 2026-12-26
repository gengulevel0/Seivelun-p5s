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

// Unique private-data GUIDs bound directly to D3D11 COM resource lifetimes.
// {6D4B8C91-3C1E-4F2A-9D5E-1B0A7E4C2001}
static const GUID kGuidOverriddenMeta = {
    0x6d4b8c91, 0x3c1e, 0x4f2a, { 0x9d, 0x5e, 0x1b, 0x0a, 0x7e, 0x4c, 0x20, 0x01 }
};
// {6D4B8C91-3C1E-4F2A-9D5E-1B0A7E4C2002}
static const GUID kGuidVramLease = {
    0x6d4b8c91, 0x3c1e, 0x4f2a, { 0x9d, 0x5e, 0x1b, 0x0a, 0x7e, 0x4c, 0x20, 0x02 }
};
// {6D4B8C91-3C1E-4F2A-9D5E-1B0A7E4C2003}
static const GUID kGuidPendingMeta = {
    0x6d4b8c91, 0x3c1e, 0x4f2a, { 0x9d, 0x5e, 0x1b, 0x0a, 0x7e, 0x4c, 0x20, 0x03 }
};
// {6D4B8C91-3C1E-4F2A-9D5E-1B0A7E4C2004}
static const GUID kGuidDynamicSwap = {
    0x6d4b8c91, 0x3c1e, 0x4f2a, { 0x9d, 0x5e, 0x1b, 0x0a, 0x7e, 0x4c, 0x20, 0x04 }
};

class VramLeaseObject final : public IUnknown {
public:
    VramLeaseObject(std::shared_ptr<std::atomic<uint64_t>> counter, uint64_t bytes) noexcept
        : m_counter(std::move(counter)), m_bytes(bytes) {
        if (m_counter && m_bytes > 0) {
            m_counter->fetch_add(m_bytes, std::memory_order_relaxed);
        }
    }

    ~VramLeaseObject() noexcept {
        if (m_counter && m_bytes > 0) {
            uint64_t cur = m_counter->load(std::memory_order_relaxed);
            for (;;) {
                const uint64_t next = (cur > m_bytes) ? (cur - m_bytes) : 0;
                if (m_counter->compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
                    break;
                }
            }
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG res = static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (res == 0) {
            delete this;
        }
        return res;
    }

private:
    std::atomic<uint32_t> m_refCount{1};
    std::shared_ptr<std::atomic<uint64_t>> m_counter;
    uint64_t m_bytes = 0;
};

class DynamicSwapObject final : public IUnknown {
public:
    ComPtr<ID3D11Texture2D> tex4k;
    DXGI_FORMAT origFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT overrideFormat = DXGI_FORMAT_UNKNOWN;
    UINT overrideMipLevels = 1;

    DynamicSwapObject(ID3D11Texture2D* tex, DXGI_FORMAT origFmt, DXGI_FORMAT ovFmt, UINT mips) noexcept
        : tex4k(tex), origFormat(origFmt), overrideFormat(ovFmt), overrideMipLevels(mips) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *ppvObject = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(m_refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG res = static_cast<ULONG>(m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (res == 0) {
            delete this;
        }
        return res;
    }

private:
    std::atomic<uint32_t> m_refCount{1};
};

double ElapsedMsSince(const LARGE_INTEGER& start, const LARGE_INTEGER& freq) noexcept {
    if (freq.QuadPart <= 0) return 0.0;
    LARGE_INTEGER end{};
    QueryPerformanceCounter(&end);
    return (static_cast<double>(end.QuadPart - start.QuadPart) * 1000.0) /
           static_cast<double>(freq.QuadPart);
}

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

constexpr uint64_t kMaxDdsFileBytes = 512ULL * 1024ULL * 1024ULL;
constexpr uint64_t kMaxCacheBytes = 384ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxCacheEntries = 128u;
constexpr uint64_t kMaxSingleCacheEntryBytes = 64ULL * 1024ULL * 1024ULL;
constexpr uint32_t kMaxSlowWarnings = 30u;

struct LocalMemoryRangeEntry {
    PVOID VirtualAddress;
    SIZE_T NumberOfBytes;
};

using FnPrefetchVirtualMemory = BOOL(WINAPI*)(HANDLE, ULONG_PTR, LocalMemoryRangeEntry*, ULONG);

FnPrefetchVirtualMemory GetPrefetchVirtualMemoryFn() noexcept {
    static FnPrefetchVirtualMemory s_fn = []() -> FnPrefetchVirtualMemory {
        HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
        if (!hK32) return nullptr;
        return reinterpret_cast<FnPrefetchVirtualMemory>(GetProcAddress(hK32, "PrefetchVirtualMemory"));
    }();
    return s_fn;
}

class MappedFileView {
public:
    MappedFileView() = default;
    ~MappedFileView() { Close(); }

    MappedFileView(const MappedFileView&) = delete;
    MappedFileView& operator=(const MappedFileView&) = delete;

    MappedFileView(MappedFileView&& other) noexcept
        : m_file(other.m_file), m_mapping(other.m_mapping), m_view(other.m_view), m_size(other.m_size) {
        other.m_file = INVALID_HANDLE_VALUE;
        other.m_mapping = nullptr;
        other.m_view = nullptr;
        other.m_size = 0;
    }

    MappedFileView& operator=(MappedFileView&& other) noexcept {
        if (this != &other) {
            Close();
            m_file = other.m_file;
            m_mapping = other.m_mapping;
            m_view = other.m_view;
            m_size = other.m_size;
            other.m_file = INVALID_HANDLE_VALUE;
            other.m_mapping = nullptr;
            other.m_view = nullptr;
            other.m_size = 0;
        }
        return *this;
    }

    bool Open(const std::filesystem::path& path, size_t minBytes, uint64_t maxBytes) noexcept {
        Close();
        m_file = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr
        );
        if (m_file == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(m_file, &fileSize) || fileSize.QuadPart < static_cast<LONGLONG>(minBytes) ||
            static_cast<uint64_t>(fileSize.QuadPart) > maxBytes) {
            Close();
            return false;
        }

        m_mapping = CreateFileMappingW(m_file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!m_mapping) {
            Close();
            return false;
        }

        m_view = MapViewOfFile(m_mapping, FILE_MAP_READ, 0, 0, 0);
        if (!m_view) {
            Close();
            return false;
        }

        m_size = static_cast<size_t>(fileSize.QuadPart);
        if (auto pfnPrefetch = GetPrefetchVirtualMemoryFn()) {
            LocalMemoryRangeEntry range{};
            range.VirtualAddress = m_view;
            range.NumberOfBytes = m_size;
            pfnPrefetch(GetCurrentProcess(), 1u, &range, 0u);
        }
        return true;
    }

    void Close() noexcept {
        if (m_view) {
            UnmapViewOfFile(m_view);
            m_view = nullptr;
        }
        if (m_mapping) {
            CloseHandle(m_mapping);
            m_mapping = nullptr;
        }
        if (m_file != INVALID_HANDLE_VALUE) {
            CloseHandle(m_file);
            m_file = INVALID_HANDLE_VALUE;
        }
        m_size = 0;
    }

    const uint8_t* data() const noexcept { return static_cast<const uint8_t*>(m_view); }
    size_t size() const noexcept { return m_size; }

private:
    HANDLE m_file = INVALID_HANDLE_VALUE;
    HANDLE m_mapping = nullptr;
    void* m_view = nullptr;
    size_t m_size = 0;
};

struct LoadedImageData {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mipLevels = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    MappedFileView mapped;
    std::vector<uint8_t> storage;
    std::vector<D3D11_SUBRESOURCE_DATA> subresources;
};

bool LoadDdsFile(const std::filesystem::path& path, LoadedImageData& out) {
    if (!out.mapped.Open(path, 4 + sizeof(DdsHeader), kMaxDdsFileBytes)) return false;
    const uint8_t* base = out.mapped.data();
    const size_t totalSize = out.mapped.size();

    uint32_t magic = 0;
    std::memcpy(&magic, base, 4);
    if (magic != kDdsMagic) return false;

    DdsHeader hdr{};
    std::memcpy(&hdr, base + 4, sizeof(DdsHeader));
    if (hdr.size != 124 || hdr.width == 0 || hdr.height == 0) return false;

    size_t dataOffset = 4 + sizeof(DdsHeader);
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;

    if ((hdr.ddspf.flags & 0x4u) != 0) { // DDPF_FOURCC
        if (hdr.ddspf.fourCC == kFourCC_DX10) {
            if (totalSize < dataOffset + sizeof(DdsHeaderDx10)) return false;
            DdsHeaderDx10 dx10{};
            std::memcpy(&dx10, base + dataOffset, sizeof(DdsHeaderDx10));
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
    out.subresources.reserve(declaredMips);

    size_t cursor = dataOffset;
    uint32_t mw = hdr.width;
    uint32_t mh = hdr.height;
    for (uint32_t m = 0; m < declaredMips; ++m) {
        uint32_t rowB = 0, numR = 0;
        ComputeMipRowLayout(mw, mh, layout, rowB, numR);
        const size_t mipBytes = static_cast<size_t>(rowB) * static_cast<size_t>(numR);
        if (cursor + mipBytes > totalSize) {
            break;
        }
        D3D11_SUBRESOURCE_DATA sd{};
        sd.pSysMem = base + cursor;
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
    // Only immutable/default shader-readable 2D non-MSAA single-slice textures
    if ((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0) return false;
    if ((desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) != 0) return false;
    if (desc.Usage == D3D11_USAGE_DYNAMIC || desc.Usage == D3D11_USAGE_STAGING) return false;
    if (desc.CPUAccessFlags != 0) return false;
    constexpr UINT kDisallowedMisc =
        D3D11_RESOURCE_MISC_TEXTURECUBE |
        D3D11_RESOURCE_MISC_SHARED |
        D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
        D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
        D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
    if ((desc.MiscFlags & kDisallowedMisc) != 0) return false;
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

void TextureOverrideEngine::ClearCache() {
    std::list<CachedOverrideEntry> toDestroy;
    {
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        toDestroy.swap(m_cacheList);
        m_cacheMap.clear();
        m_cacheBytes = 0;
        m_cacheDevice = nullptr;
        m_cacheGeneration = 0;
    }
    // Destroy COM texture references outside the lock.
}

TextureOverrideStats TextureOverrideEngine::GetStats() const {
    TextureOverrideStats s{};
    s.totalHashedTextures = m_totalHashed.load(std::memory_order_relaxed);
    s.overrideHitCount = m_overrideHits.load(std::memory_order_relaxed);
    s.cacheHitCount = m_cacheHits.load(std::memory_order_relaxed);
    s.overrideFailCount = m_overrideFails.load(std::memory_order_relaxed);
    s.dumpedCount = m_dumpedCount.load(std::memory_order_relaxed);
    s.extraVramBytes = m_extraVramBytes ? m_extraVramBytes->load(std::memory_order_relaxed) : 0;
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

    m_hooksInstalled = (m_createTex2DTarget != nullptr && m_createSrvTarget != nullptr);
    core::LogInfo(
        "[TextureOverride] D3D11 Texture Override hooks %s (CreateTex2D=%s, CreateSRV=%s, UpdateSub=%s, PrivateData=LifetimeBound).",
        m_hooksInstalled ? "ARMED" : "FAILED",
        m_createTex2DTarget ? "OK" : "No",
        m_createSrvTarget ? "OK" : "No",
        m_updateSubTarget ? "OK" : "No"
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
    unhook(m_updateSubTarget,   "ID3D11DeviceContext::UpdateSubresource");
    unhook(m_createSrvTarget,   "ID3D11Device::CreateShaderResourceView");
    unhook(m_createTex2DTarget, "ID3D11Device::CreateTexture2D");

    ClearCache();
    m_hooksInstalled = false;
}

bool TextureOverrideEngine::AcquireOverrideTexture(
    ID3D11Device* device,
    uint64_t hash,
    const std::filesystem::path& filePath,
    const D3D11_TEXTURE2D_DESC& origDesc,
    ID3D11Texture2D** outTex,
    OverriddenTexMeta& outMeta,
    bool& outCacheHit) {
    outCacheHit = false;
    if (!device || !outTex) {
        return false;
    }

    const uint8_t formatClass = IsTypelessFormat(origDesc.Format)
        ? 2u
        : (IsSrgbFormat(origDesc.Format) ? 1u : 0u);
    const uint64_t modGen = ModManager::Get().GetGeneration();
    const TextureCacheKey key{ device, hash, formatClass };

    {
        std::list<CachedOverrideEntry> staleToDestroy;
        std::lock_guard<std::mutex> lock(m_cacheMutex);
        if (m_cacheGeneration != modGen || (m_cacheDevice != nullptr && m_cacheDevice != device)) {
            staleToDestroy.swap(m_cacheList);
            m_cacheMap.clear();
            m_cacheBytes = 0;
            m_cacheGeneration = modGen;
            m_cacheDevice = device;
        } else {
            auto it = m_cacheMap.find(key);
            if (it != m_cacheMap.end()) {
                m_cacheList.splice(m_cacheList.begin(), m_cacheList, it->second);
                auto& entry = *it->second;
                if (entry.texture) {
                    entry.texture->AddRef();
                    *outTex = entry.texture.Get();
                    outMeta = entry.meta;
                    outCacheHit = true;
                    m_cacheHits.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
            }
        }
    }

    ID3D11Texture2D* tex4k = nullptr;
    bool createdImmutable = false;
    uint64_t overrideVramBytes = 0;
    if (!CreateOverrideTextureFromFile(device, filePath, origDesc, &tex4k, outMeta, createdImmutable, overrideVramBytes) || !tex4k) {
        return false;
    }

    // Attach lifetime-bound metadata and VRAM lease strictly once upon initial creation
    // so cache hits never re-attach or double-count VramLeaseObject.
    tex4k->SetPrivateData(kGuidOverriddenMeta, sizeof(OverriddenTexMeta), &outMeta);
    if (outMeta.vramDeltaBytes > 0) {
        ComPtr<IUnknown> lease;
        lease.Attach(new VramLeaseObject(m_extraVramBytes, outMeta.vramDeltaBytes));
        tex4k->SetPrivateDataInterface(kGuidVramLease, lease.Get());
    }

    if (createdImmutable && overrideVramBytes > 0 && overrideVramBytes <= kMaxSingleCacheEntryBytes) {
        std::vector<ComPtr<ID3D11Texture2D>> evicted;
        {
            std::lock_guard<std::mutex> lock(m_cacheMutex);
            if (m_cacheGeneration == modGen && (m_cacheDevice == nullptr || m_cacheDevice == device)) {
                if (m_cacheDevice == nullptr) {
                    m_cacheDevice = device;
                }
                if (m_cacheMap.find(key) == m_cacheMap.end()) {
                    CachedOverrideEntry entry{};
                    entry.key = key;
                    entry.texture = tex4k; // AddRefs tex4k
                    entry.meta = outMeta;
                    entry.vramBytes = overrideVramBytes;
                    m_cacheList.push_front(std::move(entry));
                    m_cacheMap.emplace(key, m_cacheList.begin());
                    m_cacheBytes += overrideVramBytes;

                    while (!m_cacheList.empty() &&
                           (m_cacheBytes > kMaxCacheBytes || m_cacheList.size() > kMaxCacheEntries)) {
                        auto& victim = m_cacheList.back();
                        m_cacheMap.erase(victim.key);
                        if (m_cacheBytes >= victim.vramBytes) {
                            m_cacheBytes -= victim.vramBytes;
                        } else {
                            m_cacheBytes = 0;
                        }
                        if (victim.texture) {
                            evicted.push_back(std::move(victim.texture));
                        }
                        m_cacheList.pop_back();
                    }
                }
            }
        }
        // Release evicted COM textures after unlocking m_cacheMutex.
    }

    *outTex = tex4k;
    return true;
}

bool TextureOverrideEngine::CreateOverrideTextureFromFile(
    ID3D11Device* device,
    const std::filesystem::path& filePath,
    const D3D11_TEXTURE2D_DESC& origDesc,
    ID3D11Texture2D** outTex,
    OverriddenTexMeta& outMeta,
    bool& outCreatedImmutable,
    uint64_t& outOverrideVramBytes) {
    outCreatedImmutable = false;
    outOverrideVramBytes = 0;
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
    if (SUCCEEDED(hr) && outTex && *outTex) {
        outCreatedImmutable = true;
    } else {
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
    outOverrideVramBytes = newBytes;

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
                        LARGE_INTEGER freq{}, t0{};
                        QueryPerformanceFrequency(&freq);
                        QueryPerformanceCounter(&t0);

                        g_inTextureOverride = true;
                        ID3D11Texture2D* tex4k = nullptr;
                        OverriddenTexMeta meta{};
                        bool cacheHit = false;
                        const bool ok = self.AcquireOverrideTexture(device, hash, *overridePath, *pDesc, &tex4k, meta, cacheHit);
                        g_inTextureOverride = false;

                        const double loadMs = ElapsedMsSince(t0, freq);
                        if (ok && tex4k) {
                            *ppTexture2D = tex4k;
                            const uint64_t hits = self.m_overrideHits.fetch_add(1, std::memory_order_relaxed) + 1;
                            const uint64_t cacheHits = self.m_cacheHits.load(std::memory_order_relaxed);
                            const double activeVramMB = self.m_extraVramBytes
                                ? (static_cast<double>(self.m_extraVramBytes->load(std::memory_order_relaxed)) / (1024.0 * 1024.0))
                                : 0.0;
                            if (hits <= 20 || (hits % 100) == 0) {
                                core::LogInfo(
                                    "[TextureOverride] Swapped #%llu [%s]: hash=%016llx (%ux%u fmt=%d -> %ux%u fmt=%d, %.1f ms, CacheHits=%llu, ActiveExtraVRAM=%.1f MB, '%s')",
                                    static_cast<unsigned long long>(hits),
                                    cacheHit ? "CACHE" : "DISK",
                                    static_cast<unsigned long long>(hash),
                                    meta.origWidth, meta.origHeight, static_cast<int>(meta.origFormat),
                                    meta.overrideWidth, meta.overrideHeight, static_cast<int>(meta.overrideFormat),
                                    loadMs,
                                    static_cast<unsigned long long>(cacheHits),
                                    activeVramMB,
                                    overridePath->filename().string().c_str()
                                );
                            }
                            if (!cacheHit && loadMs > 8.0) {
                                const uint32_t warnIdx = self.m_slowWarnCount.fetch_add(1, std::memory_order_relaxed);
                                if (warnIdx < kMaxSlowWarnings) {
                                    core::LogWarn(
                                        "[TextureOverride] Slow cold load (%.1f ms, #%u): '%s' (%ux%u -> %ux%u)",
                                        loadMs,
                                        warnIdx + 1u,
                                        overridePath->filename().string().c_str(),
                                        meta.origWidth, meta.origHeight,
                                        meta.overrideWidth, meta.overrideHeight
                                    );
                                }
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
        // Case B: Empty DEFAULT texture that may receive mip0 later via UpdateSubresource
        if (!pInitialData && (hasOverrides || dumping) &&
            pDesc->Usage == D3D11_USAGE_DEFAULT && ShouldConsiderTexture(*pDesc)) {
            PendingTexMeta pending{ pDesc->Width, pDesc->Height, pDesc->Format, pDesc->MipLevels };
            (*ppTexture2D)->SetPrivateData(kGuidPendingMeta, sizeof(PendingTexMeta), &pending);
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

    // Never touch buffers, Texture1D, or Texture3D (common VFX resources)
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    pResource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        return self.m_origCreateSRV(device, pResource, pDesc, ppSRView);
    }

    OverriddenTexMeta meta{};
    UINT metaSz = sizeof(OverriddenTexMeta);
    if (SUCCEEDED(pResource->GetPrivateData(kGuidOverriddenMeta, &metaSz, &meta)) &&
        metaSz == sizeof(OverriddenTexMeta)) {
        if (pDesc) {
            D3D11_SHADER_RESOURCE_VIEW_DESC adapted = *pDesc;
            const DXGI_FORMAT reqFmt = (pDesc->Format == DXGI_FORMAT_UNKNOWN) ? meta.origFormat : pDesc->Format;
            adapted.Format = AdaptSrvFormatForOverride(meta.overrideFormat, reqFmt);
            if (adapted.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
                adapted.Texture2D.MostDetailedMip = 0;
                adapted.Texture2D.MipLevels = static_cast<UINT>(-1);
            } else if (adapted.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
                adapted.Texture2DArray.MostDetailedMip = 0;
                adapted.Texture2DArray.MipLevels = static_cast<UINT>(-1);
            }
            HRESULT hr = self.m_origCreateSRV(device, pResource, &adapted, ppSRView);
            if (FAILED(hr)) {
                core::LogWarn(
                    "[TextureOverride] CreateSRV failed for overridden tex (hr=0x%08X, origFmt=%d, ovFmt=%d, reqFmt=%d, dim=%d); retrying fallback.",
                    static_cast<unsigned int>(hr),
                    static_cast<int>(meta.origFormat),
                    static_cast<int>(meta.overrideFormat),
                    static_cast<int>(pDesc->Format),
                    static_cast<int>(pDesc->ViewDimension)
                );
                if (IsTypelessFormat(meta.overrideFormat)) {
                    D3D11_SHADER_RESOURCE_VIEW_DESC fb{};
                    fb.Format = AdaptSrvFormatForOverride(meta.overrideFormat, meta.origFormat);
                    fb.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                    fb.Texture2D.MostDetailedMip = 0;
                    fb.Texture2D.MipLevels = static_cast<UINT>(-1);
                    hr = self.m_origCreateSRV(device, pResource, &fb, ppSRView);
                } else {
                    hr = self.m_origCreateSRV(device, pResource, nullptr, ppSRView);
                }
            }
            return hr;
        }
        if (IsTypelessFormat(meta.overrideFormat)) {
            D3D11_SHADER_RESOURCE_VIEW_DESC adapted{};
            adapted.Format = AdaptSrvFormatForOverride(meta.overrideFormat, meta.origFormat);
            adapted.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            adapted.Texture2D.MostDetailedMip = 0;
            adapted.Texture2D.MipLevels = static_cast<UINT>(-1);
            const HRESULT hr = self.m_origCreateSRV(device, pResource, &adapted, ppSRView);
            if (FAILED(hr)) {
                core::LogWarn(
                    "[TextureOverride] CreateSRV(null) failed for typeless overridden tex (hr=0x%08X, origFmt=%d, ovFmt=%d).",
                    static_cast<unsigned int>(hr),
                    static_cast<int>(meta.origFormat),
                    static_cast<int>(meta.overrideFormat)
                );
            }
            return hr;
        }
        const HRESULT hr = self.m_origCreateSRV(device, pResource, nullptr, ppSRView);
        if (FAILED(hr)) {
            core::LogWarn(
                "[TextureOverride] CreateSRV(null) failed for overridden tex (hr=0x%08X, origFmt=%d, ovFmt=%d).",
                static_cast<unsigned int>(hr),
                static_cast<int>(meta.origFormat),
                static_cast<int>(meta.overrideFormat)
            );
        }
        return hr;
    }

    IUnknown* rawUnk = nullptr;
    UINT unkSz = sizeof(rawUnk);
    if (SUCCEEDED(pResource->GetPrivateData(kGuidDynamicSwap, &unkSz, &rawUnk)) && rawUnk) {
        // GetPrivateData already AddRef'd rawUnk; Attach ensures release on scope exit.
        ComPtr<IUnknown> swapGuard;
        swapGuard.Attach(rawUnk);
        auto* swap = static_cast<DynamicSwapObject*>(swapGuard.Get());
        if (swap->tex4k) {
            D3D11_SHADER_RESOURCE_VIEW_DESC adapted{};
            if (pDesc) {
                adapted = *pDesc;
                const DXGI_FORMAT reqFmt = (pDesc->Format == DXGI_FORMAT_UNKNOWN) ? swap->origFormat : pDesc->Format;
                adapted.Format = AdaptSrvFormatForOverride(swap->overrideFormat, reqFmt);
            } else {
                adapted.Format = AdaptSrvFormatForOverride(swap->overrideFormat, swap->origFormat);
                adapted.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            }
            if (adapted.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
                adapted.Texture2D.MostDetailedMip = 0;
                adapted.Texture2D.MipLevels = swap->overrideMipLevels;
            } else if (adapted.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
                adapted.Texture2DArray.MostDetailedMip = 0;
                adapted.Texture2DArray.MipLevels = swap->overrideMipLevels;
            }
            HRESULT hr = self.m_origCreateSRV(device, swap->tex4k.Get(), &adapted, ppSRView);
            if (FAILED(hr)) {
                core::LogWarn(
                    "[TextureOverride] CreateSRV failed for dynamic swap tex (hr=0x%08X, origFmt=%d, ovFmt=%d); falling back to original resource.",
                    static_cast<unsigned int>(hr),
                    static_cast<int>(swap->origFormat),
                    static_cast<int>(swap->overrideFormat)
                );
                hr = self.m_origCreateSRV(device, pResource, pDesc, ppSRView);
            }
            return hr;
        }
    }

    return self.m_origCreateSRV(device, pResource, pDesc, ppSRView);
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

    // Only inspect full mip0 uploads on tracked empty DEFAULT Texture2D resources
    if (g_inTextureOverride || !pDstResource || DstSubresource != 0 || pDstBox != nullptr || !pSrcData) {
        return;
    }

    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    pDstResource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        return;
    }

    PendingTexMeta pending{};
    UINT pendSz = sizeof(PendingTexMeta);
    if (FAILED(pDstResource->GetPrivateData(kGuidPendingMeta, &pendSz, &pending)) ||
        pendSz != sizeof(PendingTexMeta)) {
        return;
    }
    // Clear immediately so subsequent updates never re-hash this texture
    pDstResource->SetPrivateData(kGuidPendingMeta, 0, nullptr);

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

    if (!core::ConfigManager::Get().enableModLoader || !ModManager::Get().HasTextureOverrides()) return;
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

    LARGE_INTEGER freq{}, t0{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    g_inTextureOverride = true;
    ID3D11Texture2D* tex4k = nullptr;
    OverriddenTexMeta meta{};
    bool cacheHit = false;
    const bool ok = self.AcquireOverrideTexture(dev.Get(), hash, *overridePath, origDesc, &tex4k, meta, cacheHit);
    g_inTextureOverride = false;

    const double loadMs = ElapsedMsSince(t0, freq);
    if (ok && tex4k) {
        // DynamicSwapObject takes ownership of our ref via ComPtr; transfer with Release after Attach.
        auto* swapObj = new DynamicSwapObject(tex4k, meta.origFormat, meta.overrideFormat, meta.overrideMipLevels);
        tex4k->Release();
        pDstResource->SetPrivateDataInterface(kGuidDynamicSwap, swapObj);
        swapObj->Release();

        const uint64_t hits = self.m_overrideHits.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t cacheHits = self.m_cacheHits.load(std::memory_order_relaxed);
        const double activeVramMB = self.m_extraVramBytes
            ? (static_cast<double>(self.m_extraVramBytes->load(std::memory_order_relaxed)) / (1024.0 * 1024.0))
            : 0.0;
        if (hits <= 20 || (hits % 100) == 0) {
            core::LogInfo(
                "[TextureOverride] DynamicSwap #%llu [%s]: hash=%016llx (%ux%u fmt=%d -> %ux%u fmt=%d, %.1f ms, CacheHits=%llu, ActiveExtraVRAM=%.1f MB, '%s')",
                static_cast<unsigned long long>(hits),
                cacheHit ? "CACHE" : "DISK",
                static_cast<unsigned long long>(hash),
                meta.origWidth, meta.origHeight, static_cast<int>(meta.origFormat),
                meta.overrideWidth, meta.overrideHeight, static_cast<int>(meta.overrideFormat),
                loadMs,
                static_cast<unsigned long long>(cacheHits),
                activeVramMB,
                overridePath->filename().string().c_str()
            );
        }
        if (!cacheHit && loadMs > 8.0) {
            const uint32_t warnIdx = self.m_slowWarnCount.fetch_add(1, std::memory_order_relaxed);
            if (warnIdx < kMaxSlowWarnings) {
                core::LogWarn(
                    "[TextureOverride] Slow dynamic cold load (%.1f ms, #%u): '%s' (%ux%u -> %ux%u)",
                    loadMs,
                    warnIdx + 1u,
                    overridePath->filename().string().c_str(),
                    meta.origWidth, meta.origHeight,
                    meta.overrideWidth, meta.overrideHeight
                );
            }
        }
    } else {
        if (tex4k) tex4k->Release();
        self.m_overrideFails.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace p5s::mods
