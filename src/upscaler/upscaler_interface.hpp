#pragma once

#include "core/config.hpp"

#include <d3d11.h>
#include <cstdint>

namespace p5s::upscaler {

struct UpscaleInitParams {
    ID3D11Device* d3d11Device = nullptr;
    ID3D11DeviceContext* d3d11Context = nullptr;
    uint32_t renderWidth = 0;
    uint32_t renderHeight = 0;
    uint32_t displayWidth = 0;
    uint32_t displayHeight = 0;
    core::UpscalerQuality quality = core::UpscalerQuality::Quality;
    bool enableHdr = false;
    bool depthInverted = true;
    bool motionVectorsJittered = false;
};

struct UpscaleDispatchParams {
    ID3D11Texture2D* colorInput = nullptr;         // Low-res scene color (before UI pass)
    ID3D11Texture2D* depthInput = nullptr;         // Scene depth buffer
    ID3D11Texture2D* motionVectorsInput = nullptr; // Reconstructed camera/object motion vectors
    ID3D11Texture2D* colorOutput = nullptr;        // Full-res upscaled output

    float jitterOffsetX = 0.0f;
    float jitterOffsetY = 0.0f;
    float motionVectorScaleX = 1.0f;
    float motionVectorScaleY = 1.0f;
    float frameTimeDeltaMs = 16.6667f;
    float sharpness = 0.25f;
    bool resetHistory = false;
};

// Abstract backend implemented in Phase 3 by:
// - DlssDx11Backend  (Native DX11 via NVIDIA NGX / Streamline)
// - Fsr4Dx12InteropBackend (DX11 <-> DX12 Shared Resource + Fence bridge via AMD FidelityFX SDK 2.x)
class IUpscalerBackend {
public:
    virtual ~IUpscalerBackend() = default;

    virtual const char* Name() const = 0;
    virtual core::UpscalerBackend Type() const = 0;
    virtual bool IsSupportedOnCurrentHardware() const = 0;

    virtual bool Initialize(const UpscaleInitParams& params) = 0;
    virtual void Shutdown() = 0;
    virtual bool Evaluate(const UpscaleDispatchParams& params) = 0;
};

} // namespace p5s::upscaler
