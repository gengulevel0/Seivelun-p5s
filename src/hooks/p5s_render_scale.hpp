#pragma once

#include "core/config.hpp"

#include <cstdint>
#include <string>

namespace p5s::hooks {

struct RenderScaleState {
    bool supported = false;
    uint32_t savedTenths = 10; // game.exe + 0x2276DB0 (5..20 -> 0.5x..2.0x)
    float activeScaleX = 1.0f; // g_RenderConfig + 0x1B4 (Main 3D Scene RT scale)
    float activeScaleY = 1.0f; // g_RenderConfig + 0x1B8 (Menu/Secondary 3D VP scale)
    bool fullResMenu3D = false;
};

// Live in-game Render Scale hot-switcher & Full-Res Menu 3D controller for Persona 5 Strikers (Steam v1.03).
// Triggers P5S's own render-thread RenderTarget rebuild & RenderConfig refresh
// without requiring a game restart or scene reload.
class P5SRenderScaleController {
public:
    static P5SRenderScaleController& Get();

    bool IsSupported() const;
    RenderScaleState ReadLiveState() const;

    // Keeps Menu 3D models (Joker / Persona / Equip / Futaba previews) at 100% native output resolution
    // even when Main 3D gameplay uses 0.5x..0.8x for FSR 4 / DLSS (patches +0x5BC7F7 -> 1.0f).
    bool SetFullResMenu3DEnabled(bool enable);
    bool IsFullResMenu3DActive() const { return m_fullResMenu3DActive; }

    // Forces in-game Anti-Aliasing (FXAA, +0xBDC50) & Motion Blur (+0xBDCE0) OFF live in real time
    // without touching saved game config files (Steam v1.03 enum: 0=ON, 1=OFF).
    bool SetForceDisableAaAndMotionBlur(bool enable);
    bool IsForceDisableAaAndMotionBlurActive() const { return m_forceDisableAaMbActive; }
    void Shutdown();

    // Hot-switches P5S's internal 3D Render Scale to `tenths / 10.0f` (clamped 5..20).
    // When `triggerFullRtRebuild` is true, sets P5S's native render-thread rebuild bit
    // (same path as Graphics Settings apply at 0x1407B31C1 -> 0x1405B7AA0 -> 0x1405C1861).
    bool ApplyHotSwitch(uint32_t tenths, bool triggerFullRtRebuild = true);

    static uint32_t TenthsForQualityPreset(core::UpscalerQuality quality, uint32_t displayW = 0, uint32_t displayH = 0);
    static core::UpscalerQuality QualityFromTenths(uint32_t tenths);
    static core::UpscalerQuality RecommendedQualityForDisplay(uint32_t displayW, uint32_t displayH);
    static void ComputeRenderDims(uint32_t displayW, uint32_t displayH, uint32_t tenths, uint32_t& outW, uint32_t& outH);
    static std::string FormatPresetLabel(core::UpscalerQuality quality, uint32_t displayW, uint32_t displayH, core::UpscalerBackend backend);

    const std::string& LastStatus() const { return m_lastStatus; }

private:
    bool VerifySteamV103(uintptr_t& outBase) const;

    mutable bool m_checked = false;
    mutable bool m_supported = false;
    mutable uintptr_t m_gameBase = 0;
    bool m_fullResMenu3DActive = false;
    bool m_forceDisableAaMbActive = false;
    std::string m_lastStatus = "Ready";
};

} // namespace p5s::hooks
