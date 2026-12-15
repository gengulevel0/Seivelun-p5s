#pragma once

#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace p5s::mods {

struct TextureOverrideStats {
    uint64_t totalHashedTextures = 0;
    uint64_t overrideHitCount = 0;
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

    struct DynamicSwapEntry {
        ID3D11Texture2D* tex4k = nullptr;            // AddRef'd
        ID3D11ShaderResourceView* srv4k = nullptr;   // AddRef'd
        DXGI_FORMAT overrideFormat = DXGI_FORMAT_UNKNOWN;
        UINT overrideMipLevels = 1;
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

    static void WINAPI DetourPSSetShaderResources(
        ID3D11DeviceContext* context,
        UINT StartSlot,
        UINT NumViews,
        ID3D11ShaderResourceView* const* ppShaderResourceViews
    );

    bool CreateOverrideTextureFromFile(
        ID3D11Device* device,
        const std::filesystem::path& filePath,
        const D3D11_TEXTURE2D_DESC& origDesc,
        ID3D11Texture2D** outTex,
        OverriddenTexMeta& outMeta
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
    using FnPSSetShaderResources = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*);

    FnCreateTexture2D m_origCreateTexture2D = nullptr;
    FnCreateSRV m_origCreateSRV = nullptr;
    FnUpdateSubresource m_origUpdateSubresource = nullptr;
    FnPSSetShaderResources m_origPSSetShaderResources = nullptr;

    void* m_createTex2DTarget = nullptr;
    void* m_createSrvTarget = nullptr;
    void* m_updateSubTarget = nullptr;
    void* m_psSetSrvTarget = nullptr;
    bool m_hooksInstalled = false;

    mutable std::mutex m_mutex;
    std::unordered_map<void*, OverriddenTexMeta> m_overriddenTextures;
    std::unordered_map<void*, PendingTexMeta> m_pendingTextures;
    std::unordered_map<void*, DynamicSwapEntry> m_dynamicTexSwaps; // origTex -> 4K tex/srv
    std::unordered_map<void*, ID3D11ShaderResourceView*> m_srvSubstitutions; // origSRV -> 4K SRV
    std::atomic<bool> m_hasSrvSubstitutions{false};

    std::filesystem::path m_dumpDir;
    std::atomic<bool> m_dumpEnabled{false};
    std::unordered_set<uint64_t> m_dumpedHashes;

    std::atomic<uint64_t> m_totalHashed{0};
    std::atomic<uint64_t> m_overrideHits{0};
    std::atomic<uint64_t> m_overrideFails{0};
    std::atomic<uint64_t> m_dumpedCount{0};
    std::atomic<uint64_t> m_extraVramBytes{0};
};

} // namespace p5s::mods
