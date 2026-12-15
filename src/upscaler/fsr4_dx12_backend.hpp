#pragma once

#include "upscaler/upscaler_interface.hpp"

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <filesystem>
#include <string>

namespace p5s::upscaler {

struct Fsr4InteropSurfaces {
    // DX11 views into DX12-shared resources (filled by DX11 Prep CS before Dispatch)
    ID3D11Texture2D* colorInDx11 = nullptr;
    ID3D11UnorderedAccessView* colorInUav = nullptr;

    ID3D11Texture2D* depthInDx11 = nullptr;
    ID3D11UnorderedAccessView* depthInUav = nullptr;

    ID3D11Texture2D* mvInDx11 = nullptr;
    ID3D11UnorderedAccessView* mvInUav = nullptr;

    // DX11 view of DX12-shared FSR 4 upscaled output
    ID3D11Texture2D* outputOutDx11 = nullptr;
};

// AMD FidelityFX Super Resolution 4 (SDK v2.4.0 / FSR 4.1.2) backend running
// inside a DirectX 11 game via hardware-fenced DX11 <-> DX12 Shared Resource Interop.
class Fsr4Dx12Backend {
public:
    Fsr4Dx12Backend() = default;
    ~Fsr4Dx12Backend();

    bool LoadRuntime(const std::filesystem::path& moduleDir);
    bool Initialize(
        ID3D11Device* d3d11Device,
        ID3D11DeviceContext* d3d11Context,
        uint32_t renderWidth,
        uint32_t renderHeight,
        uint32_t displayWidth,
        uint32_t displayHeight
    );
    void Shutdown();

    bool IsReady() const { return m_ready; }
    bool IsRuntimeLoaded() const { return m_loaderDll != nullptr; }
    const std::string& ProviderVersion() const { return m_providerVersion; }
    const std::string& StatusMessage() const { return m_statusMessage; }

    Fsr4InteropSurfaces GetInteropSurfaces() const;

    // Runs FSR 4 on DX12 with full GPU-to-GPU shared fence sync (zero CPU stall per frame)
    bool Dispatch(
        uint32_t renderWidth,
        uint32_t renderHeight,
        uint32_t displayWidth,
        uint32_t displayHeight,
        float jitterX,
        float jitterY,
        float frameTimeDeltaMs,
        float sharpness,
        bool resetHistory
    );

private:
    bool CreateDx12DeviceForAdapter(ID3D11Device* d3d11Device);
    bool CreateSharedFences();
    bool CreateSharedTextures(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH);
    bool CreateFfxContext(uint32_t maxRenderW, uint32_t maxRenderH, uint32_t displayW, uint32_t displayH);
    void WaitDx12Idle();

    HMODULE m_loaderDll = nullptr;
    void* m_ffxContext = nullptr;

    // Dynamically resolved FidelityFX API v2 entry points
    void* m_pfnCreateContext = nullptr;
    void* m_pfnDestroyContext = nullptr;
    void* m_pfnDispatch = nullptr;
    void* m_pfnQuery = nullptr;

    Microsoft::WRL::ComPtr<ID3D11Device5> m_d3d11Device5;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> m_d3d11Context4;

    static constexpr uint32_t kNumAllocSlots = 3;

    Microsoft::WRL::ComPtr<ID3D12Device> m_d3d12Device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_cmdQueue;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_cmdAllocs[kNumAllocSlots];
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_cmdList;

    // Single unified DX11-created shared fence (opened on DX12 via OpenSharedHandle)
    Microsoft::WRL::ComPtr<ID3D11Fence> m_d11Fence;
    Microsoft::WRL::ComPtr<ID3D12Fence> m_d12Fence;
    HANDLE m_cpuWaitEvent = nullptr;
    uint64_t m_fenceValue = 0;
    uint64_t m_slotFenceValues[kNumAllocSlots] = {};
    uint32_t m_slotIndex = 0;
    uint64_t m_dispatchCount = 0;

    // Shared resources (created on DX12, opened on DX11)
    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12Color;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_d11Color;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_d11ColorUav;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12Depth;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_d11Depth;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_d11DepthUav;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12MV;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_d11MV;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_d11MVUav;

    Microsoft::WRL::ComPtr<ID3D12Resource> m_d12Output;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_d11Output;

    uint32_t m_allocRenderW = 0;
    uint32_t m_allocRenderH = 0;
    uint32_t m_allocDisplayW = 0;
    uint32_t m_allocDisplayH = 0;

    bool m_ready = false;
    std::string m_providerVersion = "Not initialized";
    std::string m_statusMessage = "Idle";
};

} // namespace p5s::upscaler
