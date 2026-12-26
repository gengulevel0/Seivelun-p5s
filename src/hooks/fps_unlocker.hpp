#pragma once

#include "core/memory.hpp"

#include <windows.h>
#include <d3d11.h>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace p5s::hooks {

struct FrameStats {
    float currentFps = 0.0f;
    float avgFps = 0.0f;
    float onePercentLowFps = 0.0f;
    float currentFrameTimeMs = 0.0f;
    float minFrameTimeMs = 0.0f;
    float maxFrameTimeMs = 0.0f;
    uint64_t frameCount = 0;

    static constexpr size_t kHistorySize = 180;
    std::array<float, kHistorySize> frameTimeHistory{};
    size_t historyIndex = 0;
};

struct DiagnosticScanReport {
    bool completed = false;
    core::ModuleInfo moduleInfo{};
    std::vector<core::SectionInfo> sections;
    std::vector<uintptr_t> float60Rvas;
    std::vector<uintptr_t> floatInv60Rvas;
    std::vector<uintptr_t> float1666Rvas;
};

class FpsUnlocker {
public:
    static FpsUnlocker& Get();

    void Initialize();
    void Shutdown();

    // Called inside IDXGISwapChain::Present immediately before calling real Present
    // Performs RTSS-grade Front-Edge Sync (Flush -> High-Res WaitableTimer -> QPC Spin-Wait)
    void OnBeforePresent(
        ID3D11Device* device,
        ID3D11DeviceContext* context,
        UINT& syncInterval,
        UINT& presentFlags,
        bool tearingSupported
    );

    // Called immediately after real Present returns (stats & watchdog)
    void OnAfterPresent();

    // Hotkey polling (called from Present/WndProc)
    void HandleKeyDown(int vkCode);

    // Runtime controls
    void EnsureHighFpsEngineReady();
    void SetTargetFps(int fps);
    int GetEffectiveTargetFps() const;
    bool IsHighFpsActive() const { return m_highFpsActive; }
    void ToggleHighFps();
    void CyclePreset();
    void ResetFrameStatsHistory();

    // P5S DX11 hybrid CPU micro-stutter affinity refresh
    void ApplyCpuAffinityFix();

    // Custom memory patch engine (for verified game.exe timestep/cap RVAs)
    void ApplyConfiguredPatches();
    void RevertAllPatches();
    size_t GetActivePatchCount() const;

    // Runtime diagnostic scanner to help locate P5S Steam v1.03 addresses safely
    void RunDiagnosticScan();
    const DiagnosticScanReport& GetDiagnosticReport() const { return m_diagReport; }

    const FrameStats& GetStats() const { return m_stats; }

private:
    FpsUnlocker() = default;

    void WaitForNextFrame(int targetFps);
    void SyncDxgiFrameLatency(ID3D11Device* device, bool lowLatency);
    void RecordFrontEdgeSample(int64_t nowQpc);
    void EnableRenderThreadMmcss();
    void DisableRenderThreadMmcss();

    bool m_initialized = false;
    bool m_timerPeriodSet = false;
    bool m_ntTimerResSet = false;
    bool m_renderThreadBoosted = false;
    bool m_highFpsActive = true;
    int m_presetIndex = 3; // 60, 90, 120, 150, 180, 240
    int m_appliedMaxLatency = -1;
    HANDLE m_hiResTimer = nullptr;
    HMODULE m_avrtModule = nullptr;
    HANDLE m_mmcssHandle = nullptr;

    int64_t m_qpcFreq = 0;
    int64_t m_lastFrameQpc = 0;
    int64_t m_presentEnterQpc = 0;
    double m_nextDeadlineQpc = 0.0;
    float m_lastPresentCallMs = 0.0f;
    uint32_t m_statsSortCounter = 0;

    int64_t m_lastHitchLogQpc = 0;
    uint32_t m_hitchLogCount = 0;
    uint64_t m_lastHitchTexSwaps = 0;
    uint64_t m_lastHitchCacheHits = 0;

    FrameStats m_stats{};
    DiagnosticScanReport m_diagReport{};
    std::vector<core::ScopedMemoryPatch> m_activePatches;
};

} // namespace p5s::hooks
