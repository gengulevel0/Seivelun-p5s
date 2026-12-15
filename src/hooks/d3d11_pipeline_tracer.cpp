#include "hooks/d3d11_pipeline_tracer.hpp"
#include "hooks/hook_manager.hpp"
#include "upscaler/p5s_upscale_pipeline.hpp"
#include "core/logger.hpp"

#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace p5s::hooks {

namespace {

std::atomic<bool> g_capturing{false};
std::mutex g_traceMutex;

using FnDrawIndexed          = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, INT);
using FnDraw                 = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT);
using FnDrawIndexedInstanced = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using FnDrawInstanced        = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using FnOMSetRenderTargets   = void(WINAPI*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
using FnDispatch             = void(WINAPI*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using FnRSSetViewports       = void(WINAPI*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using FnRSSetScissorRects    = void(WINAPI*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
using FnCopyResource         = void(WINAPI*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using FnClearDSV             = void(WINAPI*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using FnResolveSubresource   = void(WINAPI*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
using FnExecuteCommandList   = void(WINAPI*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using FnClearState           = void(WINAPI*)(ID3D11DeviceContext*);
using FnFinishCommandList    = HRESULT(WINAPI*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);

// Immediate context originals & targets
FnDrawIndexed          g_origImmDrawIndexed = nullptr;
FnDraw                 g_origImmDraw = nullptr;
FnDrawIndexedInstanced g_origImmDrawIndexedInst = nullptr;
FnDrawInstanced        g_origImmDrawInst = nullptr;
FnOMSetRenderTargets   g_origImmOMSetRtvs = nullptr;
FnDispatch             g_origImmDispatch = nullptr;
FnRSSetViewports       g_origImmRSSetViewports = nullptr;
FnRSSetScissorRects    g_origImmRSSetScissor = nullptr;
FnCopyResource         g_origImmCopyResource = nullptr;
FnClearDSV             g_origImmClearDSV = nullptr;
FnResolveSubresource   g_origImmResolve = nullptr;
FnExecuteCommandList   g_origImmExecCmdList = nullptr;
FnClearState           g_origImmClearState = nullptr;

// Deferred context originals & targets
FnDrawIndexed          g_origDefDrawIndexed = nullptr;
FnDraw                 g_origDefDraw = nullptr;
FnDrawIndexedInstanced g_origDefDrawIndexedInst = nullptr;
FnDrawInstanced        g_origDefDrawInst = nullptr;
FnOMSetRenderTargets   g_origDefOMSetRtvs = nullptr;
FnDispatch             g_origDefDispatch = nullptr;
FnRSSetViewports       g_origDefRSSetViewports = nullptr;
FnRSSetScissorRects    g_origDefRSSetScissor = nullptr;
FnCopyResource         g_origDefCopyResource = nullptr;
FnClearDSV             g_origDefClearDSV = nullptr;
FnResolveSubresource   g_origDefResolve = nullptr;
FnClearState           g_origDefClearState = nullptr;
FnFinishCommandList    g_origDefFinishCmdList = nullptr;

std::vector<void*> g_allHookedTargets;

struct TexInfo {
    void* ptr = nullptr;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT sampleCount = 1;
    UINT bindFlags = 0;
    bool isBackBuffer = false;
};

struct PassRecord {
    uint32_t index = 0;
    bool isDeferred = false;
    DWORD threadId = 0;
    std::string eventKind;
    std::vector<TexInfo> rtvs;
    TexInfo dsv{};
    bool hasDsv = false;
    float clearDepth = -1.0f;

    float vpWidth = 0.0f;
    float vpHeight = 0.0f;
    void* psPtr = nullptr;
    void* vsPtr = nullptr;
    std::vector<TexInfo> srvs;

    TexInfo srcTex{};
    TexInfo dstTex{};
    UINT dispatchX = 0, dispatchY = 0, dispatchZ = 0;
    void* cmdListPtr = nullptr;

    uint32_t drawCount = 0;
    uint32_t firstDrawVertOrIdx = 0;
    uint64_t totalVertOrIdx = 0;
};

struct QueuedCbReadback {
    uint32_t passIndex = 0;
    UINT slot = 0;
    UINT byteWidth = 0;
    ID3D11Buffer* buffer = nullptr; // AddRef'd
};

struct MatrixCandidate {
    uint32_t passIndex = 0;
    UINT cbSlot = 0;
    UINT cbByteWidth = 0;
    UINT byteOffset = 0;
    std::string kind;
    float m[16]{};
};

struct RawCbDump {
    uint32_t passIndex = 0;
    UINT cbSlot = 0;
    UINT cbByteWidth = 0;
    std::vector<float> floats;
};

std::vector<PassRecord> g_passes;
std::vector<QueuedCbReadback> g_queuedCbs;
std::vector<MatrixCandidate> g_matrixCandidates;
std::vector<RawCbDump> g_rawCbDumps;
std::unordered_map<void*, float> g_depthClearValues;
bool g_queuedMain3DCbs = false;
uint32_t g_totalDraws = 0;

const char* FormatName(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return "R32G32B32A32_FLOAT";
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
        case DXGI_FORMAT_R16G16B16A16_UNORM: return "R16G16B16A16_UNORM";
        case DXGI_FORMAT_R11G11B10_FLOAT:    return "R11G11B10_FLOAT";
        case DXGI_FORMAT_R10G10B10A2_UNORM:  return "R10G10B10A2_UNORM";
        case DXGI_FORMAT_R8G8B8A8_UNORM:     return "R8G8B8A8_UNORM";
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:return "R8G8B8A8_UNORM_SRGB";
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:  return "R8G8B8A8_TYPELESS";
        case DXGI_FORMAT_B8G8R8A8_UNORM:     return "B8G8R8A8_UNORM";
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:return "B8G8R8A8_UNORM_SRGB";
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:  return "B8G8R8A8_TYPELESS";
        case DXGI_FORMAT_R16G16_FLOAT:       return "R16G16_FLOAT";
        case DXGI_FORMAT_R32G32_FLOAT:       return "R32G32_FLOAT";
        case DXGI_FORMAT_R32_TYPELESS:       return "R32_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT:          return "D32_FLOAT";
        case DXGI_FORMAT_R32_FLOAT:          return "R32_FLOAT";
        case DXGI_FORMAT_R24G8_TYPELESS:     return "R24G8_TYPELESS";
        case DXGI_FORMAT_D24_UNORM_S8_UINT:  return "D24_UNORM_S8_UINT";
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return "R24_UNORM_X8_TYPELESS";
        case DXGI_FORMAT_R32G8X24_TYPELESS:  return "R32G8X24_TYPELESS";
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return "D32_FLOAT_S8X24_UINT";
        case DXGI_FORMAT_R16_TYPELESS:       return "R16_TYPELESS";
        case DXGI_FORMAT_D16_UNORM:          return "D16_UNORM";
        case DXGI_FORMAT_R16_FLOAT:          return "R16_FLOAT";
        case DXGI_FORMAT_R8_UNORM:           return "R8_UNORM";
        default: {
            static thread_local char buf[32];
            std::snprintf(buf, sizeof(buf), "FMT_%d", static_cast<int>(fmt));
            return buf;
        }
    }
}

TexInfo DescribeResource(ID3D11Resource* res, ID3D11Texture2D* backBufferPtr) {
    TexInfo info{};
    if (!res) return info;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        ComPtr<ID3D11Texture2D> tex2d;
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex2d.GetAddressOf()))) && tex2d) {
            D3D11_TEXTURE2D_DESC desc = {};
            tex2d->GetDesc(&desc);
            info.ptr = tex2d.Get();
            info.width = desc.Width;
            info.height = desc.Height;
            info.format = desc.Format;
            info.sampleCount = desc.SampleDesc.Count;
            info.bindFlags = desc.BindFlags;
            info.isBackBuffer = (tex2d.Get() == backBufferPtr);
        }
    } else {
        info.ptr = res;
    }
    return info;
}

TexInfo DescribeView(ID3D11View* view, ID3D11Texture2D* backBufferPtr) {
    if (!view) return {};
    ComPtr<ID3D11Resource> res;
    view->GetResource(res.GetAddressOf());
    return DescribeResource(res.Get(), backBufferPtr);
}

std::string FormatTex(const TexInfo& t) {
    if (!t.ptr) return "null";
    char buf[160];
    std::snprintf(
        buf, sizeof(buf),
        "0x%p(%ux%u %s MSAA=%u%s)",
        t.ptr, t.width, t.height, FormatName(t.format), t.sampleCount,
        t.isBackBuffer ? " BACKBUFFER" : ""
    );
    return buf;
}

bool LooksLikeProjectionMatrix(const float m[16]) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i]) || std::fabs(m[i]) > 1e5f) return false;
    }
    const bool diagOk = std::fabs(m[0]) > 0.25f && std::fabs(m[0]) < 6.0f &&
                        std::fabs(m[5]) > 0.4f  && std::fabs(m[5]) < 8.0f &&
                        std::fabs(m[15]) < 1e-4f;
    if (!diagOk) return false;

    const bool rowMajorProj = (std::fabs(std::fabs(m[11]) - 1.0f) < 1e-3f) &&
                              std::fabs(m[1]) < 1e-3f && std::fabs(m[2]) < 1e-3f && std::fabs(m[3]) < 1e-3f &&
                              std::fabs(m[4]) < 1e-3f && std::fabs(m[6]) < 1e-3f && std::fabs(m[7]) < 1e-3f;
    const bool colMajorProj = (std::fabs(std::fabs(m[14]) - 1.0f) < 1e-3f) &&
                              std::fabs(m[1]) < 1e-3f && std::fabs(m[2]) < 1e-3f && std::fabs(m[3]) < 1e-3f &&
                              std::fabs(m[4]) < 1e-3f && std::fabs(m[6]) < 1e-3f && std::fabs(m[7]) < 1e-3f;
    return rowMajorProj || colMajorProj;
}

bool TryHookUnique(void* target, void* detour, void** orig, const char* name) {
    if (!target) return false;
    if (std::find(g_allHookedTargets.begin(), g_allHookedTargets.end(), target) != g_allHookedTargets.end()) {
        return false; // already hooked (shared vtable entry)
    }
    if (HookManager::CreateAndEnable(target, detour, orig, name)) {
        g_allHookedTargets.push_back(target);
        return true;
    }
    return false;
}

} // namespace

D3D11PipelineTracer& D3D11PipelineTracer::Get() {
    static D3D11PipelineTracer instance;
    return instance;
}

bool D3D11PipelineTracer::Initialize(ID3D11Device* device, ID3D11DeviceContext* context, const std::filesystem::path& outputDir) {
    if (m_status.hooksInstalled) {
        m_device = device;
        m_immediateCtx = context;
        return true;
    }
    if (!device || !context) {
        return false;
    }

    m_device = device;
    m_immediateCtx = context;
    m_outputPath = outputDir / "Seivelun_FrameTrace.log";
    m_status.lastOutputPath = m_outputPath.string();

    // 1. Hook ImmediateContext vtable
    auto** immVtbl = *reinterpret_cast<void***>(context);
    bool ok = true;
    ok &= TryHookUnique(immVtbl[12], reinterpret_cast<void*>(&DetourImmDrawIndexed), reinterpret_cast<void**>(&g_origImmDrawIndexed), "ImmCtx::DrawIndexed");
    ok &= TryHookUnique(immVtbl[13], reinterpret_cast<void*>(&DetourImmDraw), reinterpret_cast<void**>(&g_origImmDraw), "ImmCtx::Draw");
    ok &= TryHookUnique(immVtbl[20], reinterpret_cast<void*>(&DetourImmDrawIndexedInstanced), reinterpret_cast<void**>(&g_origImmDrawIndexedInst), "ImmCtx::DrawIndexedInstanced");
    ok &= TryHookUnique(immVtbl[21], reinterpret_cast<void*>(&DetourImmDrawInstanced), reinterpret_cast<void**>(&g_origImmDrawInst), "ImmCtx::DrawInstanced");
    ok &= TryHookUnique(immVtbl[33], reinterpret_cast<void*>(&DetourImmOMSetRenderTargets), reinterpret_cast<void**>(&g_origImmOMSetRtvs), "ImmCtx::OMSetRenderTargets");
    ok &= TryHookUnique(immVtbl[41], reinterpret_cast<void*>(&DetourImmDispatch), reinterpret_cast<void**>(&g_origImmDispatch), "ImmCtx::Dispatch");
    ok &= TryHookUnique(immVtbl[44], reinterpret_cast<void*>(&DetourImmRSSetViewports), reinterpret_cast<void**>(&g_origImmRSSetViewports), "ImmCtx::RSSetViewports");
    TryHookUnique(immVtbl[45], reinterpret_cast<void*>(&DetourImmRSSetScissorRects), reinterpret_cast<void**>(&g_origImmRSSetScissor), "ImmCtx::RSSetScissorRects");
    ok &= TryHookUnique(immVtbl[47], reinterpret_cast<void*>(&DetourImmCopyResource), reinterpret_cast<void**>(&g_origImmCopyResource), "ImmCtx::CopyResource");
    ok &= TryHookUnique(immVtbl[53], reinterpret_cast<void*>(&DetourImmClearDSV), reinterpret_cast<void**>(&g_origImmClearDSV), "ImmCtx::ClearDSV");
    ok &= TryHookUnique(immVtbl[57], reinterpret_cast<void*>(&DetourImmResolveSubresource), reinterpret_cast<void**>(&g_origImmResolve), "ImmCtx::ResolveSubresource");
    ok &= TryHookUnique(immVtbl[58], reinterpret_cast<void*>(&DetourImmExecuteCommandList), reinterpret_cast<void**>(&g_origImmExecCmdList), "ImmCtx::ExecuteCommandList");
    TryHookUnique(immVtbl[110], reinterpret_cast<void*>(&DetourImmClearState), reinterpret_cast<void**>(&g_origImmClearState), "ImmCtx::ClearState");

    // 2. Create a temporary DeferredContext to discover & hook its separate vtable!
    ComPtr<ID3D11DeviceContext> dummyDeferred;
    if (SUCCEEDED(device->CreateDeferredContext(0, dummyDeferred.GetAddressOf())) && dummyDeferred) {
        auto** defVtbl = *reinterpret_cast<void***>(dummyDeferred.Get());
        int defHooked = 0;
        if (TryHookUnique(defVtbl[12], reinterpret_cast<void*>(&DetourDefDrawIndexed), reinterpret_cast<void**>(&g_origDefDrawIndexed), "DefCtx::DrawIndexed")) defHooked++;
        if (TryHookUnique(defVtbl[13], reinterpret_cast<void*>(&DetourDefDraw), reinterpret_cast<void**>(&g_origDefDraw), "DefCtx::Draw")) defHooked++;
        if (TryHookUnique(defVtbl[20], reinterpret_cast<void*>(&DetourDefDrawIndexedInstanced), reinterpret_cast<void**>(&g_origDefDrawIndexedInst), "DefCtx::DrawIndexedInstanced")) defHooked++;
        if (TryHookUnique(defVtbl[21], reinterpret_cast<void*>(&DetourDefDrawInstanced), reinterpret_cast<void**>(&g_origDefDrawInst), "DefCtx::DrawInstanced")) defHooked++;
        if (TryHookUnique(defVtbl[33], reinterpret_cast<void*>(&DetourDefOMSetRenderTargets), reinterpret_cast<void**>(&g_origDefOMSetRtvs), "DefCtx::OMSetRenderTargets")) defHooked++;
        if (TryHookUnique(defVtbl[41], reinterpret_cast<void*>(&DetourDefDispatch), reinterpret_cast<void**>(&g_origDefDispatch), "DefCtx::Dispatch")) defHooked++;
        if (TryHookUnique(defVtbl[44], reinterpret_cast<void*>(&DetourDefRSSetViewports), reinterpret_cast<void**>(&g_origDefRSSetViewports), "DefCtx::RSSetViewports")) defHooked++;
        if (TryHookUnique(defVtbl[45], reinterpret_cast<void*>(&DetourDefRSSetScissorRects), reinterpret_cast<void**>(&g_origDefRSSetScissor), "DefCtx::RSSetScissorRects")) defHooked++;
        if (TryHookUnique(defVtbl[47], reinterpret_cast<void*>(&DetourDefCopyResource), reinterpret_cast<void**>(&g_origDefCopyResource), "DefCtx::CopyResource")) defHooked++;
        if (TryHookUnique(defVtbl[53], reinterpret_cast<void*>(&DetourDefClearDSV), reinterpret_cast<void**>(&g_origDefClearDSV), "DefCtx::ClearDSV")) defHooked++;
        if (TryHookUnique(defVtbl[57], reinterpret_cast<void*>(&DetourDefResolveSubresource), reinterpret_cast<void**>(&g_origDefResolve), "DefCtx::ResolveSubresource")) defHooked++;
        if (TryHookUnique(defVtbl[110], reinterpret_cast<void*>(&DetourDefClearState), reinterpret_cast<void**>(&g_origDefClearState), "DefCtx::ClearState")) defHooked++;
        if (TryHookUnique(defVtbl[114], reinterpret_cast<void*>(&DetourDefFinishCommandList), reinterpret_cast<void**>(&g_origDefFinishCmdList), "DefCtx::FinishCommandList")) defHooked++;
        m_status.deferredHooksInstalled = (defHooked > 0);
        core::LogInfo("[PipelineTracer] DeferredContext distinct vtable hooks installed: %d", defHooked);
    }

    m_status.hooksInstalled = ok;
    return ok;
}

void D3D11PipelineTracer::Shutdown() {
    g_capturing.store(false, std::memory_order_release);
    for (void* target : g_allHookedTargets) {
        HookManager::DisableAndRemove(target, "D3D11TracerHook");
    }
    g_allHookedTargets.clear();
    m_status.hooksInstalled = false;
    m_status.deferredHooksInstalled = false;
}

void D3D11PipelineTracer::RequestCapture() {
    if (!m_status.hooksInstalled) {
        m_status.summary = "Hooks not installed!";
        return;
    }
    m_status.capturePending = true;
    m_status.summary = "Capture queued for next frame...";
    core::LogInfo("[PipelineTracer] Frame capture queued.");
}

void D3D11PipelineTracer::OnBeforeOverlayRender() {
    if (g_capturing.load(std::memory_order_acquire)) {
        g_capturing.store(false, std::memory_order_release);
        m_status.capturing = false;
        ReadbackQueuedConstantBuffers();
        FlushReportToDisk();
    }
}

void D3D11PipelineTracer::OnAfterPresent(IDXGISwapChain* swapChain) {
    if (m_status.capturePending && swapChain) {
        m_status.capturePending = false;

        ComPtr<ID3D11Texture2D> bb;
        if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(bb.GetAddressOf())))) {
            m_backBufferPtr = bb.Get();
        } else {
            m_backBufferPtr = nullptr;
        }

        {
            std::lock_guard<std::mutex> lock(g_traceMutex);
            for (auto& q : g_queuedCbs) {
                if (q.buffer) q.buffer->Release();
            }
            g_queuedCbs.clear();
            g_passes.clear();
            g_matrixCandidates.clear();
            g_rawCbDumps.clear();
            g_depthClearValues.clear();
            g_queuedMain3DCbs = false;
            g_totalDraws = 0;
        }

        m_status.capturing = true;
        g_capturing.store(true, std::memory_order_release);
        core::LogInfo("[PipelineTracer] Started 1-frame capture (BackBuffer=0x%p, DeferredHooks=%s)...",
                      m_backBufferPtr, m_status.deferredHooksInstalled ? "Yes" : "No");
    }
}

void D3D11PipelineTracer::QueueConstantBuffersForReadback(ID3D11DeviceContext* ctx, uint32_t passIndex) {
    ID3D11Buffer* cbs[8] = {};
    ctx->VSGetConstantBuffers(0, 8, cbs);
    for (UINT slot = 0; slot < 8; ++slot) {
        if (!cbs[slot]) continue;
        D3D11_BUFFER_DESC desc = {};
        cbs[slot]->GetDesc(&desc);
        if (desc.ByteWidth >= 64 && desc.ByteWidth <= 16384) {
            // Keep AddRef ownership until ReadbackQueuedConstantBuffers on ImmediateContext
            g_queuedCbs.push_back({ passIndex, slot, desc.ByteWidth, cbs[slot] });
        } else {
            cbs[slot]->Release();
        }
    }
}

void D3D11PipelineTracer::ReadbackQueuedConstantBuffers() {
    std::lock_guard<std::mutex> lock(g_traceMutex);
    if (!m_device || !m_immediateCtx) {
        for (auto& q : g_queuedCbs) {
            if (q.buffer) q.buffer->Release();
        }
        g_queuedCbs.clear();
        return;
    }

    for (auto& q : g_queuedCbs) {
        if (!q.buffer) continue;
        D3D11_BUFFER_DESC desc = {};
        q.buffer->GetDesc(&desc);

        D3D11_BUFFER_DESC stageDesc = desc;
        stageDesc.Usage = D3D11_USAGE_STAGING;
        stageDesc.BindFlags = 0;
        stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stageDesc.MiscFlags = 0;

        ComPtr<ID3D11Buffer> staging;
        if (SUCCEEDED(m_device->CreateBuffer(&stageDesc, nullptr, staging.GetAddressOf())) && staging) {
            g_origImmCopyResource(m_immediateCtx, staging.Get(), q.buffer);
            D3D11_MAPPED_SUBRESOURCE mapped = {};
            if (SUCCEEDED(m_immediateCtx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                const auto* f = reinterpret_cast<const float*>(mapped.pData);
                const UINT floatCount = desc.ByteWidth / sizeof(float);

                RawCbDump dump{};
                dump.passIndex = q.passIndex;
                dump.cbSlot = q.slot;
                dump.cbByteWidth = desc.ByteWidth;
                const UINT dumpCount = std::min<UINT>(floatCount, 128);
                dump.floats.assign(f, f + dumpCount);
                g_rawCbDumps.push_back(std::move(dump));

                for (UINT off = 0; off + 16 <= floatCount; off += 4) {
                    if (LooksLikeProjectionMatrix(f + off)) {
                        MatrixCandidate cand{};
                        cand.passIndex = q.passIndex;
                        cand.cbSlot = q.slot;
                        cand.cbByteWidth = desc.ByteWidth;
                        cand.byteOffset = off * sizeof(float);
                        cand.kind = "Projection";
                        std::memcpy(cand.m, f + off, 16 * sizeof(float));
                        g_matrixCandidates.push_back(cand);
                        break;
                    }
                }
                m_immediateCtx->Unmap(staging.Get(), 0);
            }
        }
        q.buffer->Release();
    }
    g_queuedCbs.clear();
}

void D3D11PipelineTracer::RecordDrawEvent(ID3D11DeviceContext* ctx, bool isDeferred, const char* kind, UINT count) {
    std::lock_guard<std::mutex> lock(g_traceMutex);
    g_totalDraws++;

    ID3D11RenderTargetView* rtvs[4] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(4, rtvs, &dsv);

    std::vector<TexInfo> rtvInfos;
    for (int i = 0; i < 4; ++i) {
        if (rtvs[i]) {
            rtvInfos.push_back(DescribeView(rtvs[i], m_backBufferPtr));
            rtvs[i]->Release();
        }
    }
    TexInfo dsvInfo{};
    bool hasDsv = false;
    if (dsv) {
        dsvInfo = DescribeView(dsv, m_backBufferPtr);
        hasDsv = (dsvInfo.ptr != nullptr);
        dsv->Release();
    }

    D3D11_VIEWPORT vp = {};
    UINT numVp = 1;
    ctx->RSGetViewports(&numVp, &vp);

    ID3D11PixelShader* ps = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ctx->PSGetShader(&ps, nullptr, nullptr);
    ctx->VSGetShader(&vs, nullptr, nullptr);
    void* psPtr = ps;
    void* vsPtr = vs;
    if (ps) ps->Release();
    if (vs) vs->Release();

    const DWORD tid = GetCurrentThreadId();
    const bool isSmallQuad = (count <= 6);
    bool canMerge = false;
    if (!g_passes.empty() && !isSmallQuad) {
        auto& prev = g_passes.back();
        const void* prevRtv0 = prev.rtvs.empty() ? nullptr : prev.rtvs[0].ptr;
        const void* curRtv0 = rtvInfos.empty() ? nullptr : rtvInfos[0].ptr;
        if (prev.eventKind == "PASS" &&
            prev.isDeferred == isDeferred &&
            prev.threadId == tid &&
            prev.firstDrawVertOrIdx > 6 &&
            prevRtv0 == curRtv0 &&
            prev.dsv.ptr == dsvInfo.ptr &&
            std::fabs(prev.vpWidth - vp.Width) < 0.5f &&
            std::fabs(prev.vpHeight - vp.Height) < 0.5f) {
            canMerge = true;
            prev.drawCount++;
            prev.totalVertOrIdx += count;

            // Capture VS CBs from the MAIN 3D GBuffer geometry pass (draws >= 10, with RTVs + Reverse-Z DSV)
            if (!g_queuedMain3DCbs && hasDsv && !prev.rtvs.empty() &&
                dsvInfo.format == DXGI_FORMAT_R32G8X24_TYPELESS &&
                dsvInfo.width >= 640 && dsvInfo.width <= 3840 && prev.drawCount >= 10) {
                g_queuedMain3DCbs = true;
                QueueConstantBuffersForReadback(ctx, prev.index);
            }
        }
    }

    if (!canMerge) {
        PassRecord rec{};
        rec.index = static_cast<uint32_t>(g_passes.size()) + 1;
        rec.isDeferred = isDeferred;
        rec.threadId = tid;
        rec.eventKind = isSmallQuad ? std::string("QUAD_") + kind : "PASS";
        rec.rtvs = std::move(rtvInfos);
        rec.dsv = dsvInfo;
        rec.hasDsv = hasDsv;
        if (hasDsv) {
            auto it = g_depthClearValues.find(dsvInfo.ptr);
            if (it != g_depthClearValues.end()) {
                rec.clearDepth = it->second;
            }
        }
        rec.vpWidth = vp.Width;
        rec.vpHeight = vp.Height;
        rec.psPtr = psPtr;
        rec.vsPtr = vsPtr;
        rec.drawCount = 1;
        rec.firstDrawVertOrIdx = count;
        rec.totalVertOrIdx = count;

        ID3D11ShaderResourceView* srvs[8] = {};
        ctx->PSGetShaderResources(0, 8, srvs);
        for (int i = 0; i < 8; ++i) {
            if (srvs[i]) {
                TexInfo t = DescribeView(srvs[i], m_backBufferPtr);
                if (t.width >= 320 && t.height >= 180) {
                    rec.srvs.push_back(t);
                }
                srvs[i]->Release();
            }
        }

        g_passes.push_back(std::move(rec));
    }
}

void D3D11PipelineTracer::RecordCopyOrResolve(bool isDeferred, const char* kind, ID3D11Resource* dst, ID3D11Resource* src) {
    std::lock_guard<std::mutex> lock(g_traceMutex);
    TexInfo s = DescribeResource(src, m_backBufferPtr);
    TexInfo d = DescribeResource(dst, m_backBufferPtr);
    if (s.width >= 320 || d.width >= 320) {
        PassRecord rec{};
        rec.index = static_cast<uint32_t>(g_passes.size()) + 1;
        rec.isDeferred = isDeferred;
        rec.threadId = GetCurrentThreadId();
        rec.eventKind = kind;
        rec.srcTex = s;
        rec.dstTex = d;
        g_passes.push_back(std::move(rec));
    }
}

void D3D11PipelineTracer::RecordClearDSV(bool isDeferred, ID3D11DepthStencilView* dsv, UINT clearFlags, FLOAT depth) {
    if (!dsv || (clearFlags & D3D11_CLEAR_DEPTH) == 0) return;
    std::lock_guard<std::mutex> lock(g_traceMutex);
    TexInfo t = DescribeView(dsv, m_backBufferPtr);
    if (t.ptr) {
        g_depthClearValues[t.ptr] = depth;
        PassRecord rec{};
        rec.index = static_cast<uint32_t>(g_passes.size()) + 1;
        rec.isDeferred = isDeferred;
        rec.threadId = GetCurrentThreadId();
        rec.eventKind = "CLEAR_DSV";
        rec.dsv = t;
        rec.hasDsv = true;
        rec.clearDepth = depth;
        g_passes.push_back(std::move(rec));
    }
}

void D3D11PipelineTracer::RecordDispatch(bool isDeferred, UINT x, UINT y, UINT z) {
    std::lock_guard<std::mutex> lock(g_traceMutex);
    PassRecord rec{};
    rec.index = static_cast<uint32_t>(g_passes.size()) + 1;
    rec.isDeferred = isDeferred;
    rec.threadId = GetCurrentThreadId();
    rec.eventKind = "DISPATCH";
    rec.dispatchX = x; rec.dispatchY = y; rec.dispatchZ = z;
    g_passes.push_back(std::move(rec));
}

void D3D11PipelineTracer::FlushReportToDisk() {
    std::lock_guard<std::mutex> lock(g_traceMutex);

    std::ofstream ofs(m_outputPath, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
        m_status.summary = "Failed to write Seivelun_FrameTrace.log";
        return;
    }

    ofs << "====================================================================\n";
    ofs << "Seivelun D3D11 1-Frame Pipeline Trace (Imm + Deferred Contexts)\n";
    ofs << "Total Recorded Events/Passes: " << g_passes.size() << " | Total Draw Calls: " << g_totalDraws << "\n";
    ofs << "BackBuffer Ptr: 0x" << std::hex << reinterpret_cast<uintptr_t>(m_backBufferPtr) << std::dec << "\n";
    ofs << "====================================================================\n\n";

    for (const auto& p : g_passes) {
        char hdr[320];
        std::snprintf(hdr, sizeof(hdr), "#%03u [%s tid=%-5lu] [%-14s] draws=%-4u verts=%-8llu VP=%.0fx%.0f PS=0x%p VS=0x%p",
                      p.index, p.isDeferred ? "DEF" : "IMM", static_cast<unsigned long>(p.threadId),
                      p.eventKind.c_str(), p.drawCount,
                      static_cast<unsigned long long>(p.totalVertOrIdx),
                      p.vpWidth, p.vpHeight, p.psPtr, p.vsPtr);
        ofs << hdr << "\n";

        if (p.eventKind == "COPY" || p.eventKind == "RESOLVE") {
            ofs << "     SRC: " << FormatTex(p.srcTex) << " -> DST: " << FormatTex(p.dstTex) << "\n";
            continue;
        }
        if (p.eventKind == "EXEC_CMDLIST" || p.eventKind == "FINISH_CMDLIST") {
            ofs << "     CmdList: 0x" << std::hex << reinterpret_cast<uintptr_t>(p.cmdListPtr) << std::dec << "\n";
            continue;
        }
        if (p.eventKind == "DISPATCH") {
            ofs << "     Groups: (" << p.dispatchX << ", " << p.dispatchY << ", " << p.dispatchZ << ")\n";
            continue;
        }
        if (p.eventKind == "CLEAR_DSV") {
            ofs << "     DSV: " << FormatTex(p.dsv) << " | ClearDepth=" << p.clearDepth << "\n";
            continue;
        }

        for (size_t i = 0; i < p.rtvs.size(); ++i) {
            ofs << "     RTV[" << i << "]: " << FormatTex(p.rtvs[i]) << "\n";
        }
        if (p.hasDsv) {
            ofs << "     DSV  : " << FormatTex(p.dsv);
            if (p.clearDepth >= 0.0f) {
                ofs << " (ClearDepth=" << p.clearDepth << ")";
            }
            ofs << "\n";
        }
        for (size_t i = 0; i < p.srvs.size(); ++i) {
            ofs << "     SRV[" << i << "]: " << FormatTex(p.srvs[i]) << "\n";
        }
    }

    ofs << "\n====================================================================\n";
    ofs << "Detected Camera Projection Matrix Candidates (" << g_matrixCandidates.size() << ")\n";
    ofs << "====================================================================\n";
    for (const auto& c : g_matrixCandidates) {
        char buf[512];
        std::snprintf(
            buf, sizeof(buf),
            "Pass #%03u | VS CB slot b%u (size=%u) @ offset +0x%X [%s]\n"
            "  [ %8.4f %8.4f %8.4f %8.4f ]\n"
            "  [ %8.4f %8.4f %8.4f %8.4f ]\n"
            "  [ %8.4f %8.4f %8.4f %8.4f ]\n"
            "  [ %8.4f %8.4f %8.4f %8.4f ]\n",
            c.passIndex, c.cbSlot, c.cbByteWidth, c.byteOffset, c.kind.c_str(),
            c.m[0], c.m[1], c.m[2], c.m[3],
            c.m[4], c.m[5], c.m[6], c.m[7],
            c.m[8], c.m[9], c.m[10], c.m[11],
            c.m[12], c.m[13], c.m[14], c.m[15]
        );
        ofs << buf;
    }

    ofs << "\n====================================================================\n";
    ofs << "Raw Main-3D VS Constant Buffers (" << g_rawCbDumps.size() << ")\n";
    ofs << "====================================================================\n";
    for (const auto& d : g_rawCbDumps) {
        ofs << "Pass #" << d.passIndex << " | VS CB b" << d.cbSlot << " (ByteWidth=" << d.cbByteWidth << "):\n";
        for (size_t i = 0; i + 3 < d.floats.size(); i += 4) {
            char row[160];
            std::snprintf(row, sizeof(row), "  +0x%03zX: [ %10.4f %10.4f %10.4f %10.4f ]\n",
                          i * 4, d.floats[i], d.floats[i + 1], d.floats[i + 2], d.floats[i + 3]);
            ofs << row;
        }
    }

    ofs.flush();
    m_status.lastPassCount = static_cast<uint32_t>(g_passes.size());
    m_status.lastDrawCalls = g_totalDraws;
    m_status.summary = "Captured " + std::to_string(m_status.lastPassCount) +
                       " passes (" + std::to_string(m_status.lastDrawCalls) +
                       " draws) -> Seivelun_FrameTrace.log";
    core::LogInfo("[PipelineTracer] %s", m_status.summary.c_str());
    MessageBeep(MB_OK);
}

// Re-entrancy guards: Windows d3d11.dll routes some DeferredContext calls through
// ImmediateContext's vtable function first, which then calls into the DeferredContext function!
thread_local bool g_inDrawIndexed = false;
thread_local bool g_inDraw = false;
thread_local bool g_inDrawIdxInst = false;
thread_local bool g_inDrawInst = false;
thread_local bool g_inOmSetRtv = false;
thread_local bool g_inDispatch = false;
thread_local bool g_inRsSetVp = false;
thread_local bool g_inCopy = false;
thread_local bool g_inClearDsv = false;
thread_local bool g_inResolve = false;
thread_local bool g_inClearState = false;

struct ScopedFlag {
    bool& flag;
    explicit ScopedFlag(bool& f) : flag(f) { flag = true; }
    ~ScopedFlag() { flag = false; }
};

inline FnRSSetViewports GetOrigRSSetViewportsFor(ID3D11DeviceContext* ctx) {
    if (ctx && ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED && g_origDefRSSetViewports) {
        return g_origDefRSSetViewports;
    }
    return g_origImmRSSetViewports;
}

// --- Immediate Context Detours ---
void WINAPI D3D11PipelineTracer::DetourImmDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT startIndex, INT baseVertex) {
    if (g_inDrawIndexed) {
        g_origImmDrawIndexed(ctx, indexCount, startIndex, baseVertex);
        return;
    }
    ScopedFlag guard(g_inDrawIndexed);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordDrawEvent(ctx, isDef, "DrawIdx", indexCount);
    }
    if (indexCount <= 6) {
        upscaler::P5SUpscalePipeline::Get().OnNon3DOrFullscreenDraw(ctx, GetOrigRSSetViewportsFor(ctx));
        if (indexCount == 6) {
            ID3D11ShaderResourceView* origSrv0 = nullptr;
            const bool swapped = upscaler::P5SUpscalePipeline::Get().BeginDrawIndexedIntercept(ctx, indexCount, origSrv0);
            g_origImmDrawIndexed(ctx, indexCount, startIndex, baseVertex);
            if (swapped) upscaler::P5SUpscalePipeline::Get().EndDrawIndexedIntercept(ctx, origSrv0);
            return;
        }
        g_origImmDrawIndexed(ctx, indexCount, startIndex, baseVertex);
        return;
    }
    upscaler::P5SUpscalePipeline::Get().On3DGeometryDraw(ctx, indexCount, GetOrigRSSetViewportsFor(ctx));
    g_origImmDrawIndexed(ctx, indexCount, startIndex, baseVertex);
}
void WINAPI D3D11PipelineTracer::DetourImmDraw(ID3D11DeviceContext* ctx, UINT vertexCount, UINT startVertex) {
    if (g_inDraw) { g_origImmDraw(ctx, vertexCount, startVertex); return; }
    ScopedFlag guard(g_inDraw);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordDrawEvent(ctx, isDef, "Draw", vertexCount);
    }
    upscaler::P5SUpscalePipeline::Get().OnNon3DOrFullscreenDraw(ctx, GetOrigRSSetViewportsFor(ctx));
    g_origImmDraw(ctx, vertexCount, startVertex);
}
void WINAPI D3D11PipelineTracer::DetourImmDrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT idxPerInst, UINT instCnt, UINT startIdx, INT baseVert, UINT startInst) {
    if (g_inDrawIdxInst) { g_origImmDrawIndexedInst(ctx, idxPerInst, instCnt, startIdx, baseVert, startInst); return; }
    ScopedFlag guard(g_inDrawIdxInst);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordDrawEvent(ctx, isDef, "DrawIdxInst", idxPerInst * instCnt);
    }
    upscaler::P5SUpscalePipeline::Get().On3DGeometryDraw(ctx, idxPerInst * instCnt, GetOrigRSSetViewportsFor(ctx));
    g_origImmDrawIndexedInst(ctx, idxPerInst, instCnt, startIdx, baseVert, startInst);
}
void WINAPI D3D11PipelineTracer::DetourImmDrawInstanced(ID3D11DeviceContext* ctx, UINT vertPerInst, UINT instCnt, UINT startVert, UINT startInst) {
    if (g_inDrawInst) { g_origImmDrawInst(ctx, vertPerInst, instCnt, startVert, startInst); return; }
    ScopedFlag guard(g_inDrawInst);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordDrawEvent(ctx, isDef, "DrawInst", vertPerInst * instCnt);
    }
    upscaler::P5SUpscalePipeline::Get().OnNon3DOrFullscreenDraw(ctx, GetOrigRSSetViewportsFor(ctx));
    g_origImmDrawInst(ctx, vertPerInst, instCnt, startVert, startInst);
}
void WINAPI D3D11PipelineTracer::DetourImmOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (g_inOmSetRtv) { g_origImmOMSetRtvs(ctx, numViews, rtvs, dsv); return; }
    ScopedFlag guard(g_inOmSetRtv);
    g_origImmOMSetRtvs(ctx, numViews, rtvs, dsv);
    const auto origSc = (ctx && ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED && g_origDefRSSetScissor)
        ? g_origDefRSSetScissor : g_origImmRSSetScissor;
    upscaler::P5SUpscalePipeline::Get().OnOMSetRenderTargets(ctx, dsv, GetOrigRSSetViewportsFor(ctx), origSc);
}
void WINAPI D3D11PipelineTracer::DetourImmDispatch(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
    if (g_inDispatch) { g_origImmDispatch(ctx, x, y, z); return; }
    ScopedFlag guard(g_inDispatch);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordDispatch(isDef, x, y, z);
    }
    g_origImmDispatch(ctx, x, y, z);
}
void WINAPI D3D11PipelineTracer::DetourImmRSSetViewports(ID3D11DeviceContext* ctx, UINT numViewports, const D3D11_VIEWPORT* viewports) {
    if (g_inRsSetVp) { g_origImmRSSetViewports(ctx, numViewports, viewports); return; }
    ScopedFlag guard(g_inRsSetVp);
    upscaler::P5SUpscalePipeline::Get().OnRSSetViewports(ctx, numViewports, viewports, g_origImmRSSetViewports);
}
thread_local bool g_inRsSetScissor = false;
void WINAPI D3D11PipelineTracer::DetourImmRSSetScissorRects(ID3D11DeviceContext* ctx, UINT numRects, const D3D11_RECT* rects) {
    if (g_inRsSetScissor) { g_origImmRSSetScissor(ctx, numRects, rects); return; }
    ScopedFlag guard(g_inRsSetScissor);
    upscaler::P5SUpscalePipeline::Get().OnRSSetScissorRects(ctx, numRects, rects, g_origImmRSSetScissor);
}
void WINAPI D3D11PipelineTracer::DetourImmCopyResource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src) {
    if (g_inCopy) { g_origImmCopyResource(ctx, dst, src); return; }
    ScopedFlag guard(g_inCopy);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordCopyOrResolve(isDef, "COPY", dst, src);
    }
    ID3D11Resource* replacementSrc = nullptr;
    if (upscaler::P5SUpscalePipeline::Get().TryInterceptCopyResource(ctx, dst, src, replacementSrc) && replacementSrc) {
        g_origImmCopyResource(ctx, dst, replacementSrc);
        return;
    }
    g_origImmCopyResource(ctx, dst, src);
}
void WINAPI D3D11PipelineTracer::DetourImmClearDSV(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT clearFlags, FLOAT depth, UINT8 stencil) {
    if (g_inClearDsv) { g_origImmClearDSV(ctx, dsv, clearFlags, depth, stencil); return; }
    ScopedFlag guard(g_inClearDsv);
    upscaler::P5SUpscalePipeline::Get().OnClearDepthStencilView(ctx, dsv, clearFlags, depth);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordClearDSV(isDef, dsv, clearFlags, depth);
    }
    g_origImmClearDSV(ctx, dsv, clearFlags, depth, stencil);
}
void WINAPI D3D11PipelineTracer::DetourImmResolveSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT fmt) {
    if (g_inResolve) { g_origImmResolve(ctx, dst, dstSub, src, srcSub, fmt); return; }
    ScopedFlag guard(g_inResolve);
    if (g_capturing.load(std::memory_order_relaxed)) {
        const bool isDef = ctx && (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);
        D3D11PipelineTracer::Get().RecordCopyOrResolve(isDef, "RESOLVE", dst, src);
    }
    g_origImmResolve(ctx, dst, dstSub, src, srcSub, fmt);
}
void WINAPI D3D11PipelineTracer::DetourImmExecuteCommandList(ID3D11DeviceContext* ctx, ID3D11CommandList* cmdList, BOOL restoreState) {
    if (g_capturing.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(g_traceMutex);
        PassRecord rec{};
        rec.index = static_cast<uint32_t>(g_passes.size()) + 1;
        rec.isDeferred = false;
        rec.threadId = GetCurrentThreadId();
        rec.eventKind = "EXEC_CMDLIST";
        rec.cmdListPtr = cmdList;
        g_passes.push_back(std::move(rec));
    }
    if (!restoreState) {
        upscaler::P5SUpscalePipeline::Get().OnContextStateCleared(ctx);
    }
    g_origImmExecCmdList(ctx, cmdList, restoreState);
    upscaler::P5SUpscalePipeline::Get().OnAfterExecuteCommandList(ctx, cmdList);
}
void WINAPI D3D11PipelineTracer::DetourImmClearState(ID3D11DeviceContext* ctx) {
    if (g_inClearState) { g_origImmClearState(ctx); return; }
    ScopedFlag guard(g_inClearState);
    upscaler::P5SUpscalePipeline::Get().OnContextStateCleared(ctx);
    g_origImmClearState(ctx);
}

// --- Deferred Context Detours ---
void WINAPI D3D11PipelineTracer::DetourDefDrawIndexed(ID3D11DeviceContext* ctx, UINT indexCount, UINT startIndex, INT baseVertex) {
    if (g_inDrawIndexed) {
        g_origDefDrawIndexed(ctx, indexCount, startIndex, baseVertex);
        return;
    }
    ScopedFlag guard(g_inDrawIndexed);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordDrawEvent(ctx, true, "DrawIdx", indexCount);
    const auto origVpFn = g_origDefRSSetViewports ? g_origDefRSSetViewports : g_origImmRSSetViewports;
    if (indexCount <= 6) {
        upscaler::P5SUpscalePipeline::Get().OnNon3DOrFullscreenDraw(ctx, origVpFn);
        if (indexCount == 6) {
            ID3D11ShaderResourceView* origSrv0 = nullptr;
            const bool swapped = upscaler::P5SUpscalePipeline::Get().BeginDrawIndexedIntercept(ctx, indexCount, origSrv0);
            g_origDefDrawIndexed(ctx, indexCount, startIndex, baseVertex);
            if (swapped) upscaler::P5SUpscalePipeline::Get().EndDrawIndexedIntercept(ctx, origSrv0);
            return;
        }
        g_origDefDrawIndexed(ctx, indexCount, startIndex, baseVertex);
        return;
    }
    upscaler::P5SUpscalePipeline::Get().On3DGeometryDraw(ctx, indexCount, origVpFn);
    g_origDefDrawIndexed(ctx, indexCount, startIndex, baseVertex);
}
void WINAPI D3D11PipelineTracer::DetourDefDraw(ID3D11DeviceContext* ctx, UINT vertexCount, UINT startVertex) {
    if (g_inDraw) { g_origDefDraw(ctx, vertexCount, startVertex); return; }
    ScopedFlag guard(g_inDraw);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordDrawEvent(ctx, true, "Draw", vertexCount);
    upscaler::P5SUpscalePipeline::Get().OnNon3DOrFullscreenDraw(ctx, g_origDefRSSetViewports ? g_origDefRSSetViewports : g_origImmRSSetViewports);
    g_origDefDraw(ctx, vertexCount, startVertex);
}
void WINAPI D3D11PipelineTracer::DetourDefDrawIndexedInstanced(ID3D11DeviceContext* ctx, UINT idxPerInst, UINT instCnt, UINT startIdx, INT baseVert, UINT startInst) {
    if (g_inDrawIdxInst) { g_origDefDrawIndexedInst(ctx, idxPerInst, instCnt, startIdx, baseVert, startInst); return; }
    ScopedFlag guard(g_inDrawIdxInst);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordDrawEvent(ctx, true, "DrawIdxInst", idxPerInst * instCnt);
    upscaler::P5SUpscalePipeline::Get().On3DGeometryDraw(ctx, idxPerInst * instCnt, g_origDefRSSetViewports ? g_origDefRSSetViewports : g_origImmRSSetViewports);
    g_origDefDrawIndexedInst(ctx, idxPerInst, instCnt, startIdx, baseVert, startInst);
}
void WINAPI D3D11PipelineTracer::DetourDefDrawInstanced(ID3D11DeviceContext* ctx, UINT vertPerInst, UINT instCnt, UINT startVert, UINT startInst) {
    if (g_inDrawInst) { g_origDefDrawInst(ctx, vertPerInst, instCnt, startVert, startInst); return; }
    ScopedFlag guard(g_inDrawInst);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordDrawEvent(ctx, true, "DrawInst", vertPerInst * instCnt);
    upscaler::P5SUpscalePipeline::Get().OnNon3DOrFullscreenDraw(ctx, g_origDefRSSetViewports ? g_origDefRSSetViewports : g_origImmRSSetViewports);
    g_origDefDrawInst(ctx, vertPerInst, instCnt, startVert, startInst);
}
void WINAPI D3D11PipelineTracer::DetourDefOMSetRenderTargets(ID3D11DeviceContext* ctx, UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (g_inOmSetRtv) { g_origDefOMSetRtvs(ctx, numViews, rtvs, dsv); return; }
    ScopedFlag guard(g_inOmSetRtv);
    g_origDefOMSetRtvs(ctx, numViews, rtvs, dsv);
    upscaler::P5SUpscalePipeline::Get().OnOMSetRenderTargets(
        ctx, dsv,
        g_origDefRSSetViewports ? g_origDefRSSetViewports : g_origImmRSSetViewports,
        g_origDefRSSetScissor ? g_origDefRSSetScissor : g_origImmRSSetScissor);
}
void WINAPI D3D11PipelineTracer::DetourDefDispatch(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
    if (g_inDispatch) { g_origDefDispatch(ctx, x, y, z); return; }
    ScopedFlag guard(g_inDispatch);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordDispatch(true, x, y, z);
    g_origDefDispatch(ctx, x, y, z);
}
void WINAPI D3D11PipelineTracer::DetourDefRSSetViewports(ID3D11DeviceContext* ctx, UINT numViewports, const D3D11_VIEWPORT* viewports) {
    if (g_inRsSetVp) { g_origDefRSSetViewports(ctx, numViewports, viewports); return; }
    ScopedFlag guard(g_inRsSetVp);
    upscaler::P5SUpscalePipeline::Get().OnRSSetViewports(ctx, numViewports, viewports, g_origDefRSSetViewports);
}
void WINAPI D3D11PipelineTracer::DetourDefRSSetScissorRects(ID3D11DeviceContext* ctx, UINT numRects, const D3D11_RECT* rects) {
    if (g_inRsSetScissor) { g_origDefRSSetScissor(ctx, numRects, rects); return; }
    ScopedFlag guard(g_inRsSetScissor);
    upscaler::P5SUpscalePipeline::Get().OnRSSetScissorRects(ctx, numRects, rects, g_origDefRSSetScissor);
}
void WINAPI D3D11PipelineTracer::DetourDefCopyResource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src) {
    if (g_inCopy) { g_origDefCopyResource(ctx, dst, src); return; }
    ScopedFlag guard(g_inCopy);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordCopyOrResolve(true, "COPY", dst, src);
    ID3D11Resource* replacementSrc = nullptr;
    if (upscaler::P5SUpscalePipeline::Get().TryInterceptCopyResource(ctx, dst, src, replacementSrc) && replacementSrc) {
        g_origDefCopyResource(ctx, dst, replacementSrc);
        return;
    }
    g_origDefCopyResource(ctx, dst, src);
}
void WINAPI D3D11PipelineTracer::DetourDefClearDSV(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT clearFlags, FLOAT depth, UINT8 stencil) {
    if (g_inClearDsv) { g_origDefClearDSV(ctx, dsv, clearFlags, depth, stencil); return; }
    ScopedFlag guard(g_inClearDsv);
    upscaler::P5SUpscalePipeline::Get().OnClearDepthStencilView(ctx, dsv, clearFlags, depth);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordClearDSV(true, dsv, clearFlags, depth);
    g_origDefClearDSV(ctx, dsv, clearFlags, depth, stencil);
}
void WINAPI D3D11PipelineTracer::DetourDefResolveSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT fmt) {
    if (g_inResolve) { g_origDefResolve(ctx, dst, dstSub, src, srcSub, fmt); return; }
    ScopedFlag guard(g_inResolve);
    if (g_capturing.load(std::memory_order_relaxed)) D3D11PipelineTracer::Get().RecordCopyOrResolve(true, "RESOLVE", dst, src);
    g_origDefResolve(ctx, dst, dstSub, src, srcSub, fmt);
}
void WINAPI D3D11PipelineTracer::DetourDefClearState(ID3D11DeviceContext* ctx) {
    if (g_inClearState) { g_origDefClearState(ctx); return; }
    ScopedFlag guard(g_inClearState);
    upscaler::P5SUpscalePipeline::Get().OnContextStateCleared(ctx);
    g_origDefClearState(ctx);
}
HRESULT WINAPI D3D11PipelineTracer::DetourDefFinishCommandList(ID3D11DeviceContext* ctx, BOOL restoreDeferredState, ID3D11CommandList** ppCmdList) {
    const HRESULT hr = g_origDefFinishCmdList(ctx, restoreDeferredState, ppCmdList);
    if (SUCCEEDED(hr) && ppCmdList && *ppCmdList) {
        if (g_capturing.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(g_traceMutex);
            PassRecord rec{};
            rec.index = static_cast<uint32_t>(g_passes.size()) + 1;
            rec.isDeferred = true;
            rec.threadId = GetCurrentThreadId();
            rec.eventKind = "FINISH_CMDLIST";
            rec.cmdListPtr = *ppCmdList;
            g_passes.push_back(std::move(rec));
        }
        upscaler::P5SUpscalePipeline::Get().OnFinishCommandList(ctx, *ppCmdList, restoreDeferredState != FALSE);
    } else if (!restoreDeferredState) {
        upscaler::P5SUpscalePipeline::Get().OnContextStateCleared(ctx);
    }
    return hr;
}

} // namespace p5s::hooks
