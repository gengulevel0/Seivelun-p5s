#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace p5s::hooks {

struct HighFpsEngineStatus {
    bool supportedVersion = false;
    bool initialized = false;
    bool active = false;
    bool unlimitedMode = false;
    bool simHookActive = false;
    int activeTargetFps = 60; // 0 = Unlimited
    size_t verifiedStepSites = 0;
    size_t totalStepSites = 0;
    size_t verifiedFixedOneSites = 0;
    size_t totalFixedOneSites = 0;
    size_t verifiedGaugeSites = 0;
    size_t verifiedCameraSites = 0;
    size_t verifiedVfxWindowSites = 0;
    size_t verifiedAnimTimingSites = 0;
    size_t totalPatches = 0;
    float liveStep = 1.0f;
    float liveSimFps = 60.0f;
    float effectiveSpeed = 1.0f;
    uint64_t simTickCount = 0;
    std::string statusMessage = "Waiting for game initialization...";
};

// Native C++20 in-process high-FPS & Unlimited-FPS engine for Persona 5 Strikers Steam v1.03
// (TimeDateStamp 0x6152B712 / 1632810770).
// Hooks App::UpdateFrameDeltaTime (+0x4C3640) on the simulation thread for exact 1.00x real-time
// speed at any capped or unlimited framerate, with zero loading hangs and zero camera speedup.
class P5SHighFpsEngine {
public:
    static P5SHighFpsEngine& Get();

    // Must be called after Denuvo has finished unpacking (e.g. once D3D11 Present is running)
    bool Initialize(int initialTargetFps);
    void Shutdown();

    // Atomically enables/disables or retargets the high-FPS patches (suspends other game threads briefly)
    // targetFps <= 60 restores native 60 FPS; >60 locks fixed-step high FPS at exact 1.00x speed.
    bool SetEnabled(bool enabled, int targetFps);

    // Controls game.exe's coarse internal frame pacer (0x1405BCD02):
    // When our RTSS-grade Pre-Present Flat-Line Pacer is enabled, raises internal pacer ceiling to 480 Hz
    // so game.exe's coarse Sleep() never fights our sub-microsecond Present() pacer, while keeping
    // g_FpsInt / g_FpsFloat exact for camera & physics!
    void SetExternalPacerActive(bool active);

    // Lock-free Master-Slave PLL clock published by Render Thread right before Present()
    void NotifyPresentClock(int64_t presentQpc, int targetFps);

    // Called from Present() as a failsafe watchdog: restores g_Divisor = 1 if simulation thread pauses
    // (e.g. inside blocking WaitFrames loops) and logs periodic speed + frametime telemetry.
    void OnPresentWatchdog(float presentFps, float onePercentLowFps, float minMs, float maxMs, float presentCallMs = 0.0f);

    // Returns a thread-safe snapshot of current status + live simulation telemetry
    HighFpsEngineStatus GetStatus() const;
    float GetLiveSimFps() const noexcept { return m_liveSimFps.load(std::memory_order_relaxed); }

    // Read live engine globals for HUD/overlay
    bool ReadLiveGlobals(int& outDivisor, int& outCapInt, float& outCapFloat) const;

private:
    P5SHighFpsEngine() = default;

    using FnUpdateFrameDeltaTime = void(__fastcall*)(void* app);
    static void __fastcall DetourUpdateFrameDeltaTime(void* app);
    void PaceSimulationTick();
    void OnSimulationTick();

    struct PatchEntry {
        uintptr_t address = 0;
        std::vector<uint8_t> original;
        std::vector<uint8_t> replacement;
    };

    // Code cave layout offsets (relative to base + 0x96000, size 0x400)
    uintptr_t CaveStep() const { return m_caveStart + 0x000; }
    uintptr_t CaveFloat05() const { return m_caveStart + 0x004; }
    uintptr_t CaveFrameCount() const { return m_caveStart + 0x008; }
    uintptr_t CaveThunk(int reg) const { return m_caveStart + 0x010 + static_cast<uintptr_t>(reg) * 0x10; }
    uintptr_t CaveFloat15() const { return m_caveStart + 0x0B0; }
    uintptr_t CaveTargetFpsInt() const { return m_caveStart + 0x0B4; }
    uintptr_t CavePacerFps() const { return m_caveStart + 0x0B8; }
    uintptr_t CaveTargetFpsFloat() const { return m_caveStart + 0x0BC; }
    uintptr_t CaveClothSteps() const { return m_caveStart + 0x0C0; }     // 64 bytes (+0x0C0..+0x0FF)
    uintptr_t CaveSetFrameRate() const { return m_caveStart + 0x100; }   // 64 bytes (+0x100..+0x13F)
    uintptr_t CaveActorTimer0() const { return m_caveStart + 0x140; }    // 64 bytes (+0x140..+0x17F)
    uintptr_t CaveActorTimer1() const { return m_caveStart + 0x180; }    // 64 bytes (+0x180..+0x1BF)
    uintptr_t CaveReturnOne() const { return m_caveStart + 0x1E0; }
    uintptr_t CaveBlink() const { return m_caveStart + 0x200; }
    uintptr_t CaveUiStep() const { return m_caveStart + 0x210; }
    uintptr_t CaveConstOne() const { return m_caveStart + 0x230; }
    uintptr_t CaveShortMotionMax() const { return m_caveStart + 0x234; }
    uintptr_t CaveFloatZero() const { return m_caveStart + 0x238; }
    uintptr_t CaveFpsRatio() const { return m_caveStart + 0x23C; }
    uintptr_t CaveVfxPropSpeed() const { return m_caveStart + 0x240; }   // 32 bytes (+0x240..+0x25F)
    uintptr_t CaveShortMotion() const { return m_caveStart + 0x380; }    // 128 bytes (+0x380..+0x3FF)
    uintptr_t CaveGauge() const { return m_caveStart + 0x2A0; }
    uintptr_t CaveLockOn() const { return m_caveStart + 0x2C0; }
    uintptr_t CaveVantagePitch() const { return m_caveStart + 0x2E0; }
    uintptr_t CaveVantageYaw() const { return m_caveStart + 0x2F0; }
    uintptr_t CaveAimYaw() const { return m_caveStart + 0x300; }
    uintptr_t CaveAimTurnRate() const { return m_caveStart + 0x310; }
    uintptr_t CaveVfxWindowMul() const { return m_caveStart + 0x330; }
    uintptr_t CaveVfxWindow0() const { return m_caveStart + 0x340; }
    uintptr_t CaveVfxWindow1() const { return m_caveStart + 0x350; }
    uintptr_t CaveUpdateDtOrig() const { return m_caveStart + 0x360; }
    uintptr_t CaveUpdateDtRelay() const { return m_caveStart + 0x370; }

    bool WriteInitialCodeCave(int seedFps);
    void BuildSetFrameRateStub(std::vector<uint8_t>& outStub) const;
    bool BuildPatches();

    uintptr_t m_base = 0;
    uintptr_t m_caveStart = 0;
    bool m_simHookInstalled = false;
    FnUpdateFrameDeltaTime m_origUpdateFrameDeltaTime = nullptr;

    int m_origDivisor = 1;
    int m_origFpsInt = 60;
    float m_origFpsFloat = 60.0f;
    bool m_caveWritten = false;
    int64_t m_qpcFreq = 0;

    // Lock-free shared state between UI/Render thread and Simulation thread (App::UpdateFrameDeltaTime)
    std::atomic<bool> m_cfgActive{ false };
    std::atomic<int> m_cfgTargetFps{ 0 };          // >60 = capped high-FPS
    std::atomic<bool> m_cfgExternalPacer{ true };
    std::atomic<bool> m_resetIntegrator{ true };
    std::atomic<bool> m_resetSimPacer{ true };

    // Live simulation-thread telemetry (written lock-free on sim thread, read on UI/Present thread)
    std::atomic<float> m_liveStep{ 1.0f };
    std::atomic<float> m_liveSimFps{ 60.0f };
    std::atomic<float> m_effectiveSpeed{ 1.0f };
    std::atomic<uint64_t> m_simTickCount{ 0 };
    std::atomic<int64_t> m_lastSimTickQpc{ 0 };
    std::atomic<int64_t> m_masterPresentQpc{ 0 };
    std::atomic<int> m_masterPresentFps{ 0 };

    // Simulation-thread-only integrator & microsecond QPC pacer state
    // (never touched outside DetourUpdateFrameDeltaTime unless suspended)
    void* m_simHiResTimer = nullptr;
    double m_simNextDeadlineQpc = 0.0;
    bool m_simThreadBoosted = false;
    int64_t m_prevSimQpc = 0;
    bool m_hasPrevSimQpc = false;
    bool m_adaptiveSpeedActive = false;
    double m_emaSimDt = 1.0 / 120.0;
    uint32_t m_tickAcc = 0;

    // Watchdog / periodic telemetry state (Present thread only)
    int64_t m_lastLogQpc = 0;
    uint32_t m_heartbeatCount = 0;

    std::vector<PatchEntry> m_patches;
    HighFpsEngineStatus m_status{};
};

} // namespace p5s::hooks
