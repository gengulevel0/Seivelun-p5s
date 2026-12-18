#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_set>

namespace p5s::hooks {

struct DisplayFeaturesStatus {
    bool supported = false;
    bool customResPatched = false;
    bool fovHookActive = false;
    bool battleUiHookActive = false;
    uint32_t desktopWidth = 0;
    uint32_t desktopHeight = 0;
    uint32_t activeDisplayWidth = 0;
    uint32_t activeDisplayHeight = 0;
    uint32_t patchedCustomWidth = 0;
    uint32_t patchedCustomHeight = 0;
    uint32_t hiddenBattleUiCount = 0;
};

class P5SDisplayFeatures {
public:
    static P5SDisplayFeatures& Get();

    // Called early in ModInitThread (before SwapChain creation) if CustomResolution is enabled.
    void TryApplyStartupCustomResolution();

    // Called from D3D11Hook once game rendering starts (Denuvo unpacked).
    void EnsureRuntimeHooksReady();

    // Called whenever SwapChain dimensions are queried or resized.
    void UpdateDisplayDimensions(uint32_t width, uint32_t height);

    // Apply or restore Custom Resolution table (0x18F7300 / 0x18F7328).
    // Returns true if table updated; live rebuild is attempted when triggerRebuild=true.
    bool ApplyCustomResolution(bool enable, int width, int height, bool triggerRebuild);

    // Toggle Battle UI live (hotkey F11 or UI checkbox).
    void ToggleHideBattleUi();

    // Call whenever any individual Battle HUD checkbox changes so newly unhidden A8h layers restore cleanly.
    void NotifyBattleHudMaskChanged();

    // Subpixel projection-matrix jitter for temporal upscalers (FSR4/DLSS/XeSS):
    // shifts clip-space directly in CView::BuildPerspectiveMatrix (+0xB3F8E0) so G-Buffer,
    // 2nd-pass reflective floors, SSR, decals, and InvViewProj stay 100% aligned with zero flicker.
    void SetProjectionJitter(bool active, float m20Offset, float m21Offset);
    bool IsProjectionJitterSupported() const { return m_fovHookActive; }

    DisplayFeaturesStatus GetStatus() const;
    void Shutdown();

private:
    P5SDisplayFeatures() = default;

    bool VerifySteamV103(uintptr_t& outBase) const;
    bool IsResTableReadable(uintptr_t base) const;
    void RestoreHiddenA8Flags();

    static float* __fastcall DetourBuildPerspective(
        float* outMat,
        float fovY,
        float aspect,
        float nearZ,
        float farZ,
        uint32_t flags,
        float zoomScale);

    static void __fastcall DetourLayoutSubmit(void* layoutSelf);

    mutable bool m_checked = false;
    mutable bool m_supported = false;
    mutable uintptr_t m_gameBase = 0;

    bool m_customResPatched = false;
    bool m_savedOrigTable = false;
    uint32_t m_origWidths[10]{};
    uint32_t m_origHeights[10]{};
    bool m_isResSupportedPatched = false;
    uint32_t m_patchedW = 0;
    uint32_t m_patchedH = 0;

    bool m_runtimeHooksInstalled = false;
    bool m_fovHookActive = false;
    bool m_battleUiHookActive = false;

    std::atomic<uint32_t> m_displayW{1920};
    std::atomic<uint32_t> m_displayH{1080};
    std::atomic<uint32_t> m_hiddenCountLastSec{0};
    std::atomic<bool>     m_projJitterActive{false};
    std::atomic<float>    m_projJitterM20{0.0f};
    std::atomic<float>    m_projJitterM21{0.0f};
    std::atomic<bool>     m_loggedProjJitter{false};

    std::mutex m_a8Mutex;
    std::unordered_set<uintptr_t> m_maskedA8Layouts;
};

} // namespace p5s::hooks
