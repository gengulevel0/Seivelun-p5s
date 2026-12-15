#pragma once

#include "upscaler/upscaler_interface.hpp"

#include <algorithm>
#include <cmath>
#include <memory>

namespace p5s::upscaler {

struct RenderResolution {
    uint32_t width = 0;
    uint32_t height = 0;
    float scaleFactor = 1.0f;
};

class UpscalerManager {
public:
    static UpscalerManager& Get() {
        static UpscalerManager instance;
        return instance;
    }

    static RenderResolution ComputeRenderResolution(
        uint32_t displayW,
        uint32_t displayH,
        core::UpscalerQuality quality) {
        float scale = 1.0f;
        switch (quality) {
            case core::UpscalerQuality::SuperSample20: scale = 2.0f; break;
            case core::UpscalerQuality::SuperSample15: scale = 1.5f; break;
            case core::UpscalerQuality::NativeAA:      scale = 1.0f; break;
            case core::UpscalerQuality::UltraQuality:  scale = 0.8f; break;
            case core::UpscalerQuality::Quality:       scale = 0.7f; break;
            case core::UpscalerQuality::Balanced:      scale = 0.6f; break;
            case core::UpscalerQuality::Performance:   scale = 0.5f; break;
        }
        auto alignEven = [](uint32_t v) -> uint32_t { return std::max<uint32_t>(2, (v + 1u) & ~1u); };
        return RenderResolution{
            alignEven(static_cast<uint32_t>(std::round(static_cast<float>(displayW) * scale))),
            alignEven(static_cast<uint32_t>(std::round(static_cast<float>(displayH) * scale))),
            scale
        };
    }

    bool IsBackendReady() const { return m_activeBackend != nullptr; }
    const char* ActiveBackendName() const { return m_activeBackend ? m_activeBackend->Name() : "None (Phase 2/3)"; }

    void Shutdown() {
        if (m_activeBackend) {
            m_activeBackend->Shutdown();
            m_activeBackend.reset();
        }
    }

private:
    UpscalerManager() = default;
    std::unique_ptr<IUpscalerBackend> m_activeBackend;
};

} // namespace p5s::upscaler
