#include "upscaler/fsr4_dx12_backend.hpp"
#include "core/logger.hpp"

#include <ffx_api.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>

#include <dxgi1_4.h>
#include <algorithm>
#include <cfloat>
#include <cmath>

using Microsoft::WRL::ComPtr;

namespace p5s::upscaler {

namespace {

void FfxMessageCallback(uint32_t type, const wchar_t* message) {
    if (!message) return;
    char utf8[512] = {};
    WideCharToMultiByte(CP_UTF8, 0, message, -1, utf8, sizeof(utf8), nullptr, nullptr);
    if (type == FFX_API_MESSAGE_TYPE_ERROR) {
        core::LogError("[FSR4-FFX] %s", utf8);
    } else {
        core::LogWarn("[FSR4-FFX] %s", utf8);
    }
}

bool CreateSharedTexPair(
    ID3D12Device* d12Dev,
    ID3D11Device5* d11Dev5,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    ComPtr<ID3D12Resource>& outD12,
    ComPtr<ID3D11Texture2D>& outD11) {
    // Create on DX11 with SHARED_NTHANDLE | SHARED, then open on DX12 via OpenSharedHandle
    // (universally supported on AMD RDNA 4, NVIDIA, and Intel WDDM drivers)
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
        core::LogError("[FSR4] DX11 CreateTexture2D(shared) failed (%ux%u fmt=%d hr=0x%08X)",
                       width, height, static_cast<int>(format), static_cast<unsigned int>(hr));
        return false;
    }

    ComPtr<IDXGIResource1> dxgiRes1;
    hr = outD11.As(&dxgiRes1);
    if (FAILED(hr) || !dxgiRes1) {
        core::LogError("[FSR4] QueryInterface(IDXGIResource1) failed (hr=0x%08X)", static_cast<unsigned int>(hr));
        return false;
    }

    HANDLE sharedHandle = nullptr;
    hr = dxgiRes1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle);
    if (FAILED(hr) || !sharedHandle) {
        core::LogError("[FSR4] IDXGIResource1::CreateSharedHandle failed (hr=0x%08X)", static_cast<unsigned int>(hr));
        return false;
    }

    hr = d12Dev->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(outD12.ReleaseAndGetAddressOf()));
    CloseHandle(sharedHandle);
    if (FAILED(hr) || !outD12) {
        core::LogError("[FSR4] ID3D12Device::OpenSharedHandle failed (%ux%u fmt=%d hr=0x%08X)",
                       width, height, static_cast<int>(format), static_cast<unsigned int>(hr));
        return false;
    }

    return true;
}

} // namespace

Fsr4Dx12Backend::~Fsr4Dx12Backend() {
    Shutdown();
    if (m_loaderDll) {
        FreeLibrary(m_loaderDll);
        m_loaderDll = nullptr;
    }
}

bool Fsr4Dx12Backend::LoadRuntime(const std::filesystem::path& moduleDir) {
    if (m_loaderDll) {
        return true;
    }

    // Search Seivelun\ subfolder first (clean v1.1+ layout), then moduleDir, then parent dir (legacy root layout)
    std::filesystem::path loaderPath = moduleDir / L"Seivelun" / L"amd_fidelityfx_loader_dx12.dll";
    if (GetFileAttributesW(loaderPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        loaderPath = moduleDir / L"amd_fidelityfx_loader_dx12.dll";
    }
    if (GetFileAttributesW(loaderPath.c_str()) == INVALID_FILE_ATTRIBUTES && moduleDir.has_parent_path()) {
        loaderPath = moduleDir.parent_path() / L"amd_fidelityfx_loader_dx12.dll";
    }
    m_loaderDll = LoadLibraryExW(loaderPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m_loaderDll) {
        m_statusMessage = "Missing amd_fidelityfx_loader_dx12.dll in Seivelun\\ folder";
        core::LogWarn("[FSR4] Failed to load %s (err=%lu)", loaderPath.string().c_str(), GetLastError());
        return false;
    }

    m_pfnCreateContext  = reinterpret_cast<void*>(GetProcAddress(m_loaderDll, "ffxCreateContext"));
    m_pfnDestroyContext = reinterpret_cast<void*>(GetProcAddress(m_loaderDll, "ffxDestroyContext"));
    m_pfnDispatch       = reinterpret_cast<void*>(GetProcAddress(m_loaderDll, "ffxDispatch"));
    m_pfnQuery          = reinterpret_cast<void*>(GetProcAddress(m_loaderDll, "ffxQuery"));

    if (!m_pfnCreateContext || !m_pfnDestroyContext || !m_pfnDispatch || !m_pfnQuery) {
        m_statusMessage = "Invalid amd_fidelityfx_loader_dx12.dll exports";
        FreeLibrary(m_loaderDll);
        m_loaderDll = nullptr;
        return false;
    }

    core::LogInfo("[FSR4] Loaded amd_fidelityfx_loader_dx12.dll successfully.");
    return true;
}

bool Fsr4Dx12Backend::CreateDx12DeviceForAdapter(ID3D11Device* d3d11Device) {
    if (m_d3d12Device) {
        return true;
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> d11Adapter;
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) ||
        FAILED(dxgiDevice->GetAdapter(d11Adapter.GetAddressOf()))) {
        m_statusMessage = "Failed to query DXGI adapter from D3D11 device";
        return false;
    }

    DXGI_ADAPTER_DESC adapterDesc{};
    d11Adapter->GetDesc(&adapterDesc);

    ComPtr<IDXGIFactory4> factory4;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory4.GetAddressOf())))) {
        m_statusMessage = "CreateDXGIFactory1(IDXGIFactory4) failed";
        return false;
    }

    ComPtr<IDXGIAdapter1> targetAdapter;
    if (FAILED(factory4->EnumAdapterByLuid(adapterDesc.AdapterLuid, IID_PPV_ARGS(targetAdapter.GetAddressOf())))) {
        m_statusMessage = "EnumAdapterByLuid failed for DX12 interop";
        return false;
    }

    HRESULT hr = D3D12CreateDevice(targetAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(m_d3d12Device.GetAddressOf()));
    if (FAILED(hr) || !m_d3d12Device) {
        m_statusMessage = "D3D12CreateDevice failed";
        core::LogError("[FSR4] D3D12CreateDevice failed (hr=0x%08X)", static_cast<unsigned int>(hr));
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

    core::LogInfo("[FSR4] DX12 interop device & queue created on matching GPU LUID.");
    return true;
}

bool Fsr4Dx12Backend::CreateSharedFences() {
    if (m_d11Fence && m_d12Fence) {
        return true;
    }

    // Create shared fence on DX11 first (matching DX11-first shared texture ownership),
    // then open it on DX12 via OpenSharedHandle.
    HRESULT hr = m_d3d11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(m_d11Fence.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !m_d11Fence) {
        m_statusMessage = "ID3D11Device5::CreateFence(SHARED) failed";
        core::LogError("[FSR4] %s (hr=0x%08X)", m_statusMessage.c_str(), static_cast<unsigned int>(hr));
        return false;
    }

    HANDLE hFence = nullptr;
    hr = m_d11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &hFence);
    if (FAILED(hr) || !hFence) {
        m_statusMessage = "ID3D11Fence::CreateSharedHandle failed";
        core::LogError("[FSR4] %s (hr=0x%08X)", m_statusMessage.c_str(), static_cast<unsigned int>(hr));
        return false;
    }

    hr = m_d3d12Device->OpenSharedHandle(hFence, IID_PPV_ARGS(m_d12Fence.ReleaseAndGetAddressOf()));
    CloseHandle(hFence);
    if (FAILED(hr) || !m_d12Fence) {
        m_statusMessage = "ID3D12Device::OpenSharedHandle(fence) failed";
        core::LogError("[FSR4] %s (hr=0x%08X)", m_statusMessage.c_str(), static_cast<unsigned int>(hr));
        return false;
    }

    if (!m_cpuWaitEvent) {
        m_cpuWaitEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    m_fenceValue = 0;
    core::LogInfo("[FSR4] Created unified DX11->DX12 shared GPU fence.");
    return m_cpuWaitEvent != nullptr;
}

bool Fsr4Dx12Backend::CreateSharedTextures(uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH) {
    m_d11ColorUav.Reset(); m_d11Color.Reset(); m_d12Color.Reset();
    m_d11DepthUav.Reset(); m_d11Depth.Reset(); m_d12Depth.Reset();
    m_d11MVUav.Reset();    m_d11MV.Reset();    m_d12MV.Reset();
    m_d11Output.Reset();   m_d12Output.Reset();

    const bool ok =
        CreateSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), renderW, renderH,
                            DXGI_FORMAT_R8G8B8A8_UNORM, m_d12Color, m_d11Color) &&
        CreateSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), renderW, renderH,
                            DXGI_FORMAT_R32_FLOAT, m_d12Depth, m_d11Depth) &&
        CreateSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), renderW, renderH,
                            DXGI_FORMAT_R16G16_FLOAT, m_d12MV, m_d11MV) &&
        CreateSharedTexPair(m_d3d12Device.Get(), m_d3d11Device5.Get(), displayW, displayH,
                            DXGI_FORMAT_R8G8B8A8_UNORM, m_d12Output, m_d11Output);

    if (!ok) {
        m_statusMessage = "Failed to allocate DX11<->DX12 shared textures";
        return false;
    }

    if (FAILED(m_d3d11Device5->CreateUnorderedAccessView(m_d11Color.Get(), nullptr, m_d11ColorUav.GetAddressOf())) ||
        FAILED(m_d3d11Device5->CreateUnorderedAccessView(m_d11Depth.Get(), nullptr, m_d11DepthUav.GetAddressOf())) ||
        FAILED(m_d3d11Device5->CreateUnorderedAccessView(m_d11MV.Get(), nullptr, m_d11MVUav.GetAddressOf()))) {
        m_statusMessage = "Failed to create DX11 UAVs on shared interop textures";
        return false;
    }

    m_allocRenderW = renderW;
    m_allocRenderH = renderH;
    m_allocDisplayW = displayW;
    m_allocDisplayH = displayH;
    return true;
}

bool Fsr4Dx12Backend::CreateFfxContext(uint32_t maxRenderW, uint32_t maxRenderH, uint32_t displayW, uint32_t displayH) {
    auto fnCreate = reinterpret_cast<PfnFfxCreateContext>(m_pfnCreateContext);
    auto fnDestroy = reinterpret_cast<PfnFfxDestroyContext>(m_pfnDestroyContext);
    auto fnQuery = reinterpret_cast<PfnFfxQuery>(m_pfnQuery);

    if (m_ffxContext) {
        WaitDx12Idle();
        fnDestroy(&m_ffxContext, nullptr);
        m_ffxContext = nullptr;
    }

    ffxCreateBackendDX12Desc backendDesc{};
    backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backendDesc.device = m_d3d12Device.Get();

    ffxCreateContextDescUpscaleVersion verDesc{};
    verDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    verDesc.version = FFX_UPSCALER_VERSION;
    backendDesc.header.pNext = &verDesc.header;

    ffxCreateContextDescUpscale upscaleDesc{};
    upscaleDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    upscaleDesc.header.pNext = &backendDesc.header;
    upscaleDesc.flags =
        FFX_UPSCALE_ENABLE_DEPTH_INVERTED |
        FFX_UPSCALE_ENABLE_DEPTH_INFINITE |
        FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
        FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE |
        FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    upscaleDesc.maxRenderSize = { maxRenderW, maxRenderH };
    upscaleDesc.maxUpscaleSize = { displayW, displayH };
    upscaleDesc.fpMessage = &FfxMessageCallback;

    const ffxReturnCode_t rc = fnCreate(&m_ffxContext, &upscaleDesc.header, nullptr);
    if (rc != FFX_API_RETURN_OK || !m_ffxContext) {
        m_statusMessage = "ffxCreateContext failed (code=" + std::to_string(rc) + ")";
        core::LogError("[FSR4] ffxCreateContext failed: rc=%u (%ux%u -> %ux%u)",
                       rc, maxRenderW, maxRenderH, displayW, displayH);
        return false;
    }

    ffxQueryGetProviderVersion provVer{};
    provVer.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (fnQuery(&m_ffxContext, &provVer.header) == FFX_API_RETURN_OK && provVer.versionName && provVer.versionName[0] != '\0') {
        const std::string rawVer = provVer.versionName;
        if (rawVer.find("FSR") == std::string::npos && rawVer.find("AMD") == std::string::npos) {
            m_providerVersion = "AMD FSR " + rawVer;
        } else {
            m_providerVersion = rawVer;
        }
    } else {
        m_providerVersion = "AMD FSR 4";
    }

    m_statusMessage = "Active";
    core::LogInfo("[FSR4] Context created! Active provider: %s (%ux%u -> %ux%u)",
                  m_providerVersion.c_str(), maxRenderW, maxRenderH, displayW, displayH);
    return true;
}

bool Fsr4Dx12Backend::Initialize(
    ID3D11Device* d3d11Device,
    ID3D11DeviceContext* d3d11Context,
    uint32_t renderWidth,
    uint32_t renderHeight,
    uint32_t displayWidth,
    uint32_t displayHeight) {
    if (!m_loaderDll) {
        return false;
    }
    if (!d3d11Device || !d3d11Context || renderWidth == 0 || displayWidth == 0) {
        return false;
    }

    if (d3d11Context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        m_statusMessage = "FSR 4 requires ImmediateContext (refused DeferredContext)";
        core::LogError("[FSR4] %s", m_statusMessage.c_str());
        return false;
    }

    if (m_ready &&
        renderWidth == m_allocRenderW && renderHeight == m_allocRenderH &&
        displayWidth == m_allocDisplayW && displayHeight == m_allocDisplayH) {
        return true;
    }

    WaitDx12Idle();

    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(m_d3d11Device5.ReleaseAndGetAddressOf()))) ||
        FAILED(d3d11Context->QueryInterface(IID_PPV_ARGS(m_d3d11Context4.ReleaseAndGetAddressOf())))) {
        m_statusMessage = "D3D11.4 Fence/SharedResource1 interface unavailable on this OS";
        core::LogError("[FSR4] %s", m_statusMessage.c_str());
        return false;
    }

    if (!CreateDx12DeviceForAdapter(d3d11Device)) return false;
    if (!CreateSharedFences()) return false;
    if (!CreateSharedTextures(renderWidth, renderHeight, displayWidth, displayHeight)) return false;
    core::LogInfo("[FSR4] Allocated DX11->DX12 shared textures (%ux%u -> %ux%u). Creating FidelityFX context...",
                  renderWidth, renderHeight, displayWidth, displayHeight);
    if (!CreateFfxContext(std::max(renderWidth, displayWidth), std::max(renderHeight, displayHeight), displayWidth, displayHeight)) return false;

    m_ready = true;
    return true;
}

void Fsr4Dx12Backend::WaitDx12Idle() {
    if (m_cmdQueue && m_d12Fence && m_cpuWaitEvent) {
        const uint64_t val = ++m_fenceValue;
        if (SUCCEEDED(m_cmdQueue->Signal(m_d12Fence.Get(), val))) {
            if (m_d12Fence->GetCompletedValue() < val) {
                m_d12Fence->SetEventOnCompletion(val, m_cpuWaitEvent);
                WaitForSingleObject(m_cpuWaitEvent, 1000);
            }
        }
    }
    for (uint32_t i = 0; i < kNumAllocSlots; ++i) {
        m_slotFenceValues[i] = 0;
    }
}

void Fsr4Dx12Backend::Shutdown() {
    m_ready = false;
    WaitDx12Idle();

    if (m_ffxContext && m_pfnDestroyContext) {
        auto fnDestroy = reinterpret_cast<PfnFfxDestroyContext>(m_pfnDestroyContext);
        fnDestroy(&m_ffxContext, nullptr);
        m_ffxContext = nullptr;
    }

    m_d11ColorUav.Reset(); m_d11Color.Reset(); m_d12Color.Reset();
    m_d11DepthUav.Reset(); m_d11Depth.Reset(); m_d12Depth.Reset();
    m_d11MVUav.Reset();    m_d11MV.Reset();    m_d12MV.Reset();
    m_d11Output.Reset();   m_d12Output.Reset();

    m_d11Fence.Reset();
    m_d12Fence.Reset();

    m_cmdList.Reset();
    for (uint32_t i = 0; i < kNumAllocSlots; ++i) {
        m_cmdAllocs[i].Reset();
        m_slotFenceValues[i] = 0;
    }
    m_slotIndex = 0;
    m_cmdQueue.Reset();
    m_d3d12Device.Reset();
    m_d3d11Context4.Reset();
    m_d3d11Device5.Reset();

    if (m_cpuWaitEvent) {
        CloseHandle(m_cpuWaitEvent);
        m_cpuWaitEvent = nullptr;
    }

    m_allocRenderW = m_allocRenderH = m_allocDisplayW = m_allocDisplayH = 0;
}

Fsr4InteropSurfaces Fsr4Dx12Backend::GetInteropSurfaces() const {
    return {
        m_d11Color.Get(), m_d11ColorUav.Get(),
        m_d11Depth.Get(), m_d11DepthUav.Get(),
        m_d11MV.Get(),    m_d11MVUav.Get(),
        m_d11Output.Get()
    };
}

bool Fsr4Dx12Backend::Dispatch(
    uint32_t renderWidth,
    uint32_t renderHeight,
    uint32_t displayWidth,
    uint32_t displayHeight,
    float jitterX,
    float jitterY,
    float frameTimeDeltaMs,
    float sharpness,
    bool resetHistory) {
    if (!m_ready || !m_ffxContext || !m_d3d11Context4) {
        return false;
    }

    // 0. Select next ring-buffered DX12 CommandAllocator slot & wait ONLY if its work from 3 frames ago is still in flight
    const uint32_t slot = m_slotIndex;
    m_slotIndex = (m_slotIndex + 1u) % kNumAllocSlots;
    const uint64_t prevSlotFence = m_slotFenceValues[slot];
    if (prevSlotFence != 0 && m_d12Fence->GetCompletedValue() < prevSlotFence) {
        m_d12Fence->SetEventOnCompletion(prevSlotFence, m_cpuWaitEvent);
        const DWORD waitRes = WaitForSingleObject(m_cpuWaitEvent, 250);
        if (waitRes != WAIT_OBJECT_0) {
            const HRESULT rem = m_d3d12Device->GetDeviceRemovedReason();
            core::LogError(
                "[FSR4] DX12 ring-slot fence wait timeout! slot=%u d11Val=%llu d12Val=%llu want=%llu DeviceRemoved=0x%08X",
                slot,
                static_cast<unsigned long long>(m_d11Fence->GetCompletedValue()),
                static_cast<unsigned long long>(m_d12Fence->GetCompletedValue()),
                static_cast<unsigned long long>(prevSlotFence),
                static_cast<unsigned int>(rem)
            );
            m_statusMessage = "DX12 sync timeout (see Seivelun.log)";
            return false;
        }
    }

    LARGE_INTEGER t0{}, t1{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    // 1. Signal unified shared fence from DX11 once Prep CS finishes writing Color/Depth/MV
    const uint64_t signalFromD11 = ++m_fenceValue;
    HRESULT hrSig = m_d3d11Context4->Signal(m_d11Fence.Get(), signalFromD11);
    m_d3d11Context4->Flush();
    if (FAILED(hrSig)) {
        core::LogError("[FSR4] DX11 Context4::Signal failed (hr=0x%08X)", static_cast<unsigned int>(hrSig));
        return false;
    }

    auto* alloc = m_cmdAllocs[slot].Get();
    if (FAILED(alloc->Reset()) || FAILED(m_cmdList->Reset(alloc, nullptr))) {
        core::LogError("[FSR4] DX12 CommandAllocator[%u]/CommandList Reset failed.", slot);
        return false;
    }

    // Transition shared resources from COMMON -> ComputeRead / UAV
    D3D12_RESOURCE_BARRIER barriersIn[4]{};
    auto setBarrier = [](D3D12_RESOURCE_BARRIER& b, ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
    };
    setBarrier(barriersIn[0], m_d12Color.Get(),  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    setBarrier(barriersIn[1], m_d12Depth.Get(),  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    setBarrier(barriersIn[2], m_d12MV.Get(),     D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    setBarrier(barriersIn[3], m_d12Output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_cmdList->ResourceBarrier(4, barriersIn);

    ffxDispatchDescUpscale dispatchDesc{};
    dispatchDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dispatchDesc.commandList = m_cmdList.Get();
    dispatchDesc.color = ffxApiGetResourceDX12(m_d12Color.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dispatchDesc.depth = ffxApiGetResourceDX12(m_d12Depth.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dispatchDesc.motionVectors = ffxApiGetResourceDX12(m_d12MV.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
    dispatchDesc.output = ffxApiGetResourceDX12(m_d12Output.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatchDesc.jitterOffset = { jitterX, jitterY };
    dispatchDesc.motionVectorScale = { static_cast<float>(renderWidth), static_cast<float>(renderHeight) };
    dispatchDesc.renderSize = { renderWidth, renderHeight };
    dispatchDesc.upscaleSize = { displayWidth, displayHeight };
    dispatchDesc.enableSharpening = (sharpness > 0.01f);
    dispatchDesc.sharpness = std::clamp(sharpness, 0.0f, 1.0f);
    dispatchDesc.frameTimeDelta = std::clamp(frameTimeDeltaMs, 1.0f, 100.0f);
    dispatchDesc.preExposure = 1.0f;
    dispatchDesc.reset = resetHistory;
    // P5S Katana Engine uses Reverse-Z with infinite far plane (z_ndc = 33.57cm / z_view)
    // FSR inverted+infinite convention: cameraNear = FLT_MAX, cameraFar = nearPlaneMeters
    dispatchDesc.cameraNear = FLT_MAX;
    dispatchDesc.cameraFar = 0.3357f;
    dispatchDesc.cameraFovAngleVertical = 0.733f;
    dispatchDesc.viewSpaceToMetersFactor = 0.01f;
    dispatchDesc.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

    auto fnDispatch = reinterpret_cast<PfnFfxDispatch>(m_pfnDispatch);
    const ffxReturnCode_t rc = fnDispatch(&m_ffxContext, &dispatchDesc.header);

    // Transition back to COMMON so DX11 can read OutputOut safely
    D3D12_RESOURCE_BARRIER barriersOut[4]{};
    setBarrier(barriersOut[0], m_d12Color.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    setBarrier(barriersOut[1], m_d12Depth.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    setBarrier(barriersOut[2], m_d12MV.Get(),     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    setBarrier(barriersOut[3], m_d12Output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          D3D12_RESOURCE_STATE_COMMON);
    m_cmdList->ResourceBarrier(4, barriersOut);

    if (FAILED(m_cmdList->Close()) || rc != FFX_API_RETURN_OK) {
        core::LogError("[FSR4] ffxDispatch failed (rc=%u)", rc);
        return false;
    }

    // 2. Async GPU-to-GPU handoff: DX12 waits for DX11 signal, executes FSR 4, signals completion,
    // and DX11 queues a GPU-side Wait (ZERO per-frame CPU stall!).
    m_cmdQueue->Wait(m_d12Fence.Get(), signalFromD11);
    ID3D12CommandList* lists[] = { m_cmdList.Get() };
    m_cmdQueue->ExecuteCommandLists(1, lists);

    const uint64_t signalFromD12 = ++m_fenceValue;
    m_cmdQueue->Signal(m_d12Fence.Get(), signalFromD12);
    m_slotFenceValues[slot] = signalFromD12;

    // DX11 GPU queue waits directly on the shared hardware fence before CopyResource reads m_d11Output
    // and before next frame's Prep CS overwrites m_d11Color/Depth/MV.
    m_d3d11Context4->Wait(m_d11Fence.Get(), signalFromD12);

    QueryPerformanceCounter(&t1);
    m_dispatchCount++;
    if (m_dispatchCount <= 3 || m_dispatchCount == 60) {
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        core::LogInfo("[FSR4] Async Dispatch #%llu submitted in %.2f ms (slot=%u, %ux%u -> %ux%u)",
                      static_cast<unsigned long long>(m_dispatchCount), ms, slot,
                      renderWidth, renderHeight, displayWidth, displayHeight);
    }

    return true;
}

} // namespace p5s::upscaler
