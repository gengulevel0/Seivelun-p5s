#include "hooks/p5s_render_scale.hpp"
#include "core/logger.hpp"
#include "core/memory.hpp"
#include "upscaler/p5s_upscale_pipeline.hpp"

#include <Windows.h>
#include <algorithm>
#include <cstdio>

namespace p5s::hooks {

namespace {

constexpr uint32_t kSteamV103TimeDateStamp = 0x6152B712u;

// Verified Steam v1.03 game.exe RVAs:
constexpr uintptr_t kRvaRenderScaleTenths = 0x2276DB0u; // uint32_t (5..20 -> 0.5x..2.0x)
constexpr uintptr_t kRvaRenderSystem      = 0x2490C10u; // g_RenderSystem static singleton (0x1404C1914)
constexpr uintptr_t kRvaRenderConfig      = 0x2498F50u; // g_RenderConfig static singleton (0x1405BA2D0)
constexpr uintptr_t kRvaMenuVpScaleLoad   = 0x5BC7F7u;  // movss xmm1, [rbx+0x1B8] -> Menu/Secondary 3D viewport scale
constexpr uintptr_t kRvaFloatOneConst     = 0x18F5A40u; // 1.0f constant in .data2 (used by next instruction minss)

constexpr uint8_t kMenuVpScaleOrig[8]     = { 0xF3, 0x0F, 0x10, 0x8B, 0xB8, 0x01, 0x00, 0x00 };
constexpr uint8_t kMenuVpScaleOne[8]      = { 0xF3, 0x0F, 0x10, 0x0D, 0x41, 0x92, 0x33, 0x01 }; // movss xmm1, [0x1418F5A40]

// Steam v1.03 live graphics getters (0 = ON, 1 = OFF):
constexpr uintptr_t kRvaGetAntiAliasing   = 0xBDC50u; // mov eax, [0x142276DC8]; ret
constexpr uintptr_t kRvaGetMotionBlur     = 0xBDCE0u; // mov eax, [0x142276DD4]; ret
constexpr uint8_t kOrigGetAntiAliasing[7] = { 0x8B, 0x05, 0x72, 0x91, 0x1B, 0x02, 0xC3 };
constexpr uint8_t kOrigGetMotionBlur[7]   = { 0x8B, 0x05, 0xEE, 0x90, 0x1B, 0x02, 0xC3 };
constexpr uint8_t kPatchReturnOff[7]      = { 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3, 0x90 }; // mov eax, 1 (OFF); ret; nop

constexpr uintptr_t kOffConfigScaleX      = 0x1B4u;     // float RenderScaleX (read at 0x1405C032D)
constexpr uintptr_t kOffConfigScaleY      = 0x1B8u;     // float RenderScaleY (read at 0x1405BC7F7)

constexpr uintptr_t kOffSysDirtyFlag      = 0x2C5u;     // uint8_t  dirty flag (set at 0x1407B31C6)
constexpr uintptr_t kOffSysDevWrapper     = 0x308u;     // void*    RenderDeviceWrapper*
constexpr uintptr_t kOffSysApplyScaleFlag = 0x7F4u;     // uint32_t bit 0 triggers 0x1404C3190 next frame
constexpr uintptr_t kOffWrapperDevice     = 0x50u;      // void*    RenderDevice*
constexpr uintptr_t kOffDeviceRebuildMask = 0x2190u;    // volatile LONG bit 31 triggers 0x1400C28E0 + 0x1404C3190

} // namespace

P5SRenderScaleController& P5SRenderScaleController::Get() {
    static P5SRenderScaleController instance;
    return instance;
}

bool P5SRenderScaleController::VerifySteamV103(uintptr_t& outBase) const {
    if (!m_checked) {
        m_checked = true;
        HMODULE hExe = GetModuleHandleW(nullptr);
        if (hExe) {
            const auto base = reinterpret_cast<uintptr_t>(hExe);
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos && dos->e_magic == IMAGE_DOS_SIGNATURE) {
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
                if (nt && nt->Signature == IMAGE_NT_SIGNATURE &&
                    nt->FileHeader.TimeDateStamp == kSteamV103TimeDateStamp) {
                    m_gameBase = base;
                    m_supported = true;
                }
            }
        }
    }
    outBase = m_gameBase;
    return m_supported;
}

bool P5SRenderScaleController::IsSupported() const {
    uintptr_t base = 0;
    return VerifySteamV103(base);
}

RenderScaleState P5SRenderScaleController::ReadLiveState() const {
    RenderScaleState s{};
    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        return s;
    }

    s.supported = true;
    uint32_t tenths = 10;
    float sx = 1.0f;
    float sy = 1.0f;
    if (core::memory::SafeReadBytes(base + kRvaRenderScaleTenths, reinterpret_cast<uint8_t*>(&tenths), sizeof(tenths))) {
        s.savedTenths = tenths;
    }
    if (core::memory::SafeReadBytes(base + kRvaRenderConfig + kOffConfigScaleX, reinterpret_cast<uint8_t*>(&sx), sizeof(sx))) {
        s.activeScaleX = sx;
    }
    if (core::memory::SafeReadBytes(base + kRvaRenderConfig + kOffConfigScaleY, reinterpret_cast<uint8_t*>(&sy), sizeof(sy))) {
        s.activeScaleY = sy;
    }
    s.fullResMenu3D = m_fullResMenu3DActive;
    return s;
}

bool P5SRenderScaleController::SetFullResMenu3DEnabled(bool enable) {
    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        return false;
    }
    if (enable == m_fullResMenu3DActive) {
        return true;
    }

    const uintptr_t site = base + kRvaMenuVpScaleLoad;
    uint8_t cur[8] = {};
    if (!core::memory::SafeReadBytes(site, cur, sizeof(cur))) {
        return false;
    }

    if (enable) {
        float constOne = 0.0f;
        if (!core::memory::SafeReadBytes(base + kRvaFloatOneConst, reinterpret_cast<uint8_t*>(&constOne), sizeof(constOne)) ||
            constOne != 1.0f) {
            core::LogWarn("[RenderScale] Float 1.0f constant mismatch at +0x18F5A40 (got %.3f), skipping Menu 3D patch.", constOne);
            return false;
        }
        if (std::memcmp(cur, kMenuVpScaleOrig, sizeof(cur)) != 0 &&
            std::memcmp(cur, kMenuVpScaleOne, sizeof(cur)) != 0) {
            core::LogWarn("[RenderScale] Menu 3D viewport scale site +0x5BC7F7 signature mismatch.");
            return false;
        }
        if (!core::memory::SafeWriteBytes(site, kMenuVpScaleOne, sizeof(kMenuVpScaleOne))) {
            return false;
        }
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(site), sizeof(kMenuVpScaleOne));
        const float one = 1.0f;
        core::memory::SafeWriteBytes(base + kRvaRenderConfig + kOffConfigScaleY, reinterpret_cast<const uint8_t*>(&one), sizeof(one));
        m_fullResMenu3DActive = true;
        core::LogInfo("[RenderScale] Enabled Full-Res Menu 3D viewport (+0x5BC7F7 -> 1.0f); 3D menu models now render at 100%% native resolution.");
        return true;
    } else {
        if (std::memcmp(cur, kMenuVpScaleOne, sizeof(cur)) == 0) {
            core::memory::SafeWriteBytes(site, kMenuVpScaleOrig, sizeof(kMenuVpScaleOrig));
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(site), sizeof(kMenuVpScaleOrig));
        }
        float sx = 1.0f;
        if (core::memory::SafeReadBytes(base + kRvaRenderConfig + kOffConfigScaleX, reinterpret_cast<uint8_t*>(&sx), sizeof(sx))) {
            core::memory::SafeWriteBytes(base + kRvaRenderConfig + kOffConfigScaleY, reinterpret_cast<const uint8_t*>(&sx), sizeof(sx));
        }
        m_fullResMenu3DActive = false;
        core::LogInfo("[RenderScale] Restored default Menu 3D viewport scale (+0x5BC7F7).");
        return true;
    }
}

bool P5SRenderScaleController::SetForceDisableAaAndMotionBlur(bool enable) {
    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        return false;
    }
    if (enable == m_forceDisableAaMbActive) {
        return true;
    }

    const uintptr_t aaSite = base + kRvaGetAntiAliasing;
    const uintptr_t mbSite = base + kRvaGetMotionBlur;
    uint8_t curAa[7]{}, curMb[7]{};
    if (!core::memory::SafeReadBytes(aaSite, curAa, sizeof(curAa)) ||
        !core::memory::SafeReadBytes(mbSite, curMb, sizeof(curMb))) {
        return false;
    }

    if (enable) {
        const bool aaMatch = (std::memcmp(curAa, kOrigGetAntiAliasing, sizeof(curAa)) == 0 ||
                              std::memcmp(curAa, kPatchReturnOff, sizeof(curAa)) == 0);
        const bool mbMatch = (std::memcmp(curMb, kOrigGetMotionBlur, sizeof(curMb)) == 0 ||
                              std::memcmp(curMb, kPatchReturnOff, sizeof(curMb)) == 0);
        if (!aaMatch || !mbMatch) {
            core::LogWarn("[RenderScale] AA/MotionBlur getter signature mismatch; skipping force-disable patch.");
            return false;
        }
        core::memory::SafeWriteBytes(aaSite, kPatchReturnOff, sizeof(kPatchReturnOff));
        core::memory::SafeWriteBytes(mbSite, kPatchReturnOff, sizeof(kPatchReturnOff));
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(aaSite), sizeof(kPatchReturnOff));
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(mbSite), sizeof(kPatchReturnOff));
        m_forceDisableAaMbActive = true;
        core::LogInfo("[RenderScale] Forced in-game Anti-Aliasing (FXAA) & Motion Blur OFF (+0xBDC50 / +0xBDCE0 -> 1).");
        return true;
    } else {
        if (std::memcmp(curAa, kPatchReturnOff, sizeof(curAa)) == 0) {
            core::memory::SafeWriteBytes(aaSite, kOrigGetAntiAliasing, sizeof(kOrigGetAntiAliasing));
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(aaSite), sizeof(kOrigGetAntiAliasing));
        }
        if (std::memcmp(curMb, kPatchReturnOff, sizeof(curMb)) == 0) {
            core::memory::SafeWriteBytes(mbSite, kOrigGetMotionBlur, sizeof(kOrigGetMotionBlur));
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(mbSite), sizeof(kOrigGetMotionBlur));
        }
        m_forceDisableAaMbActive = false;
        core::LogInfo("[RenderScale] Restored in-game Anti-Aliasing & Motion Blur settings.");
        return true;
    }
}

void P5SRenderScaleController::Shutdown() {
    if (m_forceDisableAaMbActive) {
        SetForceDisableAaAndMotionBlur(false);
    }
    if (m_fullResMenu3DActive) {
        SetFullResMenu3DEnabled(false);
    }
}

uint32_t P5SRenderScaleController::TenthsForQualityPreset(core::UpscalerQuality quality, uint32_t /*displayW*/, uint32_t /*displayH*/) {
    switch (quality) {
        case core::UpscalerQuality::SuperSample20: return 20u; // 2.0x SSAA + Native AA / DLAA
        case core::UpscalerQuality::SuperSample15: return 15u; // 1.5x SSAA + Native AA / DLAA
        case core::UpscalerQuality::NativeAA:      return 10u; // 1.0x Native AA / DLAA
        case core::UpscalerQuality::UltraQuality:  return 8u;  // 0.8x Ultra Quality
        case core::UpscalerQuality::Quality:       return 7u;  // 0.7x Quality
        case core::UpscalerQuality::Balanced:      return 6u;  // 0.6x Balanced
        case core::UpscalerQuality::Performance:   return 5u;  // 0.5x Performance
        default:                                   return 7u;
    }
}

core::UpscalerQuality P5SRenderScaleController::QualityFromTenths(uint32_t tenths) {
    if (tenths >= 18u) return core::UpscalerQuality::SuperSample20;
    if (tenths >= 13u) return core::UpscalerQuality::SuperSample15;
    if (tenths >= 9u)  return core::UpscalerQuality::NativeAA;
    if (tenths == 8u)  return core::UpscalerQuality::UltraQuality;
    if (tenths == 7u)  return core::UpscalerQuality::Quality;
    if (tenths == 6u)  return core::UpscalerQuality::Balanced;
    return core::UpscalerQuality::Performance;
}

core::UpscalerQuality P5SRenderScaleController::RecommendedQualityForDisplay(uint32_t /*displayW*/, uint32_t displayH) {
    if (displayH >= 1800u) return core::UpscalerQuality::Quality;      // 4K (2160p): 0.7x (2688x1512 -> 4K)
    if (displayH >= 1300u) return core::UpscalerQuality::UltraQuality; // 1440p: 0.8x (2048x1152 -> 1440p)
    return core::UpscalerQuality::NativeAA;                            // 1080p & below: 1.0x Native AA / DLAA
}

void P5SRenderScaleController::ComputeRenderDims(uint32_t displayW, uint32_t displayH, uint32_t tenths, uint32_t& outW, uint32_t& outH) {
    if (displayW == 0 || displayH == 0) {
        displayW = 1920;
        displayH = 1080;
    }
    auto alignEven = [](uint32_t v) -> uint32_t { return std::max<uint32_t>(2u, (v + 1u) & ~1u); };
    outW = alignEven((displayW * tenths + 5u) / 10u);
    outH = alignEven((displayH * tenths + 5u) / 10u);
}

std::string P5SRenderScaleController::FormatPresetLabel(
    core::UpscalerQuality quality,
    uint32_t displayW,
    uint32_t displayH,
    core::UpscalerBackend backend) {
    const uint32_t tenths = TenthsForQualityPreset(quality, displayW, displayH);
    uint32_t rw = 0, rh = 0;
    ComputeRenderDims(displayW, displayH, tenths, rw, rh);

    const bool isDlaa = (backend == core::UpscalerBackend::DLSS);
    const char* aaTag = isDlaa ? "DLAA" : "Native AA";
    const char* name = "Quality";
    switch (quality) {
        case core::UpscalerQuality::SuperSample20: name = isDlaa ? "超采样 DLAA 2.0x" : "超采样 Native AA 2.0x"; break;
        case core::UpscalerQuality::SuperSample15: name = isDlaa ? "超采样 DLAA 1.5x" : "超采样 Native AA 1.5x"; break;
        case core::UpscalerQuality::NativeAA:      name = isDlaa ? "原生 DLAA 1.0x" : "原生 Native AA 1.0x";     break;
        case core::UpscalerQuality::UltraQuality:  name = "超高质量 Ultra 0.8x"; break;
        case core::UpscalerQuality::Quality:       name = "质量 Quality 0.7x";   break;
        case core::UpscalerQuality::Balanced:      name = "平衡 Balanced 0.6x";  break;
        case core::UpscalerQuality::Performance:   name = "性能 Perf 0.5x";      break;
    }
    (void)aaTag;

    char buf[128];
    if (displayW > 0 && displayH > 0) {
        std::snprintf(buf, sizeof(buf), "%s (%ux%u)", name, rw, rh);
    } else {
        std::snprintf(buf, sizeof(buf), "%s", name);
    }
    return buf;
}

bool P5SRenderScaleController::ApplyHotSwitch(uint32_t tenths, bool triggerFullRtRebuild) {
    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        m_lastStatus = "Unsupported game.exe build";
        return false;
    }

    tenths = std::clamp<uint32_t>(tenths, 5u, 20u);
    const float scaleFloat = static_cast<float>(tenths) / 10.0f;

    // 1. Update game's saved RenderScale tenths (uint32_t 5..20)
    const bool okTenths = core::memory::SafeWriteBytes(
        base + kRvaRenderScaleTenths,
        reinterpret_cast<const uint8_t*>(&tenths),
        sizeof(tenths)
    );

    // 2. Update g_RenderConfig->RenderScaleX (Main 3D RT) and Y (Menu 3D VP = 1.0f if FullResMenu3D is active)
    const bool okScaleX = core::memory::SafeWriteBytes(
        base + kRvaRenderConfig + kOffConfigScaleX,
        reinterpret_cast<const uint8_t*>(&scaleFloat),
        sizeof(scaleFloat)
    );
    const float menuScale = m_fullResMenu3DActive ? 1.0f : scaleFloat;
    const bool okScaleY = core::memory::SafeWriteBytes(
        base + kRvaRenderConfig + kOffConfigScaleY,
        reinterpret_cast<const uint8_t*>(&menuScale),
        sizeof(menuScale)
    );

    if (!okTenths || !okScaleX || !okScaleY) {
        m_lastStatus = "Memory write failed";
        core::LogError("[RenderScale] Failed writing RenderScale %.1fx (tenths=%u)", scaleFloat, tenths);
        return false;
    }

    // 3. Arm P5S's render-thread apply flag ([g_RenderSystem + 0x7F4] |= 1 -> 0x1404C3190)
    const uintptr_t renderSystem = base + kRvaRenderSystem;
    uint32_t applyFlag = 0;
    if (core::memory::SafeReadBytes(renderSystem + kOffSysApplyScaleFlag, reinterpret_cast<uint8_t*>(&applyFlag), sizeof(applyFlag))) {
        applyFlag |= 1u;
        core::memory::SafeWriteBytes(renderSystem + kOffSysApplyScaleFlag, reinterpret_cast<const uint8_t*>(&applyFlag), sizeof(applyFlag));
    }

    // 4. Trigger P5S's native render-thread RenderTarget rebuild (identical to 0x1407B31C1 -> 0x1405B7AA0)
    bool triggeredRebuild = false;
    if (triggerFullRtRebuild) {
        uintptr_t devWrapper = 0;
        if (core::memory::SafeReadBytes(renderSystem + kOffSysDevWrapper, reinterpret_cast<uint8_t*>(&devWrapper), sizeof(devWrapper)) &&
            devWrapper > 0x10000u) {
            uintptr_t renderDevice = 0;
            if (core::memory::SafeReadBytes(devWrapper + kOffWrapperDevice, reinterpret_cast<uint8_t*>(&renderDevice), sizeof(renderDevice)) &&
                renderDevice > 0x10000u) {
                const uint8_t dirty = 1;
                core::memory::SafeWriteBytes(renderSystem + kOffSysDirtyFlag, &dirty, sizeof(dirty));
                auto* rebuildMaskPtr = reinterpret_cast<volatile LONG*>(renderDevice + kOffDeviceRebuildMask);
                InterlockedOr(rebuildMaskPtr, static_cast<LONG>(0x80000000u));
                triggeredRebuild = true;
            }
        }
    }

    // 5. Notify upscale pipeline so next frame cleanly re-captures the new 3D resolution & resets temporal history
    upscaler::P5SUpscalePipeline::Get().OnRenderScaleHotSwitched();

    char buf[128];
    std::snprintf(
        buf, sizeof(buf),
        "Hot-switched -> %.1fx (%s)",
        scaleFloat,
        triggeredRebuild ? "RT Rebuild Triggered" : "Config Refresh Only"
    );
    m_lastStatus = buf;
    core::LogInfo(
        "[RenderScale] Applied live hot-switch -> %.1fx (tenths=%u, fullRebuild=%s, rebuildBitSet=%s)",
        scaleFloat, tenths,
        triggerFullRtRebuild ? "Yes" : "No",
        triggeredRebuild ? "Yes" : "No"
    );
    return true;
}

} // namespace p5s::hooks
