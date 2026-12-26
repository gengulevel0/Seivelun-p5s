#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace p5s::mods {

struct TextureOverrideStats {
    uint64_t totalHashedTextures = 0;
    uint64_t overrideHitCount = 0;
    uint64_t cacheHitCount = 0;
    uint64_t overrideFailCount = 0;
    uint64_t dumpedCount = 0;
    uint64_t extraVramBytes = 0;
};

class TextureOverrideEngine {
public:
    static TextureOverrideEngine& Get();

    // Must be called early (on dummy ID3D11Device in D3D11Hook::Initialize) so we catch
    // textures from the very first frame (boot, fonts, UI).
    bool InstallHooks(ID3D11Device* sampleDevice, ID3D11DeviceContext* sampleContext);
    void Shutdown();

    void SetDumpDirectory(const std::filesystem::path& dataDir);
    void SetDumpEnabled(bool enabled);
    bool IsDumpEnabled() const { return m_dumpEnabled.load(std::memory_order_relaxed); }
    void ClearCache();

    TextureOverrideStats GetStats() const;

private:
    TextureOverrideEngine() = default;

    struct OverriddenTexMeta {
        DXGI_FORMAT origFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT overrideFormat = DXGI_FORMAT_UNKNOWN;
        UINT origWidth = 0;
        UINT origHeight = 0;
        UINT overrideWidth = 0;
        UINT overrideHeight = 0;
        UINT overrideMipLevels = 1;
        uint64_t vramDeltaBytes = 0;
    };

    struct PendingTexMeta {
        UINT width = 0;
        UINT height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT mipLevels = 1;
    };

    struct TextureCacheKey {
        ID3D11Device* device = nullptr;
        uint64_t hash = 0;
        uint8_t formatClass = 0; // 0 = UNORM, 1 = SRGB, 2 = TYPELESS
        bool operator==(const TextureCacheKey& o) const noexcept {
            return device == o.device && hash == o.hash && formatClass == o.formatClass;
        }
    };

    struct TextureCacheKeyHash {
        size_t operator()(const TextureCacheKey& k) const noexcept {
            uint64_t h = k.hash ^ (reinterpret_cast<uintptr_t>(k.device) * 0x9E3779B97F4A7C15ULL);
            h ^= static_cast<uint64_t>(k.formatClass) * 0xBF58476D1CE4E5B9ULL;
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };

    struct CachedOverrideEntry {
        TextureCacheKey key{};
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        OverriddenTexMeta meta{};
        uint64_t vramBytes = 0;
    };

    static HRESULT WINAPI DetourCreateTexture2D(
        ID3D11Device* device,
        const D3D11_TEXTURE2D_DESC* pDesc,
        const D3D11_SUBRESOURCE_DATA* pInitialData,
        ID3D11Texture2D** ppTexture2D
    );

    static HRESULT WINAPI DetourCreateShaderResourceView(
        ID3D11Device* device,
        ID3D11Resource* pResource,
        const D3D11_SHADER_RESOURCE_VIEW_DESC* pDesc,
        ID3D11ShaderResourceView** ppSRView
    );

    static void WINAPI DetourUpdateSubresource(
        ID3D11DeviceContext* context,
        ID3D11Resource* pDstResource,
        UINT DstSubresource,
        const D3D11_BOX* pDstBox,
        const void* pSrcData,
        UINT SrcRowPitch,
        UINT SrcDepthPitch
    );

    bool AcquireOverrideTexture(
        ID3D11Device* device,
        uint64_t hash,
        const std::filesystem::path& filePath,
        const D3D11_TEXTURE2D_DESC& origDesc,
        ID3D11Texture2D** outTex,
        OverriddenTexMeta& outMeta,
        bool& outCacheHit
    );

    bool CreateOverrideTextureFromFile(
        ID3D11Device* device,
        const std::filesystem::path& filePath,
        const D3D11_TEXTURE2D_DESC& origDesc,
        ID3D11Texture2D** outTex,
        OverriddenTexMeta& outMeta,
        bool& outCreatedImmutable,
        uint64_t& outOverrideVramBytes
    );

    void DumpRawTextureDDS(
        uint64_t hash,
        const D3D11_TEXTURE2D_DESC& desc,
        const void* mip0Data,
        UINT mip0RowPitch
    );

    using FnCreateTexture2D = HRESULT(WINAPI*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
    using FnCreateSRV = HRESULT(WINAPI*)(ID3D11Device*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
    using FnUpdateSubresource = void(WINAPI*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);

    FnCreateTexture2D m_origCreateTexture2D = nullptr;
    FnCreateSRV m_origCreateSRV = nullptr;
    FnUpdateSubresource m_origUpdateSubresource = nullptr;

    void* m_createTex2DTarget = nullptr;
    void* m_createSrvTarget = nullptr;
    void* m_updateSubTarget = nullptr;
    bool m_hooksInstalled = false;

    mutable std::mutex m_mutex; // Protects dump directory and dumped hashes only
    std::filesystem::path m_dumpDir;
    std::atomic<bool> m_dumpEnabled{false};
    std::unordered_set<uint64_t> m_dumpedHashes;

    mutable std::mutex m_cacheMutex;
    std::list<CachedOverrideEntry> m_cacheList;
    std::unordered_map<TextureCacheKey, std::list<CachedOverrideEntry>::iterator, TextureCacheKeyHash> m_cacheMap;
    uint64_t m_cacheBytes = 0;
    uint64_t m_cacheGeneration = 0;
    ID3D11Device* m_cacheDevice = nullptr;

    std::atomic<uint64_t> m_totalHashed{0};
    std::atomic<uint64_t> m_overrideHits{0};
    std::atomic<uint64_t> m_cacheHits{0};
    std::atomic<uint64_t> m_overrideFails{0};
    std::atomic<uint64_t> m_dumpedCount{0};
    std::atomic<uint32_t> m_slowWarnCount{0};
    std::shared_ptr<std::atomic<uint64_t>> m_extraVramBytes = std::make_shared<std::atomic<uint64_t>>(0);
};

} // namespace p5s::mods
