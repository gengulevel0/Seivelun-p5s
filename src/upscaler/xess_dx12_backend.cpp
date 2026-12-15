#include "upscaler/xess_dx12_backend.hpp"
#include "core/logger.hpp"

#define XESS_TYPES_ONLY 1
#include <xess/xess_d3d12.h>

#include <dxgi1_4.h>
#include <algorithm>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace p5s::upscaler {

namespace {

using PfnXessGetVersion       = xess_result_t (*)(xess_version_t*);
using PfnXessD3D12CreateCtx   = xess_result_t (*)(ID3D12Device*, xess_context_handle_t*);
using PfnXessDestroyCtx       = xess_result_t (*)(xess_context_handle_t);
using PfnXessD3D12Init        = xess_result_t (*)(xess_context_handle_t, const xess_d3d12_init_params_t*);
using PfnXessD3D12Execute     = xess_result_t (*)(xess_context_handle_t, ID3D12GraphicsCommandList*, const xess_d3d12_execute_params_t*);
using PfnXessSetVelocityScale = xess_result_t (*)(xess_context_handle_t, float, float);

xess_quality_settings_t MapXessQuality(core::UpscalerQuality quality, uint32_t renderW, uint32_t displayW) {
    if (renderW >= displayW) {
        return XESS_QUALITY_SETTING_AA;
    }
    switch (quality) {
        case core::UpscalerQuality::SuperSample20:
        case core::UpscalerQuality::SuperSample15:
        case core::UpscalerQuality::NativeAA:     return XESS_QUALITY_SETTING_AA;
        case core::UpscalerQuality::UltraQuality: return XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS;
        case core::UpscalerQuality::Quality:      return XESS_QUALITY_SETTING_QUALITY;
        case core::UpscalerQuality::Balanced:     return XESS_QUALITY_SETTING_BALANCED;
        case core::UpscalerQuality::Performance:  return XESS_QUALITY_SETTING_PERFORMANCE;
    }
    return XESS_QUALITY_SETTING_QUALITY;
}

bool CreateXessSharedTexPair(
    ID3D12Device* d12Dev,
    ID3D11Device5* d11Dev5,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ComPtr<ID3D12Resource>& outD12,
    ComPtr<ID3D11Texture2D>& outD11) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

    HRESULT hr = d11Dev5->CreateTexture2D(&td, nullptr, outD11.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !outD11) {
        core::LogError("[XeSS] DX11 CreateTexture2D(shared) failed (%ux%u fmt=%d hr=0x%08X)",
                       width, height, static_cast<int>(format), static_cast<unsigned int>(hr));
        return false;
    }

    ComPtr<IDXGIResource1> dxgiRes1;
    hr = outD11.As(&dxgiRes1);
    if (FAILED(hr) || !dxgiRes1) {
        return false;
    }

    HANDLE sharedHandle = nullptr;
    hr = dxgiRes1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle);
    if (FAILED(hr) || !sharedHandle) {
        return false;
    }

    hr = d12Dev->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(outD12.ReleaseAndGetAddressOf()));
    CloseHandle(sharedHandle);
    if (FAILED(hr) || !outD12) {
        core::LogError("[XeSS] ID3D12Device::OpenSharedHandle failed (%ux%u fmt=%d hr=0x%08X)",
                       width, height, static_cast<int>(format), static_cast<unsigned int>(hr));
        return false;
    }

    return true;
}

} // namespace

XessDx12Backend::~XessDx12Backend() {
    Shutdown();
    if (m_xessDll) {
        FreeLibrary(m_xessDll);
        m_xessDll = nullptr;
    }
}

bool XessDx12Backend::LoadRuntime(const std::filesystem::path& moduleDir) {
    if (m_xessDll) {
        return true;
    }

    std::filesystem::path dllPath = moduleDir / L"Seivelun" / L"libxess.dll";
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        dllPath = moduleDir / L"libxess.dll";
    }
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES && moduleDir.has_parent_path()) {
        dllPath = moduleDir.parent_path() / L"libxess.dll";
    }

    m_xessDll = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m_xessDll) {
        m_statusMessage = "Missing libxess.dll in Seivelun\\ folder";
        core::LogWarn("[XeSS] Failed to load %s (err=%lu)", dllPath.string().c_str(), GetLastError());
        return false;
    }

    m_pfnGetVersion       = reinterpret_cast<void*>(GetProcAddress(m_xessDll, "xessGetVersion"));
    m_pfnCreateContext    = reinterpret_cast<void*>(GetProcAddress(m_xessDll, "xessD3D12CreateContext"));
    m_pfnDestroyContext   = reinterpret_cast<void*>(GetProcAddress(m_xessDll, "xessDestroyContext"));
    m_pfnInit             = reinterpret_cast<void*>(GetProcAddress(m_xessDll, "xessD3D12Init"));
    m_pfnExecute          = reinterpret_cast<void*>(GetProcAddress(m_xessDll, "xessD3D12Execute"));
    m_pfnSetVelocityScale = reinterpret_cast<void*>(GetProcAddress(m_xessDll, "xessSetVelocityScale"));

    if (!m_pfnCreateContext || !m_pfnDestroyContext || !m_pfnInit || !m_pfnExecute) {
        m_statusMessage = "Invalid libxess.dll exports";
        FreeLibrary(m_xessDll);
        m_xessDll = nullptr;
        return false;
    }

    if (m_pfnGetVersion) {
        xess_version_t ver{};
        auto fnVer = reinterpret_cast<PfnXessGetVersion>(m_pfnGetVersion);
        if (fnVer(&ver) == XESS_RESULT_SUCCESS) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "Intel XeSS %u.%u.%u", ver.major, ver.minor, ver.patch);
            m_providerVersion = buf;
        }
    }
    if (m_providerVersion == "Not initialized") {
        m_providerVersion = "Intel XeSS 2 (DX12)";
    }

    core::LogInfo("[XeSS] Loaded libxess.dll successfully (%s).", m_providerVersion.c_str());
    return true;
}

bool XessDx12Backend::CreateDx12DeviceForAdapter(ID3D11Device* d3d11Device) {
    if (m_d3d12Device) {
        return true;
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> d11Adapter;
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) ||
        FAILED(dxgiDevice->GetAdapter(d11Adapter.GetAddressOf()))) {
        m_statusMessage = "Failed to query DXGI adapter";
        return false;
    }

    DXGI_ADAPTER_DESC adapterDesc{};
    d11Adapter->GetDesc(&adapterDesc);

    ComPtr<IDXGIFactory4> factory4;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory4.GetAddressOf())))) {
        m_statusMessage = "CreateDXGIFactory1 failed";
        return false;
    }

    ComPtr<IDXGIAdapter1> targetAdapter;
    if (FAILED(factory4->EnumAdapterByLuid(adapterDesc.AdapterLuid, IID_PPV_ARGS(targetAdapter.GetAddressOf())))) {
        m_statusMessage = "EnumAdapterByLuid failed";
        return false;
    }

    HRESULT hr = D3D12CreateDevice(targetAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(m_d3d12Device.GetAddressOf()));
    if (FAILED(hr) || !m_d3d12Device) {
        m_statusMessage = "D3D12CreateDevice failed";
        core::LogError("[XeSS] D3D12CreateDevice failed (hr=0x%08X)", static_cast<unsigned int>(hr));
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    hr = m_d3d12Device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(m_cmdQueue.GetAddressOf()));
    if (FAILED(hr)) {
        m_statusMessage = "CreateCommandQueue failed";
        return false;
    }

    for (uint32_t i = 0; i < kNumAllocSlots; ++i) {
        hr = m_d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(m_cmdAllocs[i].GetAddressOf()));
        if (FAILED(hr)) {
            m_statusMessage = "CreateCommandAllocator failed";
            return false;
        }
        m_slotFenceValues[i] = 0;
    }
    m_slotIndex = 0;

    hr = m_d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_cmdAllocs[0].Get(), nullptr, IID_PPV_ARGS(m_cmdList.GetAddressOf()));
    if (FAILED(hr)) {
        m_statusMessage = "CreateCommandList failed";
        return false;
    }
    m_cmdList->Close();
    return true;
}

bool XessDx12Backend::CreateSharedFences() {
    if (m_d11Fence && m_d12Fence) {
        return true;
    }

    HRESULT hr = m_d3d11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(m_d11Fence.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !m_d11Fence) {
        m_statusMessage = "ID3D11Device5::CreateFence failed";
        return false;
    }

    HANDLE hFence = nullptr;
    hr = m_d11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hFence);
    if (FAILED(hr) || !hFence) {
        m_statusMessage = "ID3D11Fence::CreateSharedHandle failed";
        return false;
    }

    hr = m_d3d12Device->OpenSharedHandle(hFence, IID_PPV_ARGS(m_d12Fence.ReleaseAndGetAddressOf()));
    CloseHandle(hFence);
    if (FAILED(hr) || !m_d12Fence) {
        m_statusMessage = "ID3D12Device::OpenSharedHandle(fence) failed";
        return false;
    }

    if (!m_cpuWaitEvent) {
        m_cpuWaitEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    m_fenceValue = 0;
    return m_cpuWaitEvent != nullptr;
}

bool XessDx12Backend::CreateSharedTextures(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH) {
    m_d11ColorUav.Reset(); m_d11Color.Reset(); m_d12Color.Reset();
    m_d11DepthUav.Reset(); m_d11Depth.Reset(); m_d12Depth.Reset();
    m_d11MVUav.Reset();    m_d11MV.Reset();    m_d12MV.Reset();
    m_d11Output.Reset();   m_d12Output.Reset();

    const bool ok =
        CreateXessSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), renderW, renderH,
                                DXGI_FORMAT_R8G8B8A8_UNORM, m_d12Color, m_d11Color) &&
        CreateXessSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), renderW, renderH,
                                DXGI_FORMAT_R32_FLOAT, m_d12Depth, m_d11Depth) &&
        CreateXessSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), renderW, renderH,
                                DXGI_FORMAT_R16G16_FLOAT, m_d12MV, m_d11MV) &&
        CreateXessSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), displayW, displayH,
                                DXGI_FORMAT_R8G8B8A8_UNORM, m_d12Output, m_d11Output);

    if (!ok) {
        m_statusMessage = "Failed to allocate DX11<->DX12 shared textures";
        return false;
    }

    if (FAILED(m_d3d11Device5->CreateUnorderedAccessView(m_d11Color.Get(), nullptr, m_d11ColorUav.GetAddressOf())) ||
        FAILED(m_d3d11Device5->CreateUnorderedAccessView(m_d11Depth.Get(), nullptr, m_d11DepthUav.GetAddressOf())) ||
        FAILED(m_d3d11Device5->CreateUnorderedAccessView(m_d11MV.Get(), nullptr, m_d11MVUav.GetAddressOf()))) {
        m_statusMessage = "Failed to create DX11 UAVs for XeSS";
        return false;
    }

    m_allocRenderW = renderW;
    m_allocRenderH = renderH;
    m_allocDisplayW = displayW;
    m_allocDisplayH = displayH;
    return true;
}

bool XessDx12Backend::CreateXessContext(
    uint32_t renderW,
    uint32_t renderH,
    uint32_t displayW,
    uint32_t displayH,
    core::UpscalerQuality quality) {
    WaitDx12Idle();

    if (m_xessContext && m_pfnDestroyContext) {
        auto fnDestroy = reinterpret_cast<PfnXessDestroyCtx>(m_pfnDestroyContext);
        fnDestroy(reinterpret_cast<xess_context_handle_t>(m_xessContext));
        m_xessContext = nullptr;
    }

    auto fnCreate = reinterpret_cast<PfnXessD3D12CreateCtx>(m_pfnCreateContext);
    xess_context_handle_t ctx = nullptr;
    xess_result_t rc = fnCreate(m_d3d12Device.Get(), &ctx);
    if (rc != XESS_RESULT_SUCCESS || !ctx) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "xessD3D12CreateContext failed (rc=%d)", static_cast<int>(rc));
        m_statusMessage = buf;
        core::LogError("[XeSS] %s", buf);
        return false;
    }

    const xess_quality_settings_t xq = MapXessQuality(quality, renderW, displayW);
    xess_d3d12_init_params_t params{};
    params.outputResolution = { displayW, displayH };
    params.qualitySetting = xq;
    params.initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR | XESS_INIT_FLAG_INVERTED_DEPTH;

    auto fnInit = reinterpret_cast<PfnXessD3D12Init>(m_pfnInit);
    rc = fnInit(ctx, &params);
    if (rc != XESS_RESULT_SUCCESS) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "xessD3D12Init failed (rc=%d)", static_cast<int>(rc));
        m_statusMessage = buf;
        core::LogError("[XeSS] %s (out=%ux%u, q=%d)", buf, displayW, displayH, static_cast<int>(xq));
        auto fnDestroy = reinterpret_cast<PfnXessDestroyCtx>(m_pfnDestroyContext);
        fnDestroy(ctx);
        return false;
    }

    m_xessContext = reinterpret_cast<void*>(ctx);
    m_activeQualitySetting = static_cast<uint32_t>(xq);
    m_statusMessage = "Active";
    core::LogInfo("[XeSS] Initialized %s context (%ux%u -> %ux%u, quality=%d).",
                  m_providerVersion.c_str(), renderW, renderH, displayW, displayH, static_cast<int>(xq));
    return true;
}

bool XessDx12Backend::Initialize(
    ID3D11Device* d3d11Device,
    ID3D11DeviceContext* d3d11Context,
    uint32_t renderWidth,
    uint32_t renderHeight,
    uint32_t displayWidth,
    uint32_t displayHeight,
    core::UpscalerQuality quality) {
    if (!m_xessDll || !d3d11Device || !d3d11Context) {
        return false;
    }
    if (renderWidth == 0 || renderHeight == 0 || displayWidth == 0 || displayHeight == 0) {
        return false;
    }

    const uint32_t wantQuality = static_cast<uint32_t>(MapXessQuality(quality, renderWidth, displayWidth));
    if (m_ready &&
        m_allocRenderW == renderWidth && m_allocRenderH == renderHeight &&
        m_allocDisplayW == displayWidth && m_allocDisplayH == displayHeight &&
        m_activeQualitySetting == wantQuality) {
        return true;
    }

    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(m_d3d11Device5.ReleaseAndGetAddressOf()))) ||
        FAILED(d3d11Context->QueryInterface(IID_PPV_ARGS(m_d3d11Context4.ReleaseAndGetAddressOf())))) {
        m_statusMessage = "DX11.4 Fence Interop unavailable";
        return false;
    }

    WaitDx12Idle();

    if (!CreateDx12DeviceForAdapter(d3d11Device)) {
        return false;
    }
    if (!CreateSharedFences()) {
        return false;
    }
    if (m_allocRenderW != renderWidth || m_allocRenderH != renderHeight ||
        m_allocDisplayW != displayWidth || m_allocDisplayH != displayHeight) {
        if (!CreateSharedTextures(renderWidth, renderHeight, displayWidth, displayHeight)) {
            return false;
        }
    }
    if (!CreateXessContext(renderWidth, renderHeight, displayWidth, displayHeight, quality)) {
        return false;
    }

    m_ready = true;
    return true;
}

void XessDx12Backend::WaitDx12Idle() {
    if (!m_cmdQueue || !m_d12Fence || !m_cpuWaitEvent) {
        return;
    }
    const uint64_t val = ++m_fenceValue;
    if (SUCCEEDED(m_cmdQueue->Signal(m_d12Fence.Get(), val))) {
        if (m_d12Fence->GetCompletedValue() < val) {
            m_d12Fence->SetEventOnCompletion(val, m_cpuWaitEvent);
            WaitForSingleObject(m_cpuWaitEvent, 2000);
        }
    }
}

void XessDx12Backend::Shutdown() {
    m_ready = false;
    WaitDx12Idle();

    if (m_xessContext && m_pfnDestroyContext) {
        auto fnDestroy = reinterpret_cast<PfnXessDestroyCtx>(m_pfnDestroyContext);
        fnDestroy(reinterpret_cast<xess_context_handle_t>(m_xessContext));
        m_xessContext = nullptr;
    }

    m_d11ColorUav.Reset(); m_d11Color.Reset(); m_d12Color.Reset();
    m_d11DepthUav.Reset(); m_d11Depth.Reset(); m_d12Depth.Reset();
    m_d11MVUav.Reset();    m_d11MV.Reset();    m_d12MV.Reset();
    m_d11Output.Reset();   m_d12Output.Reset();

    m_d12Fence.Reset();
    m_d11Fence.Reset();
    if (m_cpuWaitEvent) {
        CloseHandle(m_cpuWaitEvent);
        m_cpuWaitEvent = nullptr;
    }

    m_cmdList.Reset();
    for (auto& a : m_cmdAllocs) a.Reset();
    for (auto& v : m_slotFenceValues) v = 0;
    m_slotIndex = 0;
    m_cmdQueue.Reset();
    m_d3d12Device.Reset();
    m_d3d11Context4.Reset();
    m_d3d11Device5.Reset();

    m_allocRenderW = m_allocRenderH = m_allocDisplayW = m_allocDisplayH = 0;
    m_activeQualitySetting = 0;
}

XessInteropSurfaces XessDx12Backend::GetInteropSurfaces() const {
    return {
        m_d11Color.Get(), m_d11ColorUav.Get(),
        m_d11Depth.Get(), m_d11DepthUav.Get(),
        m_d11MV.Get(),    m_d11MVUav.Get(),
        m_d11Output.Get()
    };
}

bool XessDx12Backend::Dispatch(
    uint32_t renderWidth,
    uint32_t renderHeight,
    uint32_t displayWidth,
    uint32_t displayHeight,
    float jitterX,
    float jitterY,
    bool resetHistory) {
    if (!m_ready || !m_xessContext || !m_d3d11Context4) {
        return false;
    }

    const uint32_t slot = m_slotIndex;
    m_slotIndex = (m_slotIndex + 1u) % kNumAllocSlots;
    const uint64_t prevSlotFence = m_slotFenceValues[slot];
    if (prevSlotFence != 0 && m_d12Fence->GetCompletedValue() < prevSlotFence) {
        m_d12Fence->SetEventOnCompletion(prevSlotFence, m_cpuWaitEvent);
        if (WaitForSingleObject(m_cpuWaitEvent, 250) != WAIT_OBJECT_0) {
            m_statusMessage = "XeSS DX12 sync timeout";
            return false;
        }
    }

    // Scale our UV-space motion vectors into pixel-space velocity for XeSS
    if (m_pfnSetVelocityScale) {
        auto fnVelScale = reinterpret_cast<PfnXessSetVelocityScale>(m_pfnSetVelocityScale);
        fnVelScale(reinterpret_cast<xess_context_handle_t>(m_xessContext),
                   static_cast<float>(renderWidth),
                   static_cast<float>(renderHeight));
    }

    const uint64_t signalFromD11 = ++m_fenceValue;
    if (FAILED(m_d3d11Context4->Signal(m_d11Fence.Get(), signalFromD11))) {
        return false;
    }
    m_d3d11Context4->Flush();

    auto* alloc = m_cmdAllocs[slot].Get();
    if (FAILED(alloc->Reset()) || FAILED(m_cmdList->Reset(alloc, nullptr))) {
        return false;
    }

    auto setBarrier = [](D3D12_RESOURCE_BARRIER& b, ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
    };

    D3D12_RESOURCE_BARRIER barriersIn[4]{};
    setBarrier(barriersIn[0], m_d12Color.Get(),  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    setBarrier(barriersIn[1], m_d12Depth.Get(),  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    setBarrier(barriersIn[2], m_d12MV.Get(),     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    setBarrier(barriersIn[3], m_d12Output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_cmdList->ResourceBarrier(4, barriersIn);

    xess_d3d12_execute_params_t execParams{};
    execParams.pColorTexture = m_d12Color.Get();
    execParams.pVelocityTexture = m_d12MV.Get();
    execParams.pDepthTexture = m_d12Depth.Get();
    execParams.pOutputTexture = m_d12Output.Get();
    execParams.jitterOffsetX = jitterX;
    execParams.jitterOffsetY = jitterY;
    execParams.exposureScale = 1.0f;
    execParams.resetHistory = resetHistory ? 1u : 0u;
    execParams.inputWidth = renderWidth;
    execParams.inputHeight = renderHeight;

    auto fnExec = reinterpret_cast<PfnXessD3D12Execute>(m_pfnExecute);
    const xess_result_t rc = fnExec(reinterpret_cast<xess_context_handle_t>(m_xessContext), m_cmdList.Get(), &execParams);

    D3D12_RESOURCE_BARRIER barriersOut[4]{};
    setBarrier(barriersOut[0], m_d12Color.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    setBarrier(barriersOut[1], m_d12Depth.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    setBarrier(barriersOut[2], m_d12MV.Get(),     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    setBarrier(barriersOut[3], m_d12Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          D3D12_RESOURCE_STATE_COMMON);
    m_cmdList->ResourceBarrier(4, barriersOut);

    if (FAILED(m_cmdList->Close()) || rc != XESS_RESULT_SUCCESS) {
        core::LogError("[XeSS] xessD3D12Execute failed (rc=%d)", static_cast<int>(rc));
        return false;
    }

    m_cmdQueue->Wait(m_d12Fence.Get(), signalFromD11);
    ID3D12CommandList* lists[] = { m_cmdList.Get() };
    m_cmdQueue->ExecuteCommandLists(1, lists);

    const uint64_t signalFromD12 = ++m_fenceValue;
    m_cmdQueue->Signal(m_d12Fence.Get(), signalFromD12);
    m_slotFenceValues[slot] = signalFromD12;

    m_d3d11Context4->Wait(m_d11Fence.Get(), signalFromD12);

    m_dispatchCount++;
    if (m_dispatchCount <= 2 || m_dispatchCount == 60) {
        core::LogInfo("[XeSS] Async Dispatch #%llu submitted (%ux%u -> %ux%u).",
                      static_cast<unsigned long long>(m_dispatchCount),
                      renderWidth, renderHeight, displayWidth, displayHeight);
    }
    return true;
}

} // namespace p5s::upscaler
