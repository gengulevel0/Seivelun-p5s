#include "upscaler/p5s_upscale_pipeline.hpp"
#include "hooks/p5s_display_features.hpp"
#include "core/logger.hpp"

#include <d3dcompiler.h>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace p5s::upscaler {

namespace {

float HaltonSequence(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    while (index > 0) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(index % base);
        index /= base;
    }
    return r;
}

// 1-thread GPU Compute Shader: computes Reproj = Inverse(currViewProj) * prevViewProj
// directly from P5S Pass #17 VS CB b0 snapshots (zero CPU readback / zero stall!).
const char* kComputeReprojShaderHLSL = R"(
cbuffer CurrCamCB : register(b0)
{
    float4 cR0;
    float4 cR1;
    float4 cR2;
    float4 cR3;
};

cbuffer PrevCamCB : register(b1)
{
    float4 pR0;
    float4 pR1;
    float4 pR2;
    float4 pR3;
};

struct ReprojData
{
    float4 r0;
    float4 r1;
    float4 r2;
    float4 r3;
    uint4  flags;
};

RWStructuredBuffer<ReprojData> gOut : register(u0);

float4x4 Inverse4x4(float4x4 m, out float outDet)
{
    float a00 = m[0][0], a01 = m[0][1], a02 = m[0][2], a03 = m[0][3];
    float a10 = m[1][0], a11 = m[1][1], a12 = m[1][2], a13 = m[1][3];
    float a20 = m[2][0], a21 = m[2][1], a22 = m[2][2], a23 = m[2][3];
    float a30 = m[3][0], a31 = m[3][1], a32 = m[3][2], a33 = m[3][3];

    float b00 = a00 * a11 - a01 * a10;
    float b01 = a00 * a12 - a02 * a10;
    float b02 = a00 * a13 - a03 * a10;
    float b03 = a01 * a12 - a02 * a11;
    float b04 = a01 * a13 - a03 * a11;
    float b05 = a02 * a13 - a03 * a12;
    float b06 = a20 * a31 - a21 * a30;
    float b07 = a20 * a32 - a22 * a30;
    float b08 = a20 * a33 - a23 * a30;
    float b09 = a21 * a32 - a22 * a31;
    float b10 = a21 * a33 - a23 * a31;
    float b11 = a22 * a33 - a23 * a32;

    outDet = b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06;
    if (abs(outDet) < 1e-6 || !isfinite(outDet))
    {
        return float4x4(
            1, 0, 0, 0,
            0, 1, 0, 0,
            0, 0, 1, 0,
            0, 0, 0, 1
        );
    }

    float invDet = 1.0 / outDet;
    return float4x4(
        ( a11 * b11 - a12 * b10 + a13 * b09) * invDet,
        (-a01 * b11 + a02 * b10 - a03 * b09) * invDet,
        ( a31 * b05 - a32 * b04 + a33 * b03) * invDet,
        (-a21 * b05 + a22 * b04 - a23 * b03) * invDet,

        (-a10 * b11 + a12 * b08 - a13 * b07) * invDet,
        ( a00 * b11 - a02 * b08 + a03 * b07) * invDet,
        (-a30 * b05 + a32 * b02 - a33 * b01) * invDet,
        ( a20 * b05 - a22 * b02 + a23 * b01) * invDet,

        ( a10 * b10 - a11 * b08 + a13 * b06) * invDet,
        (-a00 * b10 + a01 * b08 - a03 * b06) * invDet,
        ( a30 * b04 - a31 * b02 + a33 * b00) * invDet,
        (-a20 * b04 + a21 * b02 - a23 * b00) * invDet,

        (-a10 * b09 + a11 * b07 - a12 * b06) * invDet,
        ( a00 * b09 - a01 * b07 + a02 * b06) * invDet,
        (-a30 * b03 + a31 * b01 - a32 * b00) * invDet,
        ( a20 * b03 - a21 * b01 + a22 * b00) * invDet
    );
}

[numthreads(1, 1, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    float4x4 currVP = float4x4(cR0, cR1, cR2, cR3);
    float4x4 prevVP = float4x4(pR0, pR1, pR2, pR3);

    float det = 0.0;
    float4x4 invCurr = Inverse4x4(currVP, det);

    ReprojData o;
    if (abs(det) > 1e-4 && isfinite(det))
    {
        float4x4 reproj = mul(invCurr, prevVP);
        o.r0 = reproj[0];
        o.r1 = reproj[1];
        o.r2 = reproj[2];
        o.r3 = reproj[3];
        o.flags = uint4(1, 0, 0, 0);
    }
    else
    {
        o.r0 = float4(1, 0, 0, 0);
        o.r1 = float4(0, 1, 0, 0);
        o.r2 = float4(0, 0, 1, 0);
        o.r3 = float4(0, 0, 0, 1);
        o.flags = uint4(0, 0, 0, 0);
    }
    gOut[0] = o;
}
)";

// Embedded DX11 Compute Shader: prepares Color (R8G8B8A8_UNORM), Depth (R32_FLOAT),
// and true per-pixel Camera Motion Vectors (R16G16_FLOAT, prevUV - currUV) in one fast GPU pass.
const char* kPrepComputeShaderHLSL = R"(
struct ReprojData
{
    float4 r0;
    float4 r1;
    float4 r2;
    float4 r3;
    uint4  flags;
};

cbuffer PrepParams : register(b0)
{
    float2 gCurrJitterPx;
    float2 gPrevJitterPx;
    uint   gEnableMv;
    uint   gProjJitterMode;
    uint2  gPad;
};

Texture2D<float4>           gColorIn : register(t0);
Texture2D<float>            gDepthIn : register(t1);
StructuredBuffer<ReprojData> gReproj : register(t2);

RWTexture2D<float4> gColorOut : register(u0);
RWTexture2D<float>  gDepthOut : register(u1);
RWTexture2D<float2> gMvOut    : register(u2);

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    uint w, h;
    gColorOut.GetDimensions(w, h);
    if (dtid.x >= w || dtid.y >= h)
        return;

    uint dw, dh;
    gDepthIn.GetDimensions(dw, dh);
    uint2 dCoord = dtid.xy;
    if (dw != w || dh != h)
    {
        dCoord = min(uint2((float2(dtid.xy) + 0.5) * float2(dw, dh) / float2(w, h)), uint2(dw - 1, dh - 1));
    }

    float4 col = gColorIn.Load(int3(dtid.xy, 0));
    float  dep = gDepthIn.Load(int3(dCoord, 0));

    float2 mv = float2(0.0, 0.0);
    if (gEnableMv != 0 && gReproj[0].flags.x != 0)
    {
        float4x4 reproj = float4x4(gReproj[0].r0, gReproj[0].r1, gReproj[0].r2, gReproj[0].r3);
        if (gProjJitterMode != 0)
        {
            // Projection-matrix jitter is baked into both currVP and prevVP:
            // unproject directly from the jittered screen pixel, then remove (curr - prev) jitter
            // to yield exact unjittered motion vectors (prevUV - currUV).
            float2 uvCurrJit = (float2(dtid.xy) + 0.5) / float2(w, h);
            float4 clipCurr = float4(uvCurrJit.x * 2.0 - 1.0, 1.0 - uvCurrJit.y * 2.0, max(dep, 1e-6), 1.0);
            float4 clipPrev = mul(clipCurr, reproj);
            if (abs(clipPrev.w) > 1e-5)
            {
                float2 ndcPrev = clipPrev.xy / clipPrev.w;
                float2 uvPrevJit = float2(ndcPrev.x * 0.5 + 0.5, 0.5 - ndcPrev.y * 0.5);
                float2 rawMv = (uvPrevJit - uvCurrJit) + (gCurrJitterPx - gPrevJitterPx) / float2(w, h);
                if (all(isfinite(rawMv)) && abs(rawMv.x) < 1.0 && abs(rawMv.y) < 1.0)
                {
                    mv = rawMv;
                }
            }
        }
        else
        {
            float2 uvUnj = (float2(dtid.xy) + 0.5 - gCurrJitterPx) / float2(w, h);
            float4 clipCurr = float4(uvUnj.x * 2.0 - 1.0, 1.0 - uvUnj.y * 2.0, max(dep, 1e-6), 1.0);
            float4 clipPrev = mul(clipCurr, reproj);
            if (abs(clipPrev.w) > 1e-5)
            {
                float2 ndcPrev = clipPrev.xy / clipPrev.w;
                float2 uvPrev = float2(ndcPrev.x * 0.5 + 0.5, 0.5 - ndcPrev.y * 0.5);
                float2 rawMv = uvPrev - uvUnj;
                if (all(isfinite(rawMv)) && abs(rawMv.x) < 1.0 && abs(rawMv.y) < 1.0)
                {
                    mv = rawMv;
                }
            }
        }
    }

    gColorOut[dtid.xy] = float4(col.rgb, 1.0);
    gDepthOut[dtid.xy] = dep;
    gMvOut[dtid.xy]    = mv;
}
)";

// Optional 4K Split-Screen Compare CS:
// Left half = FSR 4 / DLSS 4K output | Center 2px = Crisp Persona Red line | Right half = Native Bilinear
const char* kSplitCompareShaderHLSL = R"(
Texture2D<float4>   gOrigColor : register(t0);
SamplerState        gLinear    : register(s0);
RWTexture2D<float4> gOut4K     : register(u0);

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    uint w, h;
    gOut4K.GetDimensions(w, h);
    if (dtid.x >= w || dtid.y >= h)
        return;

    uint mid = w / 2;
    if (dtid.x == mid || dtid.x == mid + 1) {
        gOut4K[dtid.xy] = float4(0.95, 0.12, 0.16, 1.0);
        return;
    }
    if (dtid.x > mid + 1) {
        float2 uv = (float2(dtid.xy) + 0.5) / float2(w, h);
        float4 bil = gOrigColor.SampleLevel(gLinear, uv, 0);
        gOut4K[dtid.xy] = float4(bil.rgb, 1.0);
    }
}
)";

// Fast 1:1 RGBA -> BGRA copy CS for 1.0x Native AA CopyResource(BackBuffer, sceneColor) paths
const char* kCopyToBgraShaderHLSL = R"(
Texture2D<float4>   gIn  : register(t0);
RWTexture2D<float4> gOut : register(u0);

[numthreads(16, 16, 1)]
void CSMain(uint3 dtid : SV_DispatchThreadID)
{
    uint w, h;
    gOut.GetDimensions(w, h);
    if (dtid.x >= w || dtid.y >= h)
        return;
    gOut[dtid.xy] = gIn.Load(int3(dtid.xy, 0));
}
)";

// Thread-local per-context fast state cache (zero mutexes, zero heap allocations in draw/OM/RS hot paths!)
struct CtxFastState {
    ID3D11DeviceContext* ctx = nullptr;
    uint64_t frameSeq = 0;
    bool onMain3DDepth = false;
    bool onUiBackbuffer = false;
    bool canJitterPass = false;
    bool hasVp = false;
    bool vpJittered = false;
    bool vpUiRemapped = false;
    bool hasScissor = false;
    bool scissorUiRemapped = false;
    bool pass526Queued = false;
    UINT numVps = 0;
    UINT numScissors = 0;
    D3D11_VIEWPORT origVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    D3D11_RECT origScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
};

constexpr size_t kCtxCacheSlots = 4;
thread_local CtxFastState tl_ctxCache[kCtxCacheSlots]{};
thread_local size_t tl_ctxCacheCursor = 0;

CtxFastState& GetCtxFastState(ID3D11DeviceContext* ctx, uint64_t currentFrameSeq) {
    for (size_t i = 0; i < kCtxCacheSlots; ++i) {
        if (tl_ctxCache[i].ctx == ctx) {
            if (tl_ctxCache[i].frameSeq != currentFrameSeq) {
                tl_ctxCache[i].frameSeq = currentFrameSeq;
                tl_ctxCache[i].pass526Queued = false;
            }
            return tl_ctxCache[i];
        }
    }
    CtxFastState& slot = tl_ctxCache[tl_ctxCacheCursor % kCtxCacheSlots];
    tl_ctxCacheCursor++;
    slot = CtxFastState{};
    slot.ctx = ctx;
    slot.frameSeq = currentFrameSeq;
    return slot;
}

bool IsSrgbFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
}

DXGI_FORMAT RawUnormViewForColor(DXGI_FORMAT texFmt) {
    switch (texFmt) {
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R11G11B10_FLOAT:
            return DXGI_FORMAT_R11G11B10_FLOAT;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default:
            return texFmt;
    }
}

DXGI_FORMAT DepthSrvFormatFor(DXGI_FORMAT texFmt) {
    switch (texFmt) {
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        default:
            return DXGI_FORMAT_R32_FLOAT;
    }
}

} // namespace

P5SUpscalePipeline& P5SUpscalePipeline::Get() {
    static P5SUpscalePipeline instance;
    return instance;
}

bool P5SUpscalePipeline::CompilePrepComputeShader() {
    if (m_prepCS) return true;

    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> errBlob;
    HRESULT hr = D3DCompile(
        kPrepComputeShaderHLSL,
        std::strlen(kPrepComputeShaderHLSL),
        "P5SPrepCS",
        nullptr,
        nullptr,
        "CSMain",
        "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        blob.GetAddressOf(),
        errBlob.GetAddressOf()
    );
    if (FAILED(hr) || !blob) {
        if (errBlob) {
            core::LogError("[UpscalePipeline] HLSL compile error: %s",
                           static_cast<const char*>(errBlob->GetBufferPointer()));
        }
        return false;
    }

    hr = m_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, m_prepCS.GetAddressOf());
    if (FAILED(hr)) {
        core::LogError("[UpscalePipeline] CreateComputeShader(Prep) failed (hr=0x%08X)", static_cast<unsigned int>(hr));
        return false;
    }

    // Compile Reprojection CS (Inverse(currVP) * prevVP)
    ComPtr<ID3DBlob> reprojBlob;
    ComPtr<ID3DBlob> reprojErr;
    if (SUCCEEDED(D3DCompile(
            kComputeReprojShaderHLSL, std::strlen(kComputeReprojShaderHLSL), "P5SReprojCS",
            nullptr, nullptr, "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            reprojBlob.GetAddressOf(), reprojErr.GetAddressOf())) && reprojBlob) {
        m_device->CreateComputeShader(reprojBlob->GetBufferPointer(), reprojBlob->GetBufferSize(), nullptr, m_reprojCS.GetAddressOf());
    } else if (reprojErr) {
        core::LogError("[UpscalePipeline] ReprojCS compile error: %s", static_cast<const char*>(reprojErr->GetBufferPointer()));
    }

    // Compile optional Split-Screen Compare CS & linear sampler
    ComPtr<ID3DBlob> splitBlob;
    ComPtr<ID3DBlob> splitErr;
    if (SUCCEEDED(D3DCompile(
            kSplitCompareShaderHLSL, std::strlen(kSplitCompareShaderHLSL), "P5SSplitCompareCS",
            nullptr, nullptr, "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            splitBlob.GetAddressOf(), splitErr.GetAddressOf())) && splitBlob) {
        m_device->CreateComputeShader(splitBlob->GetBufferPointer(), splitBlob->GetBufferSize(), nullptr, m_splitCompareCS.GetAddressOf());
    }

    ComPtr<ID3DBlob> bgraBlob;
    ComPtr<ID3DBlob> bgraErr;
    if (SUCCEEDED(D3DCompile(
            kCopyToBgraShaderHLSL, std::strlen(kCopyToBgraShaderHLSL), "P5SCopyToBgraCS",
            nullptr, nullptr, "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
            bgraBlob.GetAddressOf(), bgraErr.GetAddressOf())) && bgraBlob) {
        m_device->CreateComputeShader(bgraBlob->GetBufferPointer(), bgraBlob->GetBufferSize(), nullptr, m_copyToBgraCS.GetAddressOf());
    }
    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    m_device->CreateSamplerState(&sampDesc, m_linearClampSampler.GetAddressOf());

    EnsureCameraBuffers();
    return true;
}

bool P5SUpscalePipeline::EnsureCameraBuffers() {
    if (m_cameraSnapBuf && m_prevCameraSnapBuf && m_reprojBuf && m_reprojUav && m_reprojSrv && m_prepParamsCb) {
        return true;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = 160;
    cbDesc.Usage = D3D11_USAGE_DEFAULT;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    m_device->CreateBuffer(&cbDesc, nullptr, m_cameraSnapBuf.ReleaseAndGetAddressOf());
    m_device->CreateBuffer(&cbDesc, nullptr, m_prevCameraSnapBuf.ReleaseAndGetAddressOf());

    D3D11_BUFFER_DESC paramsDesc{};
    paramsDesc.ByteWidth = 32;
    paramsDesc.Usage = D3D11_USAGE_DEFAULT;
    paramsDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    m_device->CreateBuffer(&paramsDesc, nullptr, m_prepParamsCb.ReleaseAndGetAddressOf());

    D3D11_BUFFER_DESC sbDesc{};
    sbDesc.ByteWidth = 80; // float4x4 (64B) + uint4 flags (16B)
    sbDesc.Usage = D3D11_USAGE_DEFAULT;
    sbDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbDesc.StructureByteStride = 80;
    if (SUCCEEDED(m_device->CreateBuffer(&sbDesc, nullptr, m_reprojBuf.ReleaseAndGetAddressOf())) && m_reprojBuf) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_UNKNOWN;
        uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavDesc.Buffer.FirstElement = 0;
        uavDesc.Buffer.NumElements = 1;
        m_device->CreateUnorderedAccessView(m_reprojBuf.Get(), &uavDesc, m_reprojUav.ReleaseAndGetAddressOf());

        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
        srvDesc.Format = DXGI_FORMAT_UNKNOWN;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        srvDesc.Buffer.FirstElement = 0;
        srvDesc.Buffer.NumElements = 1;
        m_device->CreateShaderResourceView(m_reprojBuf.Get(), &srvDesc, m_reprojSrv.ReleaseAndGetAddressOf());
    }

    return m_cameraSnapBuf && m_prevCameraSnapBuf && m_reprojUav && m_reprojSrv && m_prepParamsCb;
}

bool P5SUpscalePipeline::Initialize(ID3D11Device* device, ID3D11DeviceContext* immediateCtx, const std::filesystem::path& moduleDir) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized && m_device == device) {
        return true;
    }

    m_device = device;
    m_immediateCtx = immediateCtx;
    m_moduleDir = moduleDir;

    if (!CompilePrepComputeShader()) {
        m_statusText = "Failed to compile DX11 Prep Compute Shader";
        return false;
    }

    // Pre-load AMD FidelityFX SDK 2.4.0 & Intel XeSS 2.x loaders (if present in Seivelun\)
    m_fsr4.LoadRuntime(moduleDir);
    m_xess.LoadRuntime(moduleDir);

    const auto& cfg = core::ConfigManager::Get();
    m_enableJitter = cfg.enableJitter;
    m_flipJitterSign = cfg.flipJitterSign;
    m_enableCameraMv = cfg.enableCameraMv;

    m_initialized = true;
    m_forceResetNextFrame = true;
    core::LogInfo("[UpscalePipeline] Initialized (FSR4=%s, XeSS=%s).",
                  m_fsr4.IsRuntimeLoaded() ? "Loaded" : "Missing",
                  m_xess.IsRuntimeLoaded() ? "Loaded" : "Missing");
    return true;
}

void P5SUpscalePipeline::Shutdown() {
    std::lock_guard<std::mutex> lock(m_mutex);
    hooks::P5SDisplayFeatures::Get().SetProjectionJitter(false, 0.0f, 0.0f);
    m_cachedColorSrv.Reset();
    m_cachedColorKey = nullptr;
    m_cachedColorFmt = DXGI_FORMAT_UNKNOWN;
    m_cachedDepthSrv.Reset();
    m_cachedDepthKey = nullptr;
    m_cachedDepthFmt = DXGI_FORMAT_UNKNOWN;
    m_atomicBackBufferPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDepthPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDsvPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDsvAltPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicCamSnapDst.store(nullptr, std::memory_order_relaxed);
    m_atomicCanJitter.store(false, std::memory_order_relaxed);
    m_atomicNeedCamSnap.store(false, std::memory_order_relaxed);
    m_atomicNeedPass526.store(false, std::memory_order_relaxed);
    m_deferredPendingJobs.clear();
    m_cmdListJobs.clear();
    m_sceneDepthTex.Reset();
    m_nativeSceneCaptureTex.Reset();
    m_displayMirrorBgraUav.Reset();
    m_displayMirrorBgra.Reset();
    m_displayMirrorUav.Reset();
    m_displayMirrorRawSrv.Reset();
    m_displayMirrorSrv.Reset();
    m_displayMirrorTex.Reset();
    m_prepParamsCb.Reset();
    m_reprojSrv.Reset();
    m_reprojUav.Reset();
    m_reprojBuf.Reset();
    m_prevCameraSnapBuf.Reset();
    m_cameraSnapBuf.Reset();
    m_linearClampSampler.Reset();
    m_copyToBgraCS.Reset();
    m_splitCompareCS.Reset();
    m_reprojCS.Reset();
    m_prepCS.Reset();
    m_fsr4.Shutdown();
    m_dlss.Shutdown();
    m_xess.Shutdown();
    m_device = nullptr;
    m_immediateCtx = nullptr;
    m_initialized = false;
}

void P5SUpscalePipeline::OnResizeBuffers() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cachedColorSrv.Reset();
    m_cachedColorKey = nullptr;
    m_cachedColorFmt = DXGI_FORMAT_UNKNOWN;
    m_cachedDepthSrv.Reset();
    m_cachedDepthKey = nullptr;
    m_cachedDepthFmt = DXGI_FORMAT_UNKNOWN;
    m_atomicBackBufferPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDepthPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDsvPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDsvAltPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicUiDepthPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicUiDsvPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicUiPhaseActive.store(false, std::memory_order_relaxed);
    m_atomicCanJitter.store(false, std::memory_order_relaxed);
    m_atomicNeedCamSnap.store(false, std::memory_order_relaxed);
    m_atomicNeedPass526.store(false, std::memory_order_relaxed);
    m_deferredPendingJobs.clear();
    m_cmdListJobs.clear();
    m_sceneDepthTex.Reset();
    m_nativeSceneCaptureTex.Reset();
    m_displayMirrorBgraUav.Reset();
    m_displayMirrorBgra.Reset();
    m_displayMirrorUav.Reset();
    m_displayMirrorRawSrv.Reset();
    m_displayMirrorSrv.Reset();
    m_displayMirrorTex.Reset();
    m_backBufferPtr = nullptr;
    m_mirrorHasValidContent = false;
    m_bgraMirrorHasValidContent = false;
    m_saw3DDepthClearThisFrame = false;
    m_hasPrevCameraSnap = false;
    m_prevMvJitterX = 0.0f;
    m_prevMvJitterY = 0.0f;
    m_capturedCameraThis3DFrame = false;
    m_loggedFirstIntercept = false;
    m_forceResetNextFrame = true;
}

void P5SUpscalePipeline::OnRenderScaleHotSwitched() {
    std::lock_guard<std::mutex> lock(m_mutex);
    hooks::P5SDisplayFeatures::Get().SetProjectionJitter(false, 0.0f, 0.0f);
    m_cachedColorSrv.Reset();
    m_cachedColorKey = nullptr;
    m_cachedColorFmt = DXGI_FORMAT_UNKNOWN;
    m_cachedDepthSrv.Reset();
    m_cachedDepthKey = nullptr;
    m_cachedDepthFmt = DXGI_FORMAT_UNKNOWN;
    m_atomicSceneDepthPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDsvPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicSceneDsvAltPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicUiDepthPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicUiDsvPtr.store(nullptr, std::memory_order_relaxed);
    m_atomicUiPhaseActive.store(false, std::memory_order_relaxed);
    m_atomicCanJitter.store(false, std::memory_order_relaxed);
    m_atomicNeedCamSnap.store(false, std::memory_order_relaxed);
    m_atomicNeedPass526.store(false, std::memory_order_relaxed);
    m_deferredPendingJobs.clear();
    m_cmdListJobs.clear();
    m_sceneDepthTex.Reset();
    m_mirrorHasValidContent = false;
    m_bgraMirrorHasValidContent = false;
    m_saw3DDepthClearThisFrame = false;
    m_hasPrevCameraSnap = false;
    m_prevMvJitterX = 0.0f;
    m_prevMvJitterY = 0.0f;
    m_capturedCameraThis3DFrame = false;
    m_loggedFirstIntercept = false;
    m_consecutiveErrors = 0;
    m_forceResetNextFrame = true;
}

void P5SUpscalePipeline::OnBeginFrame(IDXGISwapChain* swapChain, float frameTimeDeltaMs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_atomicFrameSeq.fetch_add(1, std::memory_order_relaxed);
    m_atomicUiPhaseActive.store(false, std::memory_order_relaxed);
    m_interceptedThisFrame = false;
    m_saw3DDepthClearThisFrame = false;
    m_activeThisFrame = false;
    m_lastFrameTimeMs = (frameTimeDeltaMs > 0.5f && frameTimeDeltaMs < 200.0f) ? frameTimeDeltaMs : 8.3333f;

    if (swapChain) {
        ComPtr<ID3D11Texture2D> bb;
        if (SUCCEEDED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(bb.GetAddressOf()))) && bb) {
            m_backBufferPtr = bb.Get();
            D3D11_TEXTURE2D_DESC d{};
            bb->GetDesc(&d);
            m_displayW = d.Width;
            m_displayH = d.Height;
            m_atomicBackBufferPtr.store(m_backBufferPtr, std::memory_order_relaxed);
            m_atomicDisplayW.store(m_displayW, std::memory_order_relaxed);
            m_atomicDisplayH.store(m_displayH, std::memory_order_relaxed);
        }
    }

    const auto backend = core::ConfigManager::Get().upscalerBackend;
    if (backend != m_lastBackend) {
        m_lastBackend = backend;
        m_mirrorHasValidContent = false;
        m_bgraMirrorHasValidContent = false;
        m_hasPrevCameraSnap = false;
        m_prevMvJitterX = 0.0f;
        m_prevMvJitterY = 0.0f;
        m_forceResetNextFrame = true;
        m_consecutiveErrors = 0;
    }

    const bool upscalerOn = (backend != core::UpscalerBackend::None);
    const bool useProjJitter =
        upscalerOn && m_enableJitter &&
        m_sceneDepthW > 0 && m_sceneDepthH > 0 &&
        hooks::P5SDisplayFeatures::Get().IsProjectionJitterSupported();

    if (useProjJitter) {
        const float scale = (m_displayW > 0)
            ? std::max(1.0f, static_cast<float>(m_displayW) / static_cast<float>(m_sceneDepthW))
            : 1.0f;
        const uint32_t phaseCount = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::ceil(8.0f * scale * scale)), 8u, 32u
        );
        const uint32_t haltonIdx = (m_jitterIndex % phaseCount) + 1u;
        m_jitterIndex++;
        const float ssScaleX = (m_displayW > 0 && m_sceneDepthW > m_displayW)
            ? (static_cast<float>(m_sceneDepthW) / static_cast<float>(m_displayW)) : 1.0f;
        const float ssScaleY = (m_displayH > 0 && m_sceneDepthH > m_displayH)
            ? (static_cast<float>(m_sceneDepthH) / static_cast<float>(m_displayH)) : 1.0f;

        // Symmetrical [-0.5, +0.5) Halton(2,3) jitter directly in CView::BuildPerspectiveMatrix (m[2][0], m[2][1]):
        // 100% consistent across all 3D geometry (including 6-index quads), 2nd-pass reflective floors,
        // SSR, decals, and InvViewProj — zero RSSetViewports jitter, zero negative-viewport dropout/flicker!
        const float jxRender = HaltonSequence(haltonIdx, 2u) - 0.5f;
        const float jyRender = HaltonSequence(haltonIdx, 3u) - 0.5f;
        const float m20 = -2.0f * jxRender / static_cast<float>(m_sceneDepthW);
        const float m21 = +2.0f * jyRender / static_cast<float>(m_sceneDepthH);
        hooks::P5SDisplayFeatures::Get().SetProjectionJitter(true, m20, m21);

        m_recUsedProjJitter = true;
        m_recJitterX   = jxRender / ssScaleX;
        m_recJitterY   = jyRender / ssScaleY;
        m_recVpJitterX = m_recJitterX;
        m_recVpJitterY = m_recJitterY;
        m_atomicCanJitter.store(false, std::memory_order_relaxed);
    } else {
        hooks::P5SDisplayFeatures::Get().SetProjectionJitter(false, 0.0f, 0.0f);
        m_recUsedProjJitter = false;
        if (!upscalerOn || !m_enableJitter) {
            m_recJitterX = 0.0f;
            m_recJitterY = 0.0f;
            m_recVpJitterX = 0.0f;
            m_recVpJitterY = 0.0f;
        }
        m_atomicCanJitter.store(upscalerOn && m_enableJitter && m_sceneDepthW > 0, std::memory_order_relaxed);
    }

    m_atomicCamSnapDst.store(m_cameraSnapBuf.Get(), std::memory_order_relaxed);
    m_atomicNeedPass526.store(
        upscalerOn && m_backBufferPtr != nullptr && m_sceneDepthW > 0 &&
        (m_displayW == 0 || (m_sceneDepthW <= m_displayW && m_sceneDepthH <= m_displayH)),
        std::memory_order_relaxed
    );
    if (!upscalerOn) {
        m_atomicNeedCamSnap.store(false, std::memory_order_relaxed);
    }

    // Update Ultrawide centered 16:9 UI viewport/scissor transform atomics
    const bool fixUiReq = core::ConfigManager::Get().ultrawideFixUi;
    if (fixUiReq && m_displayW > 0 && m_displayH > 0) {
        const float w = static_cast<float>(m_displayW);
        const float h = static_cast<float>(m_displayH);
        const float aspect = w / h;
        constexpr float kBase169 = 16.0f / 9.0f;
        if (std::fabs(aspect - kBase169) > 0.01f) {
            if (aspect > kBase169) {
                const float uiW = h * kBase169;
                m_atomicUiOffX.store((w - uiW) * 0.5f, std::memory_order_relaxed);
                m_atomicUiOffY.store(0.0f, std::memory_order_relaxed);
                m_atomicUiScaleX.store(uiW / w, std::memory_order_relaxed);
                m_atomicUiScaleY.store(1.0f, std::memory_order_relaxed);
            } else {
                const float uiH = w / kBase169;
                m_atomicUiOffX.store(0.0f, std::memory_order_relaxed);
                m_atomicUiOffY.store((h - uiH) * 0.5f, std::memory_order_relaxed);
                m_atomicUiScaleX.store(1.0f, std::memory_order_relaxed);
                m_atomicUiScaleY.store(uiH / h, std::memory_order_relaxed);
            }
            m_atomicFixUiActive.store(true, std::memory_order_relaxed);
        } else {
            m_atomicFixUiActive.store(false, std::memory_order_relaxed);
        }
    } else {
        m_atomicFixUiActive.store(false, std::memory_order_relaxed);
    }

    // Prevent stale command list map growth if a command list was discarded
    if (m_cmdListJobs.size() > 16) {
        m_cmdListJobs.clear();
    }
}

void P5SUpscalePipeline::OnClearDepthStencilView(
    ID3D11DeviceContext* ctx,
    ID3D11DepthStencilView* dsv,
    UINT clearFlags,
    FLOAT depth) {
    if (!m_initialized || !dsv || (clearFlags & D3D11_CLEAR_DEPTH) == 0) {
        return;
    }
    // P5S main 3D scene depth (R32G8X24) and UI depth (R24G8) both clear to 0.0f
    if (std::fabs(depth) > 1e-4f) {
        return;
    }

    ComPtr<ID3D11Resource> res;
    dsv->GetResource(res.GetAddressOf());
    ComPtr<ID3D11Texture2D> tex;
    if (!res || FAILED(res.As(&tex)) || !tex) {
        return;
    }

    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.Width < 480 || desc.Height < 270) {
        return;
    }

    // Path A: Main 3D Reverse-Z depth buffer (R32G8X24_TYPELESS) at start of 3D scene (Pass #037)
    // Supports upscaling (< 1.0x), Native AA / DLAA (1.0x), and SSAA + Native AA / DLAA (1.5x / 2.0x)!
    if (desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS || desc.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_lastRenderW = desc.Width;
        m_lastRenderH = desc.Height;
        m_atomicLastRenderW.store(desc.Width, std::memory_order_relaxed);
        m_atomicLastRenderH.store(desc.Height, std::memory_order_relaxed);
        if (m_sceneDepthW != desc.Width || m_sceneDepthH != desc.Height) {
            core::LogInfo("[UpscalePipeline] Scene 3D Reverse-Z depth size -> %ux%u (display=%ux%u, mode=%s)",
                          desc.Width, desc.Height, m_displayW, m_displayH,
                          (m_displayW > 0 && desc.Width > m_displayW) ? "SSAA+NativeAA" :
                          (m_displayW > 0 && desc.Width == m_displayW) ? "NativeAA" : "Upscale");
            m_loggedFirstIntercept = false;
            m_forceResetNextFrame = true;
        }
        m_sceneDepthTex = tex;
        m_sceneDepthW = desc.Width;
        m_sceneDepthH = desc.Height;
        m_sceneDepthFmt = desc.Format;
        m_saw3DDepthClearThisFrame = true;

        // Advance fallback viewport Halton(2, 3) jitter ONLY when projection-matrix jitter is unavailable.
        // When projection-matrix jitter is active (Steam v1.03 default), OnBeginFrame already synchronized
        // the exact Halton phase before CView::BuildPerspectiveMatrix built this frame's projection matrix.
        m_capturedCameraThis3DFrame = false;
        const bool upscalerOn = (core::ConfigManager::Get().upscalerBackend != core::UpscalerBackend::None);
        if (!m_recUsedProjJitter) {
            if (upscalerOn && m_enableJitter && m_displayW > 0 && desc.Width > 0) {
                const float scale = std::max(1.0f, static_cast<float>(m_displayW) / static_cast<float>(desc.Width));
                const uint32_t phaseCount = std::clamp<uint32_t>(
                    static_cast<uint32_t>(std::ceil(8.0f * scale * scale)), 8u, 32u
                );
                const uint32_t haltonIdx = (m_jitterIndex % phaseCount) + 1u;
                m_jitterIndex++;
                const float ssScaleX = (m_displayW > 0 && desc.Width > m_displayW)
                    ? (static_cast<float>(desc.Width) / static_cast<float>(m_displayW)) : 1.0f;
                const float ssScaleY = (m_displayH > 0 && desc.Height > m_displayH)
                    ? (static_cast<float>(desc.Height) / static_cast<float>(m_displayH)) : 1.0f;
                // Fallback viewport jitter: keep BOTH TopLeftX and TopLeftY strictly inside (0, +0.5)
                // so negative viewport origins never trigger clipPos-vs-Depth floor dropouts.
                m_recVpJitterX = 0.5f * HaltonSequence(haltonIdx, 2u);
                m_recJitterX   = (m_recVpJitterX - 0.25f) / ssScaleX;
                m_recVpJitterY = 0.5f * HaltonSequence(haltonIdx, 3u);
                m_recJitterY   = (m_recVpJitterY - 0.25f) / ssScaleY;
            } else {
                m_recJitterX = 0.0f;
                m_recJitterY = 0.0f;
                m_recVpJitterX = 0.0f;
                m_recVpJitterY = 0.0f;
            }
        }

        // Publish lock-free atomic snapshot for OMSetRenderTargets / RSSetViewports / On3DGeometryDraw
        m_atomicSceneDepthPtr.store(tex.Get(), std::memory_order_relaxed);
        m_atomicSceneDsvPtr.store(dsv, std::memory_order_relaxed);
        m_atomicSceneDsvAltPtr.store(nullptr, std::memory_order_relaxed);
        m_atomicSceneW.store(desc.Width, std::memory_order_relaxed);
        m_atomicSceneH.store(desc.Height, std::memory_order_relaxed);
        m_atomicVpJitterX.store(m_recVpJitterX, std::memory_order_relaxed);
        m_atomicVpJitterY.store(m_recVpJitterY, std::memory_order_relaxed);
        m_atomicCamSnapDst.store(m_cameraSnapBuf.Get(), std::memory_order_relaxed);
        m_atomicCanJitter.store(upscalerOn && m_enableJitter && !m_recUsedProjJitter, std::memory_order_relaxed);
        m_atomicNeedCamSnap.store(upscalerOn && m_enableCameraMv && (m_cameraSnapBuf != nullptr), std::memory_order_relaxed);
        m_atomicNeedPass526.store(
            upscalerOn && m_backBufferPtr != nullptr &&
            (m_displayW == 0 || (desc.Width <= m_displayW && desc.Height <= m_displayH)),
            std::memory_order_relaxed
        );
        return;
    }

    // Path B: Exact 3D -> 2D UI boundary (Pass #363 clears full-screen R24G8_TYPELESS right before UI draws!).
    // Record UI DSV & phase BEFORE checking upscaler backend so Ultrawide 16:9 UI centering works even when Upscaler=Off.
    if ((desc.Format != DXGI_FORMAT_R24G8_TYPELESS && desc.Format != DXGI_FORMAT_D24_UNORM_S8_UINT) || !ctx) {
        return;
    }

    const uint32_t dispW = m_atomicDisplayW.load(std::memory_order_relaxed);
    const uint32_t dispH = m_atomicDisplayH.load(std::memory_order_relaxed);
    if (dispW > 0 && dispH > 0 && desc.Width == dispW && desc.Height == dispH) {
        m_atomicUiDepthPtr.store(tex.Get(), std::memory_order_relaxed);
        m_atomicUiDsvPtr.store(dsv, std::memory_order_relaxed);
        m_atomicUiPhaseActive.store(true, std::memory_order_relaxed);
    }

    const auto backend = core::ConfigManager::Get().upscalerBackend;
    if (backend == core::UpscalerBackend::None) {
        return;
    }
    if (backend == core::UpscalerBackend::FSR4 && !m_fsr4.IsRuntimeLoaded()) {
        return;
    }
    if (backend == core::UpscalerBackend::XeSS && !m_xess.IsRuntimeLoaded()) {
        return;
    }

    const bool isDeferred = (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);

    ID3D11Texture2D* expectedBB = nullptr;
    ID3D11Texture2D* captureDst = nullptr;
    ID3D11Texture2D* bgraMirror = nullptr;
    bool canOverwriteBB = false;
    PendingUpscaleJob job{};
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_backBufferPtr || !m_sceneDepthTex || !m_saw3DDepthClearThisFrame || m_consecutiveErrors >= 3) {
            return;
        }
        // Handle both 1.0x Native AA AND 1.5x/2.0x SSAA + Native AA / DLAA here!
        // (For 1.5x/2.0x, Pass #526 has already downsampled the supersampled 3D scene into BackBuffer;
        // capturing BackBuffer at Pass #363 runs FSR 4 Native AA / DLAA right on top before UI draws!)
        if (desc.Width != m_displayW || desc.Height != m_displayH ||
            m_sceneDepthW < m_displayW || m_sceneDepthH < m_displayH) {
            return;
        }
        if (isDeferred) {
            if (m_deferredPendingJobs.find(ctx) != m_deferredPendingJobs.end()) {
                return;
            }
        } else if (m_interceptedThisFrame) {
            return;
        }

        if (!EnsureNativeSceneCapture(m_displayW, m_displayH) ||
            !EnsureDisplayMirror(m_displayW, m_displayH, false) ||
            !EnsureDisplayMirrorBgra(m_displayW, m_displayH)) {
            return;
        }

        expectedBB = m_backBufferPtr;
        captureDst = m_nativeSceneCaptureTex.Get();
        bgraMirror = m_displayMirrorBgra.Get();

        job.sceneColor = m_nativeSceneCaptureTex;
        job.colorSrvFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        job.sceneDepth = m_sceneDepthTex;
        job.depthTexFormat = m_sceneDepthFmt;
        job.renderW = m_displayW;
        job.renderH = m_displayH;
        job.displayW = m_displayW;
        job.displayH = m_displayH;
        job.jitterX = m_recJitterX;
        job.jitterY = m_recJitterY;
        job.usedProjJitter = m_recUsedProjJitter;
        job.vpJitterX = m_recUsedProjJitter
            ? m_recJitterX
            : ((m_sceneDepthW > m_displayW && m_displayW > 0)
                ? (m_recVpJitterX * static_cast<float>(m_displayW) / static_cast<float>(m_sceneDepthW))
                : m_recVpJitterX);
        job.vpJitterY = m_recUsedProjJitter
            ? m_recJitterY
            : ((m_sceneDepthH > m_displayH && m_displayH > 0)
                ? (m_recVpJitterY * static_cast<float>(m_displayH) / static_cast<float>(m_sceneDepthH))
                : m_recVpJitterY);
        job.hasCameraSnap = m_capturedCameraThis3DFrame;
        job.outputNeedsBgraMirror = true;

        if (!m_loggedFirstIntercept) {
            m_loggedFirstIntercept = true;
            core::LogInfo(
                "[UpscalePipeline] Intercepted %s at UI boundary #363 (%s, tid=%lu): 3D=%ux%u -> %ux%u",
                (m_sceneDepthW > m_displayW) ? "SSAA+NativeAA" : "1.0x NativeAA",
                isDeferred ? "DEFERRED" : "IMMEDIATE",
                static_cast<unsigned long>(GetCurrentThreadId()),
                m_sceneDepthW, m_sceneDepthH, job.displayW, job.displayH
            );
        }

        const bool backendReady = (backend == core::UpscalerBackend::FSR4) ? m_fsr4.IsReady()
                                : (backend == core::UpscalerBackend::XeSS) ? m_xess.IsReady()
                                : m_dlss.IsReady();
        canOverwriteBB = backendReady && m_bgraMirrorHasValidContent;

        if (!isDeferred) {
            m_interceptedThisFrame = true;
        } else {
            m_deferredPendingJobs[ctx] = job;
        }
    }

    // 1. Snapshot pure UI-free 4K 3D scene from BackBuffer before UI renders
    ctx->CopyResource(captureDst, expectedBB);

    if (!isDeferred) {
        if (ExecuteUpscaleJob(ctx, job)) {
            canOverwriteBB = true;
        }
    }

    // 2. Blit Native AA / DLAA 4K result back into BackBuffer right before 4K UI renders on top!
    if (canOverwriteBB && bgraMirror) {
        ctx->CopyResource(expectedBB, bgraMirror);
    }
}

void P5SUpscalePipeline::OnContextStateCleared(ID3D11DeviceContext* ctx) {
    if (!ctx) return;
    auto& st = GetCtxFastState(ctx, m_atomicFrameSeq.load(std::memory_order_relaxed));
    st.onMain3DDepth = false;
    st.onUiBackbuffer = false;
    st.canJitterPass = false;
    st.hasVp = false;
    st.vpJittered = false;
    st.vpUiRemapped = false;
    st.hasScissor = false;
    st.scissorUiRemapped = false;
    st.numVps = 0;
    st.numScissors = 0;
}

void P5SUpscalePipeline::OnOMSetRenderTargets(
    ID3D11DeviceContext* ctx,
    ID3D11DepthStencilView* dsv,
    FnRSSetViewports origRSSetViewports,
    FnRSSetScissorRects origRSSetScissorRects) {
    if (!ctx || !m_initialized) return;

    auto& st = GetCtxFastState(ctx, m_atomicFrameSeq.load(std::memory_order_relaxed));
    void* expectedDepth = m_atomicSceneDepthPtr.load(std::memory_order_relaxed);
    const bool upscalerOn = (core::ConfigManager::Get().upscalerBackend != core::UpscalerBackend::None);

    bool isMain3D = false;
    if (upscalerOn && dsv && expectedDepth) {
        if (dsv == m_atomicSceneDsvPtr.load(std::memory_order_relaxed) ||
            dsv == m_atomicSceneDsvAltPtr.load(std::memory_order_relaxed)) {
            isMain3D = true;
        } else {
            ComPtr<ID3D11Resource> res;
            dsv->GetResource(res.GetAddressOf());
            if (res.Get() == expectedDepth) {
                isMain3D = true;
                m_atomicSceneDsvAltPtr.store(dsv, std::memory_order_relaxed);
            }
        }
    }

    st.onMain3DDepth = isMain3D;

    // Detect 2D UI BackBuffer pass for Ultrawide centered 16:9 UI (no-op on 16:9 monitors!)
    bool isUiBB = false;
    if (m_atomicFixUiActive.load(std::memory_order_relaxed) &&
        m_atomicUiPhaseActive.load(std::memory_order_relaxed) &&
        dsv != nullptr) {
        if (dsv == m_atomicUiDsvPtr.load(std::memory_order_relaxed)) {
            isUiBB = true;
        } else {
            void* uiDepth = m_atomicUiDepthPtr.load(std::memory_order_relaxed);
            if (uiDepth) {
                ComPtr<ID3D11Resource> res;
                dsv->GetResource(res.GetAddressOf());
                if (res.Get() == uiDepth) {
                    isUiBB = true;
                }
            }
        }
    }
    st.onUiBackbuffer = isUiBB;

    // Always restore unjittered viewport on RT transitions so deferred fullscreen passes
    // that keep main3DDepth bound for stencil masking NEVER inherit subpixel viewport jitter.
    if (st.vpJittered) {
        if (origRSSetViewports && st.hasVp && st.numVps > 0) {
            origRSSetViewports(ctx, st.numVps, st.origVps);
        }
        st.vpJittered = false;
    }

    // Apply or restore Ultrawide centered 16:9 UI viewport & scissor rect when crossing UI pass boundary
    if (isUiBB) {
        const float ox = m_atomicUiOffX.load(std::memory_order_relaxed);
        const float oy = m_atomicUiOffY.load(std::memory_order_relaxed);
        const float sx = m_atomicUiScaleX.load(std::memory_order_relaxed);
        const float sy = m_atomicUiScaleY.load(std::memory_order_relaxed);
        if (!st.vpUiRemapped && origRSSetViewports && st.hasVp && st.numVps > 0) {
            D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            for (UINT i = 0; i < st.numVps; ++i) {
                vps[i] = st.origVps[i];
                vps[i].TopLeftX = ox + vps[i].TopLeftX * sx;
                vps[i].TopLeftY = oy + vps[i].TopLeftY * sy;
                vps[i].Width    = vps[i].Width * sx;
                vps[i].Height   = vps[i].Height * sy;
            }
            origRSSetViewports(ctx, st.numVps, vps);
            st.vpUiRemapped = true;
        }
        if (!st.scissorUiRemapped && origRSSetScissorRects && st.hasScissor && st.numScissors > 0) {
            D3D11_RECT rs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            for (UINT i = 0; i < st.numScissors; ++i) {
                rs[i].left   = static_cast<LONG>(std::lround(ox + static_cast<float>(st.origScissors[i].left) * sx));
                rs[i].right  = static_cast<LONG>(std::lround(ox + static_cast<float>(st.origScissors[i].right) * sx));
                rs[i].top    = static_cast<LONG>(std::lround(oy + static_cast<float>(st.origScissors[i].top) * sy));
                rs[i].bottom = static_cast<LONG>(std::lround(oy + static_cast<float>(st.origScissors[i].bottom) * sy));
            }
            origRSSetScissorRects(ctx, st.numScissors, rs);
            st.scissorUiRemapped = true;
        }
    } else {
        if (st.vpUiRemapped) {
            if (origRSSetViewports && st.hasVp && st.numVps > 0) {
                origRSSetViewports(ctx, st.numVps, st.origVps);
            }
            st.vpUiRemapped = false;
        }
        if (st.scissorUiRemapped) {
            if (origRSSetScissorRects && st.hasScissor && st.numScissors > 0) {
                origRSSetScissorRects(ctx, st.numScissors, st.origScissors);
            }
            st.scissorUiRemapped = false;
        }
    }

    bool canJitter = false;
    if (isMain3D && st.hasVp && st.numVps > 0 && m_atomicCanJitter.load(std::memory_order_relaxed)) {
        const uint32_t sceneW = m_atomicSceneW.load(std::memory_order_relaxed);
        const uint32_t sceneH = m_atomicSceneH.load(std::memory_order_relaxed);
        if (sceneW > 0 && sceneH > 0 &&
            std::fabs(st.origVps[0].Width - static_cast<float>(sceneW)) <= 0.5f &&
            std::fabs(st.origVps[0].Height - static_cast<float>(sceneH)) <= 0.5f) {
            canJitter = true;
        }
    }
    st.canJitterPass = canJitter;
}

void P5SUpscalePipeline::OnRSSetViewports(
    ID3D11DeviceContext* ctx,
    UINT numViewports,
    const D3D11_VIEWPORT* viewports,
    FnRSSetViewports origRSSetViewports) {
    if (!origRSSetViewports) return;
    if (!ctx || !m_initialized) {
        origRSSetViewports(ctx, numViewports, viewports);
        return;
    }

    auto& st = GetCtxFastState(ctx, m_atomicFrameSeq.load(std::memory_order_relaxed));
    const UINT copyCount = (viewports && numViewports > 0)
        ? std::min<UINT>(numViewports, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
        : 0u;
    st.numVps = copyCount;
    st.hasVp = (copyCount > 0);
    if (copyCount > 0) {
        std::memcpy(st.origVps, viewports, copyCount * sizeof(D3D11_VIEWPORT));
    }

    bool canJitter = false;
    if (st.onMain3DDepth && copyCount > 0 && m_atomicCanJitter.load(std::memory_order_relaxed)) {
        const uint32_t sceneW = m_atomicSceneW.load(std::memory_order_relaxed);
        const uint32_t sceneH = m_atomicSceneH.load(std::memory_order_relaxed);
        if (sceneW > 0 && sceneH > 0 &&
            std::fabs(viewports[0].Width - static_cast<float>(sceneW)) <= 0.5f &&
            std::fabs(viewports[0].Height - static_cast<float>(sceneH)) <= 0.5f) {
            canJitter = true;
        }
    }
    st.canJitterPass = canJitter;
    st.vpJittered = false;

    if (st.onUiBackbuffer && copyCount > 0 && m_atomicFixUiActive.load(std::memory_order_relaxed)) {
        const float ox = m_atomicUiOffX.load(std::memory_order_relaxed);
        const float oy = m_atomicUiOffY.load(std::memory_order_relaxed);
        const float sx = m_atomicUiScaleX.load(std::memory_order_relaxed);
        const float sy = m_atomicUiScaleY.load(std::memory_order_relaxed);
        D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        for (UINT i = 0; i < copyCount; ++i) {
            vps[i] = viewports[i];
            vps[i].TopLeftX = ox + vps[i].TopLeftX * sx;
            vps[i].TopLeftY = oy + vps[i].TopLeftY * sy;
            vps[i].Width    = vps[i].Width * sx;
            vps[i].Height   = vps[i].Height * sy;
        }
        st.vpUiRemapped = true;
        origRSSetViewports(ctx, copyCount, vps);
        return;
    }

    st.vpUiRemapped = false;
    origRSSetViewports(ctx, numViewports, viewports);
}

void P5SUpscalePipeline::OnRSSetScissorRects(
    ID3D11DeviceContext* ctx,
    UINT numRects,
    const D3D11_RECT* rects,
    FnRSSetScissorRects origRSSetScissorRects) {
    if (!origRSSetScissorRects) return;
    if (!ctx || !m_initialized) {
        origRSSetScissorRects(ctx, numRects, rects);
        return;
    }

    auto& st = GetCtxFastState(ctx, m_atomicFrameSeq.load(std::memory_order_relaxed));
    const UINT copyCount = (rects && numRects > 0)
        ? std::min<UINT>(numRects, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
        : 0u;
    st.numScissors = copyCount;
    st.hasScissor = (copyCount > 0);
    if (copyCount > 0) {
        std::memcpy(st.origScissors, rects, copyCount * sizeof(D3D11_RECT));
    }

    if (st.onUiBackbuffer && copyCount > 0 && m_atomicFixUiActive.load(std::memory_order_relaxed)) {
        const float ox = m_atomicUiOffX.load(std::memory_order_relaxed);
        const float oy = m_atomicUiOffY.load(std::memory_order_relaxed);
        const float sx = m_atomicUiScaleX.load(std::memory_order_relaxed);
        const float sy = m_atomicUiScaleY.load(std::memory_order_relaxed);
        D3D11_RECT rs[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        for (UINT i = 0; i < copyCount; ++i) {
            rs[i].left   = static_cast<LONG>(std::lround(ox + static_cast<float>(rects[i].left) * sx));
            rs[i].right  = static_cast<LONG>(std::lround(ox + static_cast<float>(rects[i].right) * sx));
            rs[i].top    = static_cast<LONG>(std::lround(oy + static_cast<float>(rects[i].top) * sy));
            rs[i].bottom = static_cast<LONG>(std::lround(oy + static_cast<float>(rects[i].bottom) * sy));
        }
        st.scissorUiRemapped = true;
        origRSSetScissorRects(ctx, copyCount, rs);
        return;
    }

    st.scissorUiRemapped = false;
    origRSSetScissorRects(ctx, numRects, rects);
}

void P5SUpscalePipeline::On3DGeometryDraw(
    ID3D11DeviceContext* ctx,
    UINT indexCount,
    FnRSSetViewports origRSSetViewports) {
    if (indexCount <= 6 || !ctx || !m_initialized) {
        return;
    }

    auto& st = GetCtxFastState(ctx, m_atomicFrameSeq.load(std::memory_order_relaxed));

    // Lazily apply subpixel viewport jitter ONCE at the start of a contiguous 3D mesh pass
    // (0 extra RSSetViewports calls on subsequent draws in the same pass, 0 locks, 0 COM calls!)
    if (st.canJitterPass && !st.vpJittered && origRSSetViewports && st.hasVp && st.numVps > 0) {
        D3D11_VIEWPORT jvps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        std::memcpy(jvps, st.origVps, st.numVps * sizeof(D3D11_VIEWPORT));
        jvps[0].TopLeftX += m_atomicVpJitterX.load(std::memory_order_relaxed);
        jvps[0].TopLeftY += m_atomicVpJitterY.load(std::memory_order_relaxed);
        origRSSetViewports(ctx, st.numVps, jvps);
        st.vpJittered = true;
    }

    // 99.95% of all 3D draw calls exit on this single relaxed atomic check (~1 ns)
    if (!m_atomicNeedCamSnap.load(std::memory_order_relaxed)) {
        return;
    }
    if (!st.onMain3DDepth || !st.hasVp) {
        return;
    }
    const uint32_t sceneW = m_atomicSceneW.load(std::memory_order_relaxed);
    const uint32_t sceneH = m_atomicSceneH.load(std::memory_order_relaxed);
    if (std::fabs(st.origVps[0].Width - static_cast<float>(sceneW)) > 0.5f ||
        std::fabs(st.origVps[0].Height - static_cast<float>(sceneH)) > 0.5f) {
        return;
    }

    auto* camSnapDst = static_cast<ID3D11Buffer*>(m_atomicCamSnapDst.load(std::memory_order_relaxed));
    if (!camSnapDst) {
        return;
    }

    ID3D11Buffer* cb0 = nullptr;
    ctx->VSGetConstantBuffers(0, 1, &cb0);
    if (cb0) {
        D3D11_BUFFER_DESC bd{};
        cb0->GetDesc(&bd);
        if (bd.ByteWidth == 160) {
            ctx->CopyResource(camSnapDst, cb0);
            m_atomicNeedCamSnap.store(false, std::memory_order_relaxed);
            std::lock_guard<std::mutex> lock(m_mutex);
            m_capturedCameraThis3DFrame = true;
        }
        cb0->Release();
    }
}

void P5SUpscalePipeline::OnNon3DOrFullscreenDraw(ID3D11DeviceContext* ctx, FnRSSetViewports origRSSetViewports) {
    if (!ctx || !m_initialized) return;
    auto& st = GetCtxFastState(ctx, m_atomicFrameSeq.load(std::memory_order_relaxed));
    if (st.vpJittered) {
        if (origRSSetViewports && st.hasVp && st.numVps > 0) {
            origRSSetViewports(ctx, st.numVps, st.origVps);
        }
        st.vpJittered = false;
    }
}

bool P5SUpscalePipeline::EnsureDisplayMirror(uint32_t displayW, uint32_t displayH, bool srgbView) {
    if (m_displayMirrorTex && m_displayMirrorSrv && m_displayMirrorRawSrv && m_displayMirrorUav &&
        m_mirrorW == displayW && m_mirrorH == displayH && m_mirrorSrgb == srgbView) {
        return true;
    }

    m_displayMirrorUav.Reset();
    m_displayMirrorRawSrv.Reset();
    m_displayMirrorSrv.Reset();
    m_displayMirrorTex.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = displayW;
    td.Height = displayH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

    if (FAILED(m_device->CreateTexture2D(&td, nullptr, m_displayMirrorTex.GetAddressOf())) || !m_displayMirrorTex) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = srgbView ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    if (FAILED(m_device->CreateShaderResourceView(m_displayMirrorTex.Get(), &srvDesc, m_displayMirrorSrv.GetAddressOf()))) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC rawSrvDesc{};
    rawSrvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rawSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    rawSrvDesc.Texture2D.MipLevels = 1;
    if (FAILED(m_device->CreateShaderResourceView(m_displayMirrorTex.Get(), &rawSrvDesc, m_displayMirrorRawSrv.GetAddressOf()))) {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    m_device->CreateUnorderedAccessView(m_displayMirrorTex.Get(), &uavDesc, m_displayMirrorUav.GetAddressOf());

    m_mirrorW = displayW;
    m_mirrorH = displayH;
    m_mirrorSrgb = srgbView;
    m_mirrorHasValidContent = false;
    return true;
}

bool P5SUpscalePipeline::EnsureDisplayMirrorBgra(uint32_t displayW, uint32_t displayH) {
    if (m_displayMirrorBgra && m_displayMirrorBgraUav &&
        m_bgraMirrorW == displayW && m_bgraMirrorH == displayH) {
        return true;
    }
    m_displayMirrorBgraUav.Reset();
    m_displayMirrorBgra.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = displayW;
    td.Height = displayH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(m_device->CreateTexture2D(&td, nullptr, m_displayMirrorBgra.GetAddressOf())) || !m_displayMirrorBgra) {
        return false;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    if (FAILED(m_device->CreateUnorderedAccessView(m_displayMirrorBgra.Get(), &uavDesc, m_displayMirrorBgraUav.GetAddressOf()))) {
        return false;
    }

    m_bgraMirrorW = displayW;
    m_bgraMirrorH = displayH;
    m_bgraMirrorHasValidContent = false;
    return true;
}

bool P5SUpscalePipeline::EnsureNativeSceneCapture(uint32_t displayW, uint32_t displayH) {
    if (m_nativeSceneCaptureTex && m_nativeCapW == displayW && m_nativeCapH == displayH) {
        return true;
    }
    m_nativeSceneCaptureTex.Reset();

    D3D11_TEXTURE2D_DESC td{};
    td.Width = displayW;
    td.Height = displayH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_device->CreateTexture2D(&td, nullptr, m_nativeSceneCaptureTex.GetAddressOf())) || !m_nativeSceneCaptureTex) {
        return false;
    }

    m_nativeCapW = displayW;
    m_nativeCapH = displayH;
    return true;
}

bool P5SUpscalePipeline::BeginDrawIndexedIntercept(
    ID3D11DeviceContext* ctx,
    UINT indexCount,
    ID3D11ShaderResourceView*& outOriginalSrv0) {
    outOriginalSrv0 = nullptr;

    // Ultra-fast lock-free gate: skips 99%+ of 6-index draws (all 3D quads, all UI quads after Pass #526,
    // and all NativeAA/SSAA frames where Path B handles interception) with ZERO mutexes & ZERO COM calls!
    if (indexCount != 6 || !m_atomicNeedPass526.load(std::memory_order_relaxed) || !ctx) {
        return false;
    }

    auto& st = GetCtxFastState(ctx, m_atomicFrameSeq.load(std::memory_order_relaxed));
    if (st.pass526Queued || st.onMain3DDepth) {
        return false;
    }

    const auto backend = core::ConfigManager::Get().upscalerBackend;
    if (!m_initialized || backend == core::UpscalerBackend::None) {
        return false;
    }

    // Always detect context type directly from D3D11! (Windows d3d11.dll routes some
    // DeferredContext draws through ImmediateContext's vtable function first.)
    const bool isDeferred = (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);

    if (backend == core::UpscalerBackend::FSR4 && !m_fsr4.IsRuntimeLoaded()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_statusText = "Missing amd_fidelityfx_loader_dx12.dll";
        return false;
    }
    if (backend == core::UpscalerBackend::XeSS && !m_xess.IsRuntimeLoaded()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_statusText = "Missing libxess.dll in Seivelun\\";
        return false;
    }

    // Quick check: RTV[0] must be the SwapChain BackBuffer (compare lock-free before acquiring mutex!)
    ID3D11RenderTargetView* rtv0 = nullptr;
    ctx->OMGetRenderTargets(1, &rtv0, nullptr);
    if (!rtv0) return false;
    ComPtr<ID3D11Resource> rtvRes;
    rtv0->GetResource(rtvRes.GetAddressOf());
    rtv0->Release();
    if (rtvRes.Get() != m_atomicBackBufferPtr.load(std::memory_order_relaxed)) {
        return false;
    }

    ID3D11Texture2D* expectedBB = nullptr;
    uint32_t expectedSceneW = 0, expectedSceneH = 0;
    uint32_t displayW = 0, displayH = 0;
    ComPtr<ID3D11Texture2D> sceneDepth;
    DXGI_FORMAT sceneDepthFmt = DXGI_FORMAT_UNKNOWN;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_backBufferPtr || !m_sceneDepthTex) {
            return false;
        }
        if (isDeferred) {
            if (m_deferredPendingJobs.find(ctx) != m_deferredPendingJobs.end()) {
                return false;
            }
        } else if (m_interceptedThisFrame) {
            return false;
        }
        expectedBB = m_backBufferPtr;
        expectedSceneW = m_sceneDepthW;
        expectedSceneH = m_sceneDepthH;
        displayW = m_displayW;
        displayH = m_displayH;
        // For 1.5x / 2.0x supersampling, let Pass #526 / CopyResource downsample natively into BackBuffer first;
        // Path B at UI boundary #363 then runs FSR 4 Native AA / DLAA right on top at displayW x displayH!
        if (displayW > 0 && (expectedSceneW > displayW || expectedSceneH > displayH)) {
            return false;
        }
        sceneDepth = m_sceneDepthTex;
        sceneDepthFmt = m_sceneDepthFmt;
    }

    if (rtvRes.Get() != expectedBB) {
        return false;
    }

    // Check SRV[0]: must match the 3D scene color texture (size == main 3D depth size)
    ID3D11ShaderResourceView* srv0 = nullptr;
    ctx->PSGetShaderResources(0, 1, &srv0);
    if (!srv0) return false;

    ComPtr<ID3D11Resource> srvRes;
    srv0->GetResource(srvRes.GetAddressOf());
    ComPtr<ID3D11Texture2D> colorTex;
    if (!srvRes || FAILED(srvRes.As(&colorTex)) || !colorTex) {
        srv0->Release();
        return false;
    }

    D3D11_TEXTURE2D_DESC colorDesc{};
    colorTex->GetDesc(&colorDesc);
    if (colorDesc.Width != expectedSceneW || colorDesc.Height != expectedSceneH ||
        colorDesc.SampleDesc.Count != 1 || (colorDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) {
        srv0->Release();
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srv0->GetDesc(&srvDesc);

    PendingUpscaleJob job{};
    job.sceneColor = colorTex;
    job.colorSrvFormat = srvDesc.Format;
    job.sceneDepth = sceneDepth;
    job.depthTexFormat = sceneDepthFmt;
    job.renderW = colorDesc.Width;
    job.renderH = colorDesc.Height;
    job.displayW = displayW;
    job.displayH = displayH;

    ID3D11ShaderResourceView* mirrorSrv = nullptr;
    bool canSwapSrvNow = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.jitterX = m_recJitterX;
        job.jitterY = m_recJitterY;
        job.vpJitterX = m_recVpJitterX;
        job.vpJitterY = m_recVpJitterY;
        job.usedProjJitter = m_recUsedProjJitter;
        job.hasCameraSnap = m_capturedCameraThis3DFrame;
        if (m_consecutiveErrors >= 3) {
            srv0->Release();
            return false;
        }
        if (!EnsureDisplayMirror(displayW, displayH, IsSrgbFormat(srvDesc.Format))) {
            srv0->Release();
            return false;
        }
        if (!m_loggedFirstIntercept) {
            m_loggedFirstIntercept = true;
            core::LogInfo(
                "[UpscalePipeline] Intercepted Pass #526 (%s, tid=%lu): %ux%u (texFmt=%d srvFmt=%d, depthFmt=%d) -> %ux%u",
                isDeferred ? "DEFERRED" : "IMMEDIATE",
                static_cast<unsigned long>(GetCurrentThreadId()),
                job.renderW, job.renderH,
                static_cast<int>(colorDesc.Format),
                static_cast<int>(srvDesc.Format),
                static_cast<int>(sceneDepthFmt),
                job.displayW, job.displayH
            );
        }
        m_lastRenderW = job.renderW;
        m_lastRenderH = job.renderH;
        m_atomicLastRenderW.store(job.renderW, std::memory_order_relaxed);
        m_atomicLastRenderH.store(job.renderH, std::memory_order_relaxed);
        mirrorSrv = m_displayMirrorSrv.Get();

        // Swap SRV[0] only once m_displayMirrorTex has valid upscaled pixels (prevents black frame #1)
        const bool backendReady = (backend == core::UpscalerBackend::FSR4) ? m_fsr4.IsReady()
                                : (backend == core::UpscalerBackend::XeSS) ? m_xess.IsReady()
                                : m_dlss.IsReady();
        canSwapSrvNow = backendReady && m_mirrorHasValidContent;

        if (!isDeferred) {
            m_interceptedThisFrame = true;
        } else {
            // Queue without splitting the Deferred Command List!
            // (Calling FinishCommandList(TRUE) on P5S's deferred context invalidates D3D11_MAP_WRITE_DISCARD
            // dynamic font/text buffers used right after Pass #526, making skill/dialogue text vanish!)
            m_deferredPendingJobs[ctx] = std::move(job);
        }
        st.pass526Queued = true;
    }

    if (!isDeferred) {
        if (!ExecuteUpscaleJob(ctx, job)) {
            srv0->Release();
            return false;
        }
        canSwapSrvNow = true;
    }

    if (!canSwapSrvNow) {
        srv0->Release();
        return false;
    }

    // Swap SRV[0] to our 4K upscaled texture for Pass #526's fullscreen blit!
    ctx->PSSetShaderResources(0, 1, &mirrorSrv);
    outOriginalSrv0 = srv0;
    return true;
}

void P5SUpscalePipeline::EndDrawIndexedIntercept(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* originalSrv0) {
    if (ctx && originalSrv0) {
        ctx->PSSetShaderResources(0, 1, &originalSrv0);
        originalSrv0->Release();
    }
}

bool P5SUpscalePipeline::TryInterceptCopyResource(
    ID3D11DeviceContext* ctx,
    ID3D11Resource* dst,
    ID3D11Resource* src,
    ID3D11Resource*& outReplacementSrc) {
    outReplacementSrc = nullptr;

    // Ultra-fast lock-free filter: 99.9% of CopyResource calls are not targeting BackBuffer!
    if (!dst || dst != m_atomicBackBufferPtr.load(std::memory_order_relaxed) || !src || !ctx) {
        return false;
    }

    const auto backend = core::ConfigManager::Get().upscalerBackend;
    if (!m_initialized || backend == core::UpscalerBackend::None) {
        return false;
    }
    if (backend == core::UpscalerBackend::FSR4 && !m_fsr4.IsRuntimeLoaded()) {
        return false;
    }
    if (backend == core::UpscalerBackend::XeSS && !m_xess.IsRuntimeLoaded()) {
        return false;
    }

    const bool isDeferred = (ctx->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED);

    ID3D11Texture2D* expectedBB = nullptr;
    uint32_t expectedSceneW = 0, expectedSceneH = 0;
    uint32_t displayW = 0, displayH = 0;
    ComPtr<ID3D11Texture2D> sceneDepth;
    DXGI_FORMAT sceneDepthFmt = DXGI_FORMAT_UNKNOWN;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_backBufferPtr || !m_sceneDepthTex || dst != m_backBufferPtr) {
            return false;
        }
        if (src == m_displayMirrorBgra.Get() || src == m_displayMirrorTex.Get() ||
            dst == m_nativeSceneCaptureTex.Get() || src == m_nativeSceneCaptureTex.Get()) {
            return false;
        }
        if (isDeferred) {
            if (m_deferredPendingJobs.find(ctx) != m_deferredPendingJobs.end()) {
                return false;
            }
        } else if (m_interceptedThisFrame) {
            return false;
        }
        expectedBB = m_backBufferPtr;
        expectedSceneW = m_sceneDepthW;
        expectedSceneH = m_sceneDepthH;
        displayW = m_displayW;
        displayH = m_displayH;
        // For 1.5x / 2.0x supersampling, let Pass #526 / CopyResource downsample natively into BackBuffer first;
        // Path B at UI boundary #363 then runs FSR 4 Native AA / DLAA right on top at displayW x displayH!
        if (displayW > 0 && (expectedSceneW > displayW || expectedSceneH > displayH)) {
            return false;
        }
        sceneDepth = m_sceneDepthTex;
        sceneDepthFmt = m_sceneDepthFmt;
    }
    (void)expectedBB;

    ComPtr<ID3D11Texture2D> colorTex;
    if (FAILED(src->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(colorTex.GetAddressOf()))) || !colorTex) {
        return false;
    }
    D3D11_TEXTURE2D_DESC colorDesc{};
    colorTex->GetDesc(&colorDesc);
    if (colorDesc.Width != expectedSceneW || colorDesc.Height != expectedSceneH ||
        colorDesc.SampleDesc.Count != 1 || (colorDesc.BindFlags & D3D11_BIND_RENDER_TARGET) == 0) {
        return false;
    }

    PendingUpscaleJob job{};
    job.sceneColor = colorTex;
    job.colorSrvFormat = RawUnormViewForColor(colorDesc.Format);
    job.sceneDepth = sceneDepth;
    job.depthTexFormat = sceneDepthFmt;
    job.renderW = colorDesc.Width;
    job.renderH = colorDesc.Height;
    job.displayW = displayW;
    job.displayH = displayH;
    job.outputNeedsBgraMirror = true;

    ID3D11Resource* bgraMirror = nullptr;
    bool canSwapNow = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.jitterX = m_recJitterX;
        job.jitterY = m_recJitterY;
        job.vpJitterX = m_recVpJitterX;
        job.vpJitterY = m_recVpJitterY;
        job.usedProjJitter = m_recUsedProjJitter;
        job.hasCameraSnap = m_capturedCameraThis3DFrame;
        if (m_consecutiveErrors >= 3) {
            return false;
        }
        if (!EnsureDisplayMirror(displayW, displayH, false) || !EnsureDisplayMirrorBgra(displayW, displayH)) {
            return false;
        }
        if (!m_loggedFirstIntercept) {
            m_loggedFirstIntercept = true;
            core::LogInfo(
                "[UpscalePipeline] Intercepted CopyResource->BackBuffer (%s, tid=%lu): %ux%u (texFmt=%d, depthFmt=%d) -> %ux%u",
                isDeferred ? "DEFERRED" : "IMMEDIATE",
                static_cast<unsigned long>(GetCurrentThreadId()),
                job.renderW, job.renderH,
                static_cast<int>(colorDesc.Format),
                static_cast<int>(sceneDepthFmt),
                job.displayW, job.displayH
            );
        }
        m_lastRenderW = job.renderW;
        m_lastRenderH = job.renderH;
        m_atomicLastRenderW.store(job.renderW, std::memory_order_relaxed);
        m_atomicLastRenderH.store(job.renderH, std::memory_order_relaxed);
        bgraMirror = m_displayMirrorBgra.Get();

        const bool backendReady = (backend == core::UpscalerBackend::FSR4) ? m_fsr4.IsReady()
                                : (backend == core::UpscalerBackend::XeSS) ? m_xess.IsReady()
                                : m_dlss.IsReady();
        canSwapNow = backendReady && m_bgraMirrorHasValidContent;

        if (!isDeferred) {
            m_interceptedThisFrame = true;
        } else {
            m_deferredPendingJobs[ctx] = std::move(job);
        }
    }

    if (!isDeferred) {
        if (!ExecuteUpscaleJob(ctx, job)) {
            return false;
        }
        canSwapNow = true;
    }

    if (!canSwapNow || !bgraMirror) {
        return false;
    }

    outReplacementSrc = bgraMirror;
    return true;
}

void P5SUpscalePipeline::OnFinishCommandList(ID3D11DeviceContext* deferredCtx, ID3D11CommandList* cmdList, bool restoreDeferredState) {
    if (!deferredCtx) return;
    if (!restoreDeferredState) {
        OnContextStateCleared(deferredCtx);
    }
    if (!cmdList) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_deferredPendingJobs.find(deferredCtx);
    if (it != m_deferredPendingJobs.end()) {
        m_cmdListJobs[cmdList] = std::move(it->second);
        m_deferredPendingJobs.erase(it);
    }
}

void P5SUpscalePipeline::OnAfterExecuteCommandList(ID3D11DeviceContext* immCtx, ID3D11CommandList* cmdList) {
    if (!immCtx || !cmdList) return;

    PendingUpscaleJob job{};
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_cmdListJobs.find(cmdList);
        if (it == m_cmdListJobs.end()) {
            return;
        }
        job = std::move(it->second);
        m_cmdListJobs.erase(it);
    }

    // Now that the unbroken command list has executed on ImmediateContext, both sceneColor (#520)
    // and sceneDepth are 100% up-to-date on the GPU, AND all dynamic UI text rendered cleanly!
    ExecuteUpscaleJob(immCtx, job);
}

bool P5SUpscalePipeline::ExecuteUpscaleJob(ID3D11DeviceContext* immCtx, const PendingUpscaleJob& job) {
    const auto& cfg = core::ConfigManager::Get();
    const auto backend = cfg.upscalerBackend;
    if (backend == core::UpscalerBackend::None || !immCtx || !job.sceneColor || !job.sceneDepth) {
        return false;
    }
    if (immCtx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
        core::LogError("[UpscalePipeline] Refused ExecuteUpscaleJob on non-immediate D3D11 context!");
        return false;
    }

    ID3D11UnorderedAccessView* colorUav = nullptr;
    ID3D11UnorderedAccessView* depthUav = nullptr;
    ID3D11UnorderedAccessView* mvUav = nullptr;
    ID3D11Texture2D* upscaledOutTex = nullptr;

    if (backend == core::UpscalerBackend::FSR4) {
        if (!m_fsr4.Initialize(m_device, immCtx, job.renderW, job.renderH, job.displayW, job.displayH)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_consecutiveErrors++;
            m_statusText = "FSR 4 Error: " + m_fsr4.StatusMessage();
            return false;
        }
        auto s = m_fsr4.GetInteropSurfaces();
        colorUav = s.colorInUav;
        depthUav = s.depthInUav;
        mvUav = s.mvInUav;
        upscaledOutTex = s.outputOutDx11;
    } else if (backend == core::UpscalerBackend::DLSS) {
        if (!m_dlss.Initialize(m_device, immCtx, m_moduleDir, job.renderW, job.renderH, job.displayW, job.displayH, cfg.upscalerQuality, cfg.dlssPreset)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_consecutiveErrors++;
            m_statusText = "DLSS Error: " + m_dlss.StatusMessage();
            return false;
        }
        auto s = m_dlss.GetSurfaces();
        colorUav = s.colorInUav;
        depthUav = s.depthInUav;
        mvUav = s.mvInUav;
        upscaledOutTex = s.outputOut;
    } else if (backend == core::UpscalerBackend::XeSS) {
        if (!m_xess.Initialize(m_device, immCtx, job.renderW, job.renderH, job.displayW, job.displayH, cfg.upscalerQuality)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_consecutiveErrors++;
            m_statusText = "XeSS Error: " + m_xess.StatusMessage();
            return false;
        }
        auto s = m_xess.GetInteropSurfaces();
        colorUav = s.colorInUav;
        depthUav = s.depthInUav;
        mvUav = s.mvInUav;
        upscaledOutTex = s.outputOutDx11;
    }

    if (!colorUav || !depthUav || !mvUav || !upscaledOutTex) {
        return false;
    }

    // Reuse cached SRVs for P5S scene Color & Depth (0 CreateShaderResourceView calls per frame!)
    D3D11_TEXTURE2D_DESC cDesc{};
    job.sceneColor->GetDesc(&cDesc);
    const DXGI_FORMAT colorSrvFmt = RawUnormViewForColor(cDesc.Format);
    const DXGI_FORMAT depthSrvFmt = DepthSrvFormatFor(job.depthTexFormat);

    if (!m_cachedColorSrv || m_cachedColorKey != job.sceneColor.Get() || m_cachedColorFmt != colorSrvFmt) {
        m_cachedColorSrv.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC cSrvDesc{};
        cSrvDesc.Format = colorSrvFmt;
        cSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        cSrvDesc.Texture2D.MipLevels = 1;
        if (FAILED(m_device->CreateShaderResourceView(job.sceneColor.Get(), &cSrvDesc, m_cachedColorSrv.GetAddressOf())) || !m_cachedColorSrv) {
            core::LogError("[UpscalePipeline] Failed to create Prep color SRV (fmt=%d)", static_cast<int>(colorSrvFmt));
            return false;
        }
        m_cachedColorKey = job.sceneColor.Get();
        m_cachedColorFmt = colorSrvFmt;
    }

    if (!m_cachedDepthSrv || m_cachedDepthKey != job.sceneDepth.Get() || m_cachedDepthFmt != depthSrvFmt) {
        m_cachedDepthSrv.Reset();
        D3D11_SHADER_RESOURCE_VIEW_DESC dSrvDesc{};
        dSrvDesc.Format = depthSrvFmt;
        dSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        dSrvDesc.Texture2D.MipLevels = 1;
        if (FAILED(m_device->CreateShaderResourceView(job.sceneDepth.Get(), &dSrvDesc, m_cachedDepthSrv.GetAddressOf())) || !m_cachedDepthSrv) {
            core::LogError("[UpscalePipeline] Failed to create Prep depth SRV (fmt=%d)", static_cast<int>(depthSrvFmt));
            return false;
        }
        m_cachedDepthKey = job.sceneDepth.Get();
        m_cachedDepthFmt = depthSrvFmt;
    }

    ID3D11ShaderResourceView* colorSrv = m_cachedColorSrv.Get();
    ID3D11ShaderResourceView* depthSrv = m_cachedDepthSrv.Get();

    // Save D3D11 compute state only when a game compute shader is actually bound (skips 36 COM AddRef/Release/frame!)
    ID3D11ComputeShader* prevCS = nullptr;
    ID3D11Buffer* prevCbs[8] = {};
    ID3D11ShaderResourceView* prevSrvs[16] = {};
    ID3D11UnorderedAccessView* prevUavs[8] = {};
    ID3D11SamplerState* prevSamps[4] = {};
    immCtx->CSGetShader(&prevCS, nullptr, nullptr);
    if (prevCS) {
        immCtx->CSGetConstantBuffers(0, 8, prevCbs);
        immCtx->CSGetShaderResources(0, 16, prevSrvs);
        immCtx->CSGetUnorderedAccessViews(0, 8, prevUavs);
        immCtx->CSGetSamplers(0, 4, prevSamps);
    }

    const bool useCameraMv = m_enableCameraMv && job.hasCameraSnap && m_hasPrevCameraSnap &&
                             m_reprojCS && m_cameraSnapBuf && m_prevCameraSnapBuf &&
                             m_reprojUav && m_reprojSrv && m_prepParamsCb;

    // 1. Compute Reproj = Inverse(currViewProj) * prevViewProj on GPU (1 thread, 0 CPU stall)
    if (useCameraMv) {
        ID3D11ShaderResourceView* clearReprojSrv = nullptr;
        immCtx->CSSetShaderResources(2, 1, &clearReprojSrv);

        ID3D11Buffer* camCbs[2] = { m_cameraSnapBuf.Get(), m_prevCameraSnapBuf.Get() };
        ID3D11UnorderedAccessView* rUav = m_reprojUav.Get();
        immCtx->CSSetShader(m_reprojCS.Get(), nullptr, 0);
        immCtx->CSSetConstantBuffers(0, 2, camCbs);
        immCtx->CSSetUnorderedAccessViews(0, 1, &rUav, nullptr);
        immCtx->Dispatch(1, 1, 1);

        ID3D11UnorderedAccessView* nullRUav = nullptr;
        immCtx->CSSetUnorderedAccessViews(0, 1, &nullRUav, nullptr);
    }

    // 2. Update PrepParams CB (currJitter, prevJitter, enableMv, projJitterMode) & run Prep Compute Shader
    const float currMvJitterX = m_enableJitter ? (job.usedProjJitter ? job.jitterX : job.vpJitterX) : 0.0f;
    const float currMvJitterY = m_enableJitter ? (job.usedProjJitter ? job.jitterY : job.vpJitterY) : 0.0f;
    struct PrepParamsData {
        float currJitterX;
        float currJitterY;
        float prevJitterX;
        float prevJitterY;
        uint32_t enableMv;
        uint32_t projJitterMode;
        uint32_t pad0;
        uint32_t pad1;
    } prepParams{
        currMvJitterX,
        currMvJitterY,
        m_prevMvJitterX,
        m_prevMvJitterY,
        useCameraMv ? 1u : 0u,
        job.usedProjJitter ? 1u : 0u,
        0u,
        0u
    };
    if (m_prepParamsCb) {
        immCtx->UpdateSubresource(m_prepParamsCb.Get(), 0, nullptr, &prepParams, 0, 0);
    }

    ID3D11Buffer* prepCb = m_prepParamsCb.Get();
    ID3D11ShaderResourceView* inSrvs[3] = { colorSrv, depthSrv, m_reprojSrv.Get() };
    ID3D11UnorderedAccessView* outUavs[3] = { colorUav, depthUav, mvUav };
    immCtx->CSSetShader(m_prepCS.Get(), nullptr, 0);
    immCtx->CSSetConstantBuffers(0, 1, &prepCb);
    immCtx->CSSetShaderResources(0, 3, inSrvs);
    immCtx->CSSetUnorderedAccessViews(0, 3, outUavs, nullptr);
    immCtx->Dispatch((job.renderW + 15) / 16, (job.renderH + 15) / 16, 1);

    // Save current frame's Camera ViewProj snapshot & its jitter as next frame's prevViewProj
    if (job.hasCameraSnap && m_cameraSnapBuf && m_prevCameraSnapBuf) {
        immCtx->CopyResource(m_prevCameraSnapBuf.Get(), m_cameraSnapBuf.Get());
        m_prevMvJitterX = currMvJitterX;
        m_prevMvJitterY = currMvJitterY;
        m_hasPrevCameraSnap = true;
    }

    // Unbind UAVs/SRVs before upscaler executes
    ID3D11ShaderResourceView* nullSrvs[3] = { nullptr, nullptr, nullptr };
    ID3D11UnorderedAccessView* nullUavs[3] = { nullptr, nullptr, nullptr };
    immCtx->CSSetShaderResources(0, 3, nullSrvs);
    immCtx->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);

    const bool doReset = m_forceResetNextFrame || m_resetEachFrame;
    m_forceResetNextFrame = false;

    const float jSign = m_flipJitterSign ? -1.0f : 1.0f;
    const float dispatchJitterX = m_enableJitter ? (jSign * job.jitterX) : 0.0f;
    const float dispatchJitterY = m_enableJitter ? (jSign * job.jitterY) : 0.0f;

    bool ok = false;
    if (backend == core::UpscalerBackend::FSR4) {
        ok = m_fsr4.Dispatch(
            job.renderW, job.renderH,
            job.displayW, job.displayH,
            dispatchJitterX, dispatchJitterY,
            m_lastFrameTimeMs,
            cfg.upscalerSharpness,
            doReset
        );
    } else if (backend == core::UpscalerBackend::DLSS) {
        ok = m_dlss.Evaluate(
            immCtx,
            job.renderW, job.renderH,
            dispatchJitterX, dispatchJitterY,
            m_lastFrameTimeMs,
            cfg.upscalerSharpness,
            doReset
        );
    } else if (backend == core::UpscalerBackend::XeSS) {
        ok = m_xess.Dispatch(
            job.renderW, job.renderH,
            job.displayW, job.displayH,
            dispatchJitterX, dispatchJitterY,
            doReset
        );
    }

    if (ok && m_displayMirrorTex) {
        immCtx->CopyResource(m_displayMirrorTex.Get(), upscaledOutTex);

        // Optional live 4K Split-Screen Compare (Left = FSR 4 / DLSS, Center Red Line, Right = Native Bilinear)
        if (m_splitCompare && m_splitCompareCS && m_displayMirrorUav && m_linearClampSampler) {
            ID3D11SamplerState* prevSamp = nullptr;
            immCtx->CSGetSamplers(0, 1, &prevSamp);
            ID3D11ShaderResourceView* cSrv = colorSrv;
            ID3D11SamplerState* samp = m_linearClampSampler.Get();
            ID3D11UnorderedAccessView* outUav = m_displayMirrorUav.Get();
            immCtx->CSSetShader(m_splitCompareCS.Get(), nullptr, 0);
            immCtx->CSSetShaderResources(0, 1, &cSrv);
            immCtx->CSSetSamplers(0, 1, &samp);
            immCtx->CSSetUnorderedAccessViews(0, 1, &outUav, nullptr);
            immCtx->Dispatch((job.displayW + 15) / 16, (job.displayH + 15) / 16, 1);
            ID3D11ShaderResourceView* nullS = nullptr;
            ID3D11UnorderedAccessView* nullU = nullptr;
            immCtx->CSSetShaderResources(0, 1, &nullS);
            immCtx->CSSetUnorderedAccessViews(0, 1, &nullU, nullptr);
            immCtx->CSSetSamplers(0, 1, &prevSamp);
            if (prevSamp) prevSamp->Release();
        }

        // If CopyResource(BackBuffer, sceneColor) intercepted a 1:1 Native AA frame, mirror RGBA -> BGRA
        if (job.outputNeedsBgraMirror && m_copyToBgraCS && m_displayMirrorRawSrv && m_displayMirrorBgraUav) {
            ID3D11ShaderResourceView* rawSrv = m_displayMirrorRawSrv.Get();
            ID3D11UnorderedAccessView* bgraUav = m_displayMirrorBgraUav.Get();
            immCtx->CSSetShader(m_copyToBgraCS.Get(), nullptr, 0);
            immCtx->CSSetShaderResources(0, 1, &rawSrv);
            immCtx->CSSetUnorderedAccessViews(0, 1, &bgraUav, nullptr);
            immCtx->Dispatch((job.displayW + 15) / 16, (job.displayH + 15) / 16, 1);
            ID3D11ShaderResourceView* nullS = nullptr;
            ID3D11UnorderedAccessView* nullU = nullptr;
            immCtx->CSSetShaderResources(0, 1, &nullS);
            immCtx->CSSetUnorderedAccessViews(0, 1, &nullU, nullptr);
        }
    }

    // Restore D3D11 compute state cleanly
    immCtx->CSSetShader(prevCS, nullptr, 0);
    if (prevCS) {
        immCtx->CSSetConstantBuffers(0, 8, prevCbs);
        immCtx->CSSetShaderResources(0, 16, prevSrvs);
        immCtx->CSSetUnorderedAccessViews(0, 8, prevUavs, nullptr);
        immCtx->CSSetSamplers(0, 4, prevSamps);
        prevCS->Release();
        for (auto* p : prevCbs) if (p) p->Release();
        for (auto* p : prevSrvs) if (p) p->Release();
        for (auto* p : prevUavs) if (p) p->Release();
        for (auto* p : prevSamps) if (p) p->Release();
    } else {
        ID3D11ShaderResourceView* zeroSrvs[16] = {};
        ID3D11UnorderedAccessView* zeroUavs[8] = {};
        immCtx->CSSetShaderResources(0, 16, zeroSrvs);
        immCtx->CSSetUnorderedAccessViews(0, 8, zeroUavs, nullptr);
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_activeThisFrame = ok;
        m_cameraMvActiveThisFrame = useCameraMv;
        m_lastJitterX = dispatchJitterX;
        m_lastJitterY = dispatchJitterY;
        if (ok) {
            const bool needStatusCopy = (m_upscaledFrames <= 2u || m_consecutiveErrors != 0u);
            m_consecutiveErrors = 0;
            m_mirrorHasValidContent = true;
            if (job.outputNeedsBgraMirror) {
                m_bgraMirrorHasValidContent = true;
            }
            m_upscaledFrames++;
            if (needStatusCopy) {
                m_statusText = (backend == core::UpscalerBackend::FSR4) ? m_fsr4.StatusMessage()
                             : (backend == core::UpscalerBackend::XeSS) ? m_xess.StatusMessage()
                             : m_dlss.StatusMessage();
            }
        } else {
            m_consecutiveErrors++;
        }
    }

    return ok;
}

UpscalePipelineStatus P5SUpscalePipeline::GetStatus() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    UpscalePipelineStatus s{};
    s.initialized = m_initialized;
    s.activeThisFrame = m_activeThisFrame;
    s.fsr4DllAvailable = m_fsr4.IsRuntimeLoaded();
    s.dlssSupported = m_dlss.IsReady();
    s.xessDllAvailable = m_xess.IsRuntimeLoaded();
    s.cameraMvActive = m_cameraMvActiveThisFrame;
    s.renderWidth = m_lastRenderW > 0 ? m_lastRenderW : m_sceneDepthW;
    s.renderHeight = m_lastRenderH > 0 ? m_lastRenderH : m_sceneDepthH;
    s.displayWidth = m_displayW;
    s.displayHeight = m_displayH;
    s.upscaledFrames = m_upscaledFrames;
    s.lastJitterX = m_lastJitterX;
    s.lastJitterY = m_lastJitterY;
    s.resetEachFrameWorkaround = m_resetEachFrame;
    s.dlssDrsOverridden = m_dlss.WasDrsOverridden();
    s.dlssDrsOverrideLabel = m_dlss.DrsOverrideLabel();

    const auto backend = core::ConfigManager::Get().upscalerBackend;
    if (backend == core::UpscalerBackend::FSR4) {
        s.activeProvider = m_fsr4.ProviderVersion();
    } else if (backend == core::UpscalerBackend::DLSS) {
        s.activeProvider = m_dlss.IsReady() ? ("NVIDIA DLSS (" + m_dlss.ActivePresetLabel() + ")") : "NVIDIA DLSS (DX11)";
    } else if (backend == core::UpscalerBackend::XeSS) {
        s.activeProvider = m_xess.ProviderVersion();
    } else {
        s.activeProvider = "None";
    }
    if (backend == core::UpscalerBackend::None) {
        s.statusText = (m_displayW > 0 && s.renderWidth > m_displayW) ? "Off (Native SSAA)" : "Off (Native)";
    } else {
        s.statusText = m_statusText;
    }
    return s;
}

} // namespace p5s::upscaler
