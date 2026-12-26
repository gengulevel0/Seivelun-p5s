#pragma once

#include "core/config.hpp"
#include "upscaler/dlss_dx11_backend.hpp"
#include "upscaler/fsr4_dx12_backend.hpp"
#include "upscaler/xess_dx12_backend.hpp"

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>

namespace p5s::upscaler {

struct UpscalePipelineStatus {
    bool initialized = false;
    bool activeThisFrame = false;
    bool fsr4DllAvailable = false;
    bool dlssSupported = false;
    bool xessDllAvailable = false;
    bool cameraMvActive = false;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    uint64_t upscaledFrames = 0;
    float lastJitterX = 0.0f;
    float lastJitterY = 0.0f;
    bool resetEachFrameWorkaround = false;
    bool dlssDrsOverridden = false;
    std::string dlssDrsOverrideLabel;
    std::string activeProvider = "None";
    std::string statusText = "Off (Native Bilinear)";
};

class P5SUpscalePipeline {
public:
    static P5SUpscalePipeline& Get();

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* immediateCtx, const std::filesystem::path& moduleDir);
    void Shutdown();

    // Frame lifecycle (called from D3D11Hook on Present thread)
    void OnBeginFrame(IDXGISwapChain* swapChain, float frameTimeDeltaMs);
    void OnResizeBuffers();

    using FnRSSetViewports    = void(WINAPI*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
    using FnRSSetScissorRects = void(WINAPI*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);

    // Called from D3D11 hooks on Deferred or Immediate context
    void OnClearDepthStencilView(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT clearFlags, FLOAT depth);

    // Zero-lock pass-level viewport jitter, ultrawide 16:9 UI centering & DSV tracking
    void OnOMSetRenderTargets(
        ID3D11DeviceContext* ctx,
        ID3D11DepthStencilView* dsv,
        FnRSSetViewports origRSSetViewports,
        FnRSSetScissorRects origRSSetScissorRects);
    void OnRSSetViewports(ID3D11DeviceContext* ctx, UINT numViewports, const D3D11_VIEWPORT* viewports, FnRSSetViewports origRSSetViewports);
    void OnRSSetScissorRects(ID3D11DeviceContext* ctx, UINT numRects, const D3D11_RECT* rects, FnRSSetScissorRects origRSSetScissorRects);
    void OnContextStateCleared(ID3D11DeviceContext* ctx);

    // Returns true if we swapped SRV[0] to our upscaled output texture for Pass #526 (caller must call EndDrawIndexedIntercept right after real DrawIndexed)
    bool BeginDrawIndexedIntercept(
        ID3D11DeviceContext* ctx,
        UINT indexCount,
        ID3D11ShaderResourceView*& outOriginalSrv0
    );
    void EndDrawIndexedIntercept(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* originalSrv0);

    // Returns true if P5S is blitting 1:1 3D scene color -> BackBuffer via CopyResource (e.g. RenderScale 1.0 Native AA),
    // replacing src with our BGRA 4K upscaled mirror texture.
    bool TryInterceptCopyResource(
        ID3D11DeviceContext* ctx,
        ID3D11Resource* dst,
        ID3D11Resource* src,
        ID3D11Resource*& outReplacementSrc
    );

    // Lock-free lazy jitter toggle & once-per-frame Camera ViewProj CB snapshot (zero overhead on 3D mesh streams;
    // guarantees fullscreen deferred lighting/shadow/SSAO/post passes are NEVER subpixel-jittered!)
    void On3DGeometryDraw(ID3D11DeviceContext* ctx, UINT indexCount, FnRSSetViewports origRSSetViewports);
    void OnNon3DOrFullscreenDraw(ID3D11DeviceContext* ctx, FnRSSetViewports origRSSetViewports);

    // Deferred command list tracking (NO FinishCommandList split -> preserves 100% of P5S dynamic font buffers!)
    void OnFinishCommandList(ID3D11DeviceContext* deferredCtx, ID3D11CommandList* cmdList, bool restoreDeferredState);
    void OnAfterExecuteCommandList(ID3D11DeviceContext* immCtx, ID3D11CommandList* cmdList);

    UpscalePipelineStatus GetStatus() const;
    // Lock-free zero-allocation snapshot for per-frame HUD rendering
    void GetFastHudMetrics(uint32_t& outRenderW, uint32_t& outRenderH, uint32_t& outDisplayW, uint32_t& outDisplayH) const {
        const uint32_t lw = m_atomicLastRenderW.load(std::memory_order_relaxed);
        const uint32_t lh = m_atomicLastRenderH.load(std::memory_order_relaxed);
        outRenderW = (lw > 0u) ? lw : m_atomicSceneW.load(std::memory_order_relaxed);
        outRenderH = (lh > 0u) ? lh : m_atomicSceneH.load(std::memory_order_relaxed);
        outDisplayW = m_atomicDisplayW.load(std::memory_order_relaxed);
        outDisplayH = m_atomicDisplayH.load(std::memory_order_relaxed);
    }
    bool& ResetEachFrameFlag() { return m_resetEachFrame; }
    bool& SplitCompareFlag() { return m_splitCompare; }
    bool& EnableJitterFlag() { return m_enableJitter; }
    bool& FlipJitterSignFlag() { return m_flipJitterSign; }
    bool& EnableCameraMvFlag() { return m_enableCameraMv; }

    // Apply Steam v1.03 native Render Scale hint or switch backend cleanly
    void RequestHistoryReset() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_forceResetNextFrame = true;
        m_consecutiveErrors = 0;
    }

    // Called right after live RenderScale hot-switch so the pipeline cleanly picks up the new 3D resolution
    void OnRenderScaleHotSwitched();

private:
    P5SUpscalePipeline() = default;

    struct PendingUpscaleJob {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> sceneColor;
        DXGI_FORMAT colorSrvFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> sceneDepth;
        DXGI_FORMAT depthTexFormat = DXGI_FORMAT_R32G8X24_TYPELESS;
        uint32_t renderW = 0;
        uint32_t renderH = 0;
        uint32_t displayW = 0;
        uint32_t displayH = 0;
        float jitterX = 0.0f;
        float jitterY = 0.0f;
        float vpJitterX = 0.0f;
        float vpJitterY = 0.0f;
        bool usedProjJitter = false;
        bool hasCameraSnap = false;
        bool outputNeedsBgraMirror = false;
    };

    bool CompilePrepComputeShader();
    bool EnsureCameraBuffers();
    bool EnsureDisplayMirror(uint32_t displayW, uint32_t displayH, bool srgbView);
    bool EnsureDisplayMirrorBgra(uint32_t displayW, uint32_t displayH);
    bool EnsureNativeSceneCapture(uint32_t displayW, uint32_t displayH);
    bool ExecuteUpscaleJob(ID3D11DeviceContext* immCtx, const PendingUpscaleJob& job);

    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_immediateCtx = nullptr;
    std::filesystem::path m_moduleDir;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_reprojCS;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_prepCS;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_splitCompareCS;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_copyToBgraCS;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_linearClampSampler;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_cameraSnapBuf;      // 160B copy of Pass #17 VS CB b0 (curr ViewProj at +0x00)
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_prevCameraSnapBuf;  // 160B copy from previous frame (prev ViewProj at +0x00)
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_reprojBuf;          // 80B StructuredBuffer (float4x4 reproj + uint4 valid)
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_reprojUav;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_reprojSrv;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_prepParamsCb;       // 16B CB: (jitterX, jitterY, enableMv, 0)
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_displayMirrorTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_displayMirrorSrv;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_displayMirrorRawSrv;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_displayMirrorUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_displayMirrorBgra;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_displayMirrorBgraUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_nativeSceneCaptureTex;
    // Cached transient SRVs for P5S scene Color & Depth (eliminates per-frame CreateShaderResourceView!)
    ID3D11Texture2D* m_cachedColorKey = nullptr;
    DXGI_FORMAT m_cachedColorFmt = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cachedColorSrv;
    ID3D11Texture2D* m_cachedDepthKey = nullptr;
    DXGI_FORMAT m_cachedDepthFmt = DXGI_FORMAT_UNKNOWN;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_cachedDepthSrv;
    uint32_t m_mirrorW = 0;
    uint32_t m_mirrorH = 0;
    uint32_t m_bgraMirrorW = 0;
    uint32_t m_bgraMirrorH = 0;
    uint32_t m_nativeCapW = 0;
    uint32_t m_nativeCapH = 0;
    bool m_mirrorSrgb = false;

    // Backends
    Fsr4Dx12Backend m_fsr4;
    DlssDx11Backend m_dlss;
    XessDx12Backend m_xess;

    // Frame state
    mutable std::mutex m_mutex;
    ID3D11Texture2D* m_backBufferPtr = nullptr;
    uint32_t m_displayW = 0;
    uint32_t m_displayH = 0;
    float m_lastFrameTimeMs = 8.3333f;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_sceneDepthTex;
    uint32_t m_sceneDepthW = 0;
    uint32_t m_sceneDepthH = 0;
    DXGI_FORMAT m_sceneDepthFmt = DXGI_FORMAT_UNKNOWN;

    bool m_interceptedThisFrame = false;
    bool m_saw3DDepthClearThisFrame = false;
    bool m_activeThisFrame = false;
    bool m_mirrorHasValidContent = false;
    bool m_bgraMirrorHasValidContent = false;
    bool m_resetEachFrame = false;
    bool m_splitCompare = false;
    bool m_enableJitter = true;
    bool m_flipJitterSign = false;
    bool m_enableCameraMv = true;
    bool m_forceResetNextFrame = true;
    bool m_hasPrevCameraSnap = false;
    bool m_capturedCameraThis3DFrame = false;
    bool m_cameraMvActiveThisFrame = false;
    bool m_recUsedProjJitter = false;
    core::UpscalerBackend m_lastBackend = core::UpscalerBackend::None;
    uint32_t m_jitterIndex = 0;
    float m_recJitterX = 0.0f;
    float m_recJitterY = 0.0f;
    float m_recVpJitterX = 0.0f;
    float m_recVpJitterY = 0.0f;
    float m_prevMvJitterX = 0.0f;
    float m_prevMvJitterY = 0.0f;
    float m_lastJitterX = 0.0f;
    float m_lastJitterY = 0.0f;
    uint32_t m_consecutiveErrors = 0;
    uint64_t m_upscaledFrames = 0;
    uint32_t m_lastRenderW = 0;
    uint32_t m_lastRenderH = 0;
    bool m_loggedFirstIntercept = false;

    std::unordered_map<ID3D11DeviceContext*, PendingUpscaleJob> m_deferredPendingJobs;
    std::unordered_map<ID3D11CommandList*, PendingUpscaleJob> m_cmdListJobs;

    // Lock-free atomic snapshot for zero-mutex hot-path D3D11 hooks
    std::atomic<uint64_t> m_atomicFrameSeq{0};
    std::atomic<void*> m_atomicBackBufferPtr{nullptr};
    std::atomic<void*> m_atomicSceneDepthPtr{nullptr};
    std::atomic<void*> m_atomicSceneDsvPtr{nullptr};
    std::atomic<void*> m_atomicSceneDsvAltPtr{nullptr};
    std::atomic<void*> m_atomicCamSnapDst{nullptr};
    std::atomic<uint32_t> m_atomicSceneW{0};
    std::atomic<uint32_t> m_atomicSceneH{0};
    std::atomic<uint32_t> m_atomicDisplayW{0};
    std::atomic<uint32_t> m_atomicDisplayH{0};
    std::atomic<uint32_t> m_atomicLastRenderW{0};
    std::atomic<uint32_t> m_atomicLastRenderH{0};
    std::atomic<float> m_atomicVpJitterX{0.0f};
    std::atomic<float> m_atomicVpJitterY{0.0f};
    std::atomic<bool> m_atomicCanJitter{false};
    std::atomic<bool> m_atomicNeedCamSnap{false};
    std::atomic<bool> m_atomicNeedPass526{false};
    // Ultrawide 16:9 centered 2D UI viewport/scissor state (active on non-16:9 displays when UltrawideFixUI=true)
    std::atomic<void*> m_atomicUiDepthPtr{nullptr};
    std::atomic<void*> m_atomicUiDsvPtr{nullptr};
    std::atomic<bool>  m_atomicUiPhaseActive{false};
    std::atomic<bool>  m_atomicFixUiActive{false};
    std::atomic<float> m_atomicUiOffX{0.0f};
    std::atomic<float> m_atomicUiOffY{0.0f};
    std::atomic<float> m_atomicUiScaleX{1.0f};
    std::atomic<float> m_atomicUiScaleY{1.0f};

    bool m_initialized = false;
    std::string m_statusText = "Off (Native Bilinear)";
};

} // namespace p5s::upscaler
