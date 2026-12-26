#include "hooks/fps_unlocker.hpp"
#include "hooks/p5s_highfps_engine.hpp"
#include "mods/texture_override.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"

#include <windows.h>
#include <dxgi1_5.h>
#include <mmsystem.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace p5s::hooks {

namespace {
// Verified zero-VFX-drop presets (used by F9 quick-cycle) + experimental refresh-rate presets
constexpr int kPresets[] = { 60, 90, 120, 180, 240 };
constexpr int kAllValidPresets[] = { 60, 72, 90, 120, 144, 150, 165, 180, 240 };

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
constexpr DWORD kCreateWaitableTimerHighRes = 0x00000002;
#else
constexpr DWORD kCreateWaitableTimerHighRes = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif

using FnNtSetTimerResolution = LONG(NTAPI*)(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);
using FnAvSetMmThreadCharacteristicsW = HANDLE(WINAPI*)(LPCWSTR TaskName, LPDWORD TaskIndex);
using FnAvSetMmThreadPriority = BOOL(WINAPI*)(HANDLE AvrtHandle, int Priority);
using FnAvRevertMmThreadCharacteristics = BOOL(WINAPI*)(HANDLE AvrtHandle);
constexpr int kAvrtPriorityHigh = 1; // AVRT_PRIORITY_HIGH

bool SetKernelTimerResolution500Us(bool enable, ULONG* outActual = nullptr) {
    HMODULE hNt = GetModuleHandleW(L"ntdll.dll");
    if (!hNt) return false;
    auto fn = reinterpret_cast<FnNtSetTimerResolution>(GetProcAddress(hNt, "NtSetTimerResolution"));
    if (!fn) return false;
    ULONG actual = 0;
    const LONG status = fn(5000u, enable ? TRUE : FALSE, &actual); // 5000 * 100ns = 0.5 ms
    if (outActual) *outActual = actual;
    return status == 0;
}

int SnapToValidPreset(int fps) {
    if (fps <= 0) {
        return 120;
    }
    int best = kAllValidPresets[0];
    int bestDist = std::abs(fps - best);
    for (int p : kAllValidPresets) {
        const int d = std::abs(fps - p);
        if (d < bestDist) {
            bestDist = d;
            best = p;
        }
    }
    return best;
}
}

FpsUnlocker& FpsUnlocker::Get() {
    static FpsUnlocker instance;
    return instance;
}

void FpsUnlocker::Initialize() {
    if (m_initialized) {
        return;
    }

    LARGE_INTEGER freq = {};
    QueryPerformanceFrequency(&freq);
    m_qpcFreq = freq.QuadPart;

    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    m_lastFrameQpc = now.QuadPart;
    m_nextDeadlineQpc = 0.0;

    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        m_timerPeriodSet = true;
    }

    ULONG actualNtRes = 0;
    if (SetKernelTimerResolution500Us(true, &actualNtRes)) {
        m_ntTimerResSet = true;
    }

    m_hiResTimer = CreateWaitableTimerExW(nullptr, nullptr, kCreateWaitableTimerHighRes, TIMER_ALL_ACCESS);
    if (!m_hiResTimer) {
        m_hiResTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    auto& cfg = core::ConfigManager::Get();
    cfg.targetFps = SnapToValidPreset(cfg.targetFps);
    m_highFpsActive = cfg.fpsEnabled && (cfg.targetFps > 60);
    for (int i = 0; i < static_cast<int>(std::size(kPresets)); ++i) {
        if (kPresets[i] == cfg.targetFps) {
            m_presetIndex = i;
            break;
        }
    }

    if (cfg.applyCpuAffinityFix) {
        ApplyCpuAffinityFix();
    }

    if (cfg.enableCustomPatches) {
        ApplyConfiguredPatches();
    }

    m_initialized = true;
    core::LogInfo(
        "[FpsUnlocker] Initialized (Enabled=%s, TargetFPS=%d, ForceDisableVSync=%s, FlatLinePacer=%s, HiResTimer=%s, NtTimerRes=%.2fms)",
        cfg.fpsEnabled ? "true" : "false",
        cfg.targetFps,
        cfg.forceDisableVsync ? "true" : "false",
        cfg.useHighPrecisionLimiter ? "true" : "false",
        m_hiResTimer ? "OK" : "Fallback",
        static_cast<double>(actualNtRes) / 10000.0
    );
}

void FpsUnlocker::Shutdown() {
    P5SHighFpsEngine::Get().Shutdown();
    RevertAllPatches();
    if (m_hiResTimer) {
        CloseHandle(m_hiResTimer);
        m_hiResTimer = nullptr;
    }
    if (m_ntTimerResSet) {
        SetKernelTimerResolution500Us(false);
        m_ntTimerResSet = false;
    }
    if (m_timerPeriodSet) {
        timeEndPeriod(1);
        m_timerPeriodSet = false;
    }
    DisableRenderThreadMmcss();
    m_appliedMaxLatency = -1;
    m_renderThreadBoosted = false;
    m_initialized = false;
}

void FpsUnlocker::EnableRenderThreadMmcss() {
    if (m_mmcssHandle) {
        return;
    }
    if (!m_avrtModule) {
        m_avrtModule = LoadLibraryW(L"avrt.dll");
    }
    if (!m_avrtModule) {
        return;
    }
    auto fnSetChar = reinterpret_cast<FnAvSetMmThreadCharacteristicsW>(
        GetProcAddress(m_avrtModule, "AvSetMmThreadCharacteristicsW"));
    auto fnSetPrio = reinterpret_cast<FnAvSetMmThreadPriority>(
        GetProcAddress(m_avrtModule, "AvSetMmThreadPriority"));
    if (fnSetChar) {
        DWORD taskIndex = 0;
        HANDLE h = fnSetChar(L"Games", &taskIndex);
        if (h) {
            if (fnSetPrio) {
                fnSetPrio(h, kAvrtPriorityHigh);
            }
            m_mmcssHandle = h;
            core::LogInfo("[FpsUnlocker] Render thread registered with MMCSS 'Games' (AVRT_PRIORITY_HIGH).");
        }
    }
}

void FpsUnlocker::DisableRenderThreadMmcss() {
    if (m_mmcssHandle && m_avrtModule) {
        auto fnRevert = reinterpret_cast<FnAvRevertMmThreadCharacteristics>(
            GetProcAddress(m_avrtModule, "AvRevertMmThreadCharacteristics"));
        if (fnRevert) {
            fnRevert(m_mmcssHandle);
        }
    }
    m_mmcssHandle = nullptr;
    if (m_avrtModule) {
        FreeLibrary(m_avrtModule);
        m_avrtModule = nullptr;
    }
}

void FpsUnlocker::EnsureHighFpsEngineReady() {
    auto& engine = P5SHighFpsEngine::Get();
    if (engine.GetStatus().initialized) {
        return;
    }
    const auto& cfg = core::ConfigManager::Get();
    if (engine.Initialize(cfg.targetFps)) {
        engine.SetExternalPacerActive(cfg.useHighPrecisionLimiter);
        if (cfg.fpsEnabled && m_highFpsActive && cfg.targetFps > 60) {
            engine.SetEnabled(true, cfg.targetFps);
        }
    }
}

void FpsUnlocker::ApplyCpuAffinityFix() {
    HANDLE process = GetCurrentProcess();
    DWORD_PTR processMask = 0;
    DWORD_PTR systemMask = 0;
    if (!GetProcessAffinityMask(process, &processMask, &systemMask) || processMask == 0) {
        core::LogWarn("[FpsUnlocker] Failed to query process affinity mask.");
        return;
    }

    // Re-applying affinity mask resolves Windows scheduler sticking DX11 render threads on P5S
    const DWORD_PTR tempMask = (processMask & (processMask - 1)) != 0 ? (processMask & ~DWORD_PTR(1)) : processMask;
    if (tempMask != processMask) {
        SetProcessAffinityMask(process, tempMask);
        Sleep(1);
    }
    SetProcessAffinityMask(process, processMask);
    core::LogInfo("[FpsUnlocker] Refreshed process CPU affinity mask (0x%llX).", static_cast<unsigned long long>(processMask));
}

void FpsUnlocker::ApplyConfiguredPatches() {
    RevertAllPatches();

    const auto& cfg = core::ConfigManager::Get();
    const auto mod = core::memory::GetMainModuleInfo();
    if (!mod) {
        core::LogError("[FpsUnlocker] Cannot resolve main module info for memory patches.");
        return;
    }

    for (const auto& spec : cfg.customPatches) {
        if (!spec.enabled) {
            continue;
        }
        core::ScopedMemoryPatch patch;
        const uintptr_t addr = mod->base + spec.rva;
        if (patch.Apply(spec.name, addr, spec.expectedOriginal, spec.patchBytes)) {
            m_activePatches.push_back(std::move(patch));
        }
    }
}

void FpsUnlocker::RevertAllPatches() {
    m_activePatches.clear();
}

size_t FpsUnlocker::GetActivePatchCount() const {
    return m_activePatches.size();
}

void FpsUnlocker::ResetFrameStatsHistory() {
    m_stats.frameTimeHistory.fill(0.0f);
    m_stats.historyIndex = 0;
    m_statsSortCounter = 0;
    m_nextDeadlineQpc = 0.0;
}

void FpsUnlocker::SetTargetFps(int fps) {
    auto& cfg = core::ConfigManager::Get();
    cfg.targetFps = SnapToValidPreset(fps);
    if (cfg.targetFps > 60) {
        cfg.fpsEnabled = true;
    }
    m_highFpsActive = (cfg.targetFps > 60);

    for (int i = 0; i < static_cast<int>(std::size(kPresets)); ++i) {
        if (kPresets[i] == cfg.targetFps) {
            m_presetIndex = i;
            break;
        }
    }

    ResetFrameStatsHistory();

    auto& engine = P5SHighFpsEngine::Get();
    engine.SetExternalPacerActive(cfg.useHighPrecisionLimiter);
    if (engine.GetStatus().initialized) {
        engine.SetEnabled(cfg.fpsEnabled && m_highFpsActive, cfg.targetFps);
    }
}

int FpsUnlocker::GetEffectiveTargetFps() const {
    const auto& cfg = core::ConfigManager::Get();
    if (!cfg.fpsEnabled || !m_highFpsActive) {
        return 60;
    }
    return cfg.targetFps;
}

void FpsUnlocker::ToggleHighFps() {
    m_highFpsActive = !m_highFpsActive;
    auto& cfg = core::ConfigManager::Get();
    if (m_highFpsActive && cfg.targetFps <= 60) {
        cfg.targetFps = 120;
    }
    m_nextDeadlineQpc = 0.0;
    auto& engine = P5SHighFpsEngine::Get();
    engine.SetExternalPacerActive(cfg.useHighPrecisionLimiter);
    if (engine.GetStatus().initialized) {
        engine.SetEnabled(cfg.fpsEnabled && m_highFpsActive, cfg.targetFps);
    }
    const int eff = GetEffectiveTargetFps();
    core::LogInfo("[FpsUnlocker] Hotkey toggle -> %s (Effective target: %d FPS)",
                  m_highFpsActive ? "HIGH FPS" : "60 FPS SAFE MODE", eff);
    MessageBeep(m_highFpsActive ? MB_OK : MB_ICONASTERISK);
}

void FpsUnlocker::CyclePreset() {
    m_presetIndex = (m_presetIndex + 1) % static_cast<int>(std::size(kPresets));
    const int nextFps = kPresets[m_presetIndex];
    SetTargetFps(nextFps);
    core::LogInfo("[FpsUnlocker] Preset cycled -> %d FPS", nextFps);
    MessageBeep(MB_OK);
}

void FpsUnlocker::HandleKeyDown(int vkCode) {
    const auto& cfg = core::ConfigManager::Get();
    if (vkCode == cfg.toggleFpsHotkey) {
        ToggleHighFps();
    } else if (vkCode == cfg.cyclePresetHotkey) {
        CyclePreset();
    }
}

void FpsUnlocker::SyncDxgiFrameLatency(ID3D11Device* device, bool lowLatency) {
    if (!device) return;
    // Latency=2 keeps the 3-buffer swapchain + 3-slot FSR4 DX12 ring free from CPU backpressure stalls inside Present(),
    // while our Front-Edge pacer already prevents queue buildup!
    const int desired = lowLatency ? 2 : 3;
    if (m_appliedMaxLatency == desired) {
        return;
    }
    ComPtr<IDXGIDevice1> dxgiDev1;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(dxgiDev1.GetAddressOf()))) && dxgiDev1) {
        if (SUCCEEDED(dxgiDev1->SetMaximumFrameLatency(static_cast<UINT>(desired)))) {
            m_appliedMaxLatency = desired;
            core::LogInfo("[FpsUnlocker] Set DXGI MaximumFrameLatency -> %d", desired);
        }
    }
}

void FpsUnlocker::OnBeforePresent(
    ID3D11Device* device,
    ID3D11DeviceContext* context,
    UINT& syncInterval,
    UINT& presentFlags,
    bool tearingSupported) {
    const auto& cfg = core::ConfigManager::Get();
    const int effectiveTarget = GetEffectiveTargetFps();
    const bool highFpsOn = cfg.fpsEnabled && (effectiveTarget > 60);
    const bool flatLineOn = highFpsOn && cfg.useHighPrecisionLimiter;

    auto& engine = P5SHighFpsEngine::Get();
    engine.SetExternalPacerActive(flatLineOn);
    SyncDxgiFrameLatency(device, flatLineOn);

    // Only disable VSync when actually running above 60 FPS (keep native 60 FPS safe!)
    if (!highFpsOn) {
        m_nextDeadlineQpc = 0.0;
        LARGE_INTEGER frontQpc = {};
        QueryPerformanceCounter(&frontQpc);
        m_presentEnterQpc = frontQpc.QuadPart;
        RecordFrontEdgeSample(frontQpc.QuadPart);
        return;
    }

    if (cfg.forceDisableVsync) {
        syncInterval = 0;
        if (cfg.allowTearing && tearingSupported && (presentFlags & DXGI_PRESENT_TEST) == 0) {
            presentFlags |= DXGI_PRESENT_ALLOW_TEARING;
        }
    }

    // Master Front-Edge Sync Flat-Line Pacer:
    // 1. Elevate Render Thread via MMCSS 'Games' (AVRT_PRIORITY_HIGH) + THREAD_PRIORITY_HIGHEST
    // 2. Flush DX11 + FSR 4 work to GPU IMMEDIATELY so GPU renders in parallel while CPU waits
    // 3. Sleep via 0.5ms high-res WaitableTimer + hybrid QPC spin-wait to the exact microsecond deadline
    // 4. Record true Front-Edge msBetweenPresents & publish master PLL clock for Sim Thread
    if (flatLineOn) {
        if (!m_renderThreadBoosted) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            EnableRenderThreadMmcss();
            m_renderThreadBoosted = true;
        }
        if (context && m_nextDeadlineQpc > 0.0) {
            LARGE_INTEGER nowChk = {};
            QueryPerformanceCounter(&nowChk);
            if (static_cast<double>(nowChk.QuadPart) < m_nextDeadlineQpc) {
                context->Flush();
            }
        }
        WaitForNextFrame(effectiveTarget);
    } else {
        m_nextDeadlineQpc = 0.0;
    }

    LARGE_INTEGER frontQpc = {};
    QueryPerformanceCounter(&frontQpc);
    m_presentEnterQpc = frontQpc.QuadPart;
    RecordFrontEdgeSample(frontQpc.QuadPart);
    if (flatLineOn) {
        engine.NotifyPresentClock(frontQpc.QuadPart, effectiveTarget);
    }
}

void FpsUnlocker::RecordFrontEdgeSample(int64_t nowQpc) {
    if (m_qpcFreq <= 0) {
        return;
    }

    const double dtSec = static_cast<double>(nowQpc - m_lastFrameQpc) / static_cast<double>(m_qpcFreq);
    m_lastFrameQpc = nowQpc;

    const float dtMs = static_cast<float>(dtSec * 1000.0);
    if (dtMs <= 0.01f || dtMs >= 1000.0f) {
        return;
    }

    m_stats.currentFrameTimeMs = dtMs;
    m_stats.currentFps = 1000.0f / dtMs;
    m_stats.frameTimeHistory[m_stats.historyIndex] = dtMs;
    m_stats.historyIndex = (m_stats.historyIndex + 1) % FrameStats::kHistorySize;
    m_stats.frameCount++;

    // Run rolling sort/percentile every 4 frames (or every frame during warm-up) to cut Render Thread overhead
    m_statsSortCounter++;
    if (m_stats.frameCount > 30 && (m_statsSortCounter & 3u) != 0u) {
        return;
    }

    float sum = 0.0f;
    float minV = 1000.0f;
    float maxV = 0.0f;
    std::array<float, FrameStats::kHistorySize> samples{};
    size_t count = 0;
    for (float v : m_stats.frameTimeHistory) {
        if (v > 0.0f) {
            samples[count++] = v;
            sum += v;
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
        }
    }
    if (count > 0) {
        const float avgMs = sum / static_cast<float>(count);
        m_stats.avgFps = avgMs > 0.0f ? (1000.0f / avgMs) : 0.0f;
        m_stats.minFrameTimeMs = minV;
        m_stats.maxFrameTimeMs = maxV;

        // Exact rolling 1% Low FPS (average of the slowest ~1-2% frames in the rolling window)
        const size_t lowCount = std::max<size_t>(1, (count + 50) / 100);
        std::partial_sort(samples.begin(), samples.begin() + lowCount, samples.begin() + count, std::greater<float>());
        float lowSum = 0.0f;
        for (size_t i = 0; i < lowCount; ++i) {
            lowSum += samples[i];
        }
        const float lowAvgMs = lowSum / static_cast<float>(lowCount);
        m_stats.onePercentLowFps = lowAvgMs > 0.0f ? (1000.0f / lowAvgMs) : 0.0f;
    }
}

void FpsUnlocker::OnAfterPresent() {
    if (m_qpcFreq <= 0) {
        return;
    }
    LARGE_INTEGER afterQpc = {};
    QueryPerformanceCounter(&afterQpc);
    if (m_presentEnterQpc > 0 && afterQpc.QuadPart >= m_presentEnterQpc) {
        const double callMs = static_cast<double>(afterQpc.QuadPart - m_presentEnterQpc) * 1000.0 / static_cast<double>(m_qpcFreq);
        m_lastPresentCallMs = static_cast<float>(callMs);
    }

    // Pump loading-screen failsafe watchdog & telemetry on Present thread
    auto& engine = P5SHighFpsEngine::Get();
    engine.OnPresentWatchdog(
        m_stats.avgFps,
        m_stats.onePercentLowFps,
        m_stats.minFrameTimeMs,
        m_stats.maxFrameTimeMs,
        m_lastPresentCallMs
    );

    if (m_stats.frameCount > 300 && m_hitchLogCount < 25 &&
        m_stats.currentFrameTimeMs > 25.0f && m_stats.currentFrameTimeMs < 5000.0f) {
        const bool cooldownElapsed =
            (m_lastHitchLogQpc == 0) ||
            (afterQpc.QuadPart > m_lastHitchLogQpc &&
             static_cast<double>(afterQpc.QuadPart - m_lastHitchLogQpc) / static_cast<double>(m_qpcFreq) >= 2.0);
        if (cooldownElapsed) {
            const auto texStats = mods::TextureOverrideEngine::Get().GetStats();
            const uint64_t dSwaps = texStats.overrideHitCount - m_lastHitchTexSwaps;
            const uint64_t dCache = texStats.cacheHitCount - m_lastHitchCacheHits;
            m_lastHitchLogQpc = afterQpc.QuadPart;
            m_lastHitchTexSwaps = texStats.overrideHitCount;
            m_lastHitchCacheHits = texStats.cacheHitCount;
            m_hitchLogCount++;

            core::LogWarn(
                "[PerfWatch] Hitch #%u: Frame=%.2f ms (PresentCall=%.2f ms, 1%%Low=%.1f, Sim=%.1f Hz, TexSwaps=%llu (+%llu), CacheHits=%llu (+%llu), ExtraVRAM=%.1f MB)",
                m_hitchLogCount,
                m_stats.currentFrameTimeMs,
                m_lastPresentCallMs,
                m_stats.onePercentLowFps,
                engine.GetLiveSimFps(),
                static_cast<unsigned long long>(texStats.overrideHitCount),
                static_cast<unsigned long long>(dSwaps),
                static_cast<unsigned long long>(texStats.cacheHitCount),
                static_cast<unsigned long long>(dCache),
                static_cast<double>(texStats.extraVramBytes) / (1024.0 * 1024.0)
            );
        }
    }
}

void FpsUnlocker::WaitForNextFrame(int targetFps) {
    if (m_qpcFreq <= 0 || targetFps <= 0) {
        return;
    }

    const double qpcFreqD = static_cast<double>(m_qpcFreq);
    const double frameTicksExact = qpcFreqD / static_cast<double>(targetFps);

    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    const double nowD = static_cast<double>(now.QuadPart);

    // First frame or missed deadline (GPU-bound / scene transition): re-anchor cleanly with ZERO rebound spike!
    if (m_nextDeadlineQpc <= 0.0 || nowD >= m_nextDeadlineQpc) {
        m_nextDeadlineQpc = nowD + frameTicksExact;
        return;
    }

    const int64_t targetQpc = static_cast<int64_t>(std::llround(m_nextDeadlineQpc));

    // Stage 1: Sub-millisecond high-resolution WaitableTimer sleep with generous Render-Thread spin cushion
    // (2.20ms @ <=136 FPS, 1.67ms @ 180 FPS, 1.25ms @ 240 FPS) to absorb Windows 11 timer wakeup jitter.
    const double frameSec = 1.0 / static_cast<double>(targetFps);
    const double spinCushionSec = std::clamp(frameSec * 0.30, 0.0012, 0.0022);
    const double sleepThresholdSec = spinCushionSec + 0.0003;
    const double remainSec = static_cast<double>(targetQpc - now.QuadPart) / qpcFreqD;
    if (remainSec > sleepThresholdSec) {
        const double sleepSec = remainSec - spinCushionSec;
        if (m_hiResTimer) {
            LARGE_INTEGER dueTime{};
            dueTime.QuadPart = -static_cast<LONGLONG>(sleepSec * 10000000.0); // relative 100ns units
            if (dueTime.QuadPart < 0 && SetWaitableTimer(m_hiResTimer, &dueTime, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(m_hiResTimer, INFINITE);
            }
        } else {
            const DWORD ms = static_cast<DWORD>(sleepSec * 1000.0);
            if (ms >= 1) {
                Sleep(ms);
            }
        }
    }

    // Stage 2: Hybrid QPC spin-wait (YieldProcessor until final 30 us, then tight pure spin -> ~0.5 us precision!)
    const int64_t tightSpinTicks = static_cast<int64_t>(qpcFreqD * 0.00003);
    while (true) {
        QueryPerformanceCounter(&now);
        const int64_t left = targetQpc - now.QuadPart;
        if (left <= 0) {
            break;
        }
        if (left > tightSpinTicks) {
            YieldProcessor();
        }
    }

    // Phase-locked exact fractional advance (0.000 ms drift at 90 / 120 / 150 / 180 / 240 FPS!)
    // Tight 8% frame overshoot threshold (~0.67 ms @ 120 FPS) prevents double-bad-frame rebound oscillations.
    const double exitD = static_cast<double>(now.QuadPart);
    if (exitD - m_nextDeadlineQpc > frameTicksExact * 0.08) {
        m_nextDeadlineQpc = exitD + frameTicksExact;
    } else {
        m_nextDeadlineQpc += frameTicksExact;
    }
}

void FpsUnlocker::RunDiagnosticScan() {
    DiagnosticScanReport report{};
    const auto mod = core::memory::GetMainModuleInfo();
    if (!mod) {
        core::LogError("[Diag] Failed to inspect main module.");
        return;
    }

    report.moduleInfo = *mod;
    report.sections = core::memory::GetModuleSections(mod->handle);

    core::LogInfo(
        "[Diag] Module: %s | Base: 0x%llX | Size: 0x%zX | TimeDateStamp: 0x%08X | CheckSum: 0x%08X",
        mod->moduleName.c_str(),
        static_cast<unsigned long long>(mod->base),
        mod->size,
        mod->timeDateStamp,
        mod->checkSum
    );

    // Scan readable non-Denuvo data sections (Steam v1.03 renames .rdata -> .data2, .data -> .text1)
    // Skip giant obfuscated sections like .trace (> 32 MB)
    for (const auto& sec : report.sections) {
        core::LogInfo("[Diag] Section %-8s | RVA=0x%llX | Size=0x%zX | Flags=0x%08X",
                      sec.name.c_str(),
                      static_cast<unsigned long long>(sec.start - mod->base),
                      sec.size,
                      sec.characteristics);

        const bool isReadable = (sec.characteristics & IMAGE_SCN_MEM_READ) != 0;
        const bool isDataLike = (sec.name == ".data2" || sec.name == ".text1" ||
                                 sec.name == ".rdata" || sec.name == ".data");
        if (isReadable && isDataLike && sec.size > 0 && sec.size < (32u * 1024u * 1024u)) {
            auto hits60 = core::memory::ScanFloatValue(sec.start, sec.size, 60.0f, 1e-5f, 32);
            for (uintptr_t addr : hits60) {
                report.float60Rvas.push_back(addr - mod->base);
            }
            auto hitsInv60 = core::memory::ScanFloatValue(sec.start, sec.size, 1.0f / 60.0f, 1e-6f, 32);
            for (uintptr_t addr : hitsInv60) {
                report.floatInv60Rvas.push_back(addr - mod->base);
            }
            auto hits1666 = core::memory::ScanFloatValue(sec.start, sec.size, 1000.0f / 60.0f, 1e-4f, 32);
            for (uintptr_t addr : hits1666) {
                report.float1666Rvas.push_back(addr - mod->base);
            }
        }
    }

    // Log known Steam v1.03 (TimeDateStamp 0x6152B712) engine state values if matched
    if (mod->timeDateStamp == 0x6152B712u) {
        uint32_t renderScaleTenths = 0;
        uint32_t movieFlag = 0;
        if (core::memory::SafeReadBytes(mod->base + 0x2276DB0, reinterpret_cast<uint8_t*>(&renderScaleTenths), sizeof(renderScaleTenths))) {
            core::LogInfo("[Diag] Steam v1.03 RenderScale (+0x2276DB0) = %.1fx (raw=%u)",
                          static_cast<float>(renderScaleTenths) / 10.0f, renderScaleTenths);
        }
        if (core::memory::SafeReadBytes(mod->base + 0x24ADB6C, reinterpret_cast<uint8_t*>(&movieFlag), sizeof(movieFlag))) {
            core::LogInfo("[Diag] Steam v1.03 MoviePlayback (+0x24ADB6C) = %u", movieFlag);
        }
    }

    core::LogInfo("[Diag] Candidate RVAs -> 60.0f: %zu | 0.016667f: %zu | 16.6667f: %zu",
                  report.float60Rvas.size(),
                  report.floatInv60Rvas.size(),
                  report.float1666Rvas.size());

    report.completed = true;
    m_diagReport = std::move(report);
}

} // namespace p5s::hooks
