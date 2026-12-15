#pragma once

#include "core/config.hpp"

#include <d3d11.h>
#include <wrl/client.h>
#include <cstdint>
#include <filesystem>
#include <string>

struct NVSDK_NGX_Handle;
struct NVSDK_NGX_Parameter;

namespace p5s::upscaler {

struct DlssSurfaces {
    ID3D11Texture2D* colorIn = nullptr;
    ID3D11UnorderedAccessView* colorInUav = nullptr;

    ID3D11Texture2D* depthIn = nullptr;
    ID3D11UnorderedAccessView* depthInUav = nullptr;

    ID3D11Texture2D* mvIn = nullptr;
    ID3D11UnorderedAccessView* mvInUav = nullptr;

    ID3D11Texture2D* outputOut = nullptr;
};

// Native DirectX 11 NVIDIA DLSS 4 (NGX SDK v310.9.16) backend.
class DlssDx11Backend {
public:
    DlssDx11Backend() = default;
    ~DlssDx11Backend();

    bool Initialize(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        const std::filesystem::path& moduleDir,
        uint32_t renderWidth,
        uint32_t renderHeight,
        uint32_t displayWidth,
        uint32_t displayHeight,
        core::UpscalerQuality quality,
        core::DlssModelPreset preset
    );
    void Shutdown();

    bool IsReady() const { return m_ready; }
    bool WasDrsOverridden() const { return m_drsOverrideDetected; }
    const std::string& DrsOverrideLabel() const { return m_drsOverrideLabel; }
    const std::string& ActivePresetLabel() const { return m_activePresetLabel; }
    const std::string& StatusMessage() const { return m_statusMessage; }
    DlssSurfaces GetSurfaces() const;

    bool Evaluate(
        ID3D11DeviceContext* context,
        uint32_t renderWidth,
        uint32_t renderHeight,
        float jitterX,
        float jitterY,
        float frameTimeDeltaMs,
        float sharpness,
        bool resetHistory
    );

private:
    bool CreateWorkTextures(ID3D11Device* device, uint32_t renderW, uint32_t renderH, uint32_t displayW, uint32_t displayH);

    ID3D11Device* m_device = nullptr;
    NVSDK_NGX_Parameter* m_ngxParams = nullptr;
    NVSDK_NGX_Handle* m_dlssFeature = nullptr;
    bool m_ngxInitialized = false;
    bool m_ready = false;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_colorIn;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_colorInUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_depthIn;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_depthInUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_mvIn;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> m_mvInUav;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_outputOut;

    uint32_t m_allocRenderW = 0;
    uint32_t m_allocRenderH = 0;
    uint32_t m_allocDisplayW = 0;
    uint32_t m_allocDisplayH = 0;
    core::UpscalerQuality m_allocQuality = core::UpscalerQuality::Quality;
    core::DlssModelPreset m_allocPreset = core::DlssModelPreset::Auto;

    bool m_isLegacyRtx = false;
    bool m_drsOverrideDetected = false;
    std::string m_drsOverrideLabel;
    std::string m_activePresetLabel = "Auto";
    std::string m_statusMessage = "Idle";
};

} // namespace p5s::upscaler
