// ============================================================================
// Persona 5 Strikers (Steam v1.03) High-FPS Engine (No Speed-Up)
// Ported from P5SHighFps (https://github.com/Jutsu-Senseii/P5SHighFps)
// Copyright (c) 2026 The P5SHighFps authors - MIT License
// ============================================================================

#include "hooks/p5s_highfps_engine.hpp"
#include "core/logger.hpp"
#include "core/memory.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace p5s::hooks {

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
constexpr DWORD kSimCreateWaitableTimerHighRes = 0x00000002;
#else
constexpr DWORD kSimCreateWaitableTimerHighRes = CREATE_WAITABLE_TIMER_HIGH_RESOLUTION;
#endif

constexpr uint32_t kExpectedTimestamp = 0x6152B712u; // 1632810770 (Steam v1.03)

// Engine globals & core hooks (RVAs relative to game.exe)
constexpr uintptr_t kRvaDivisor              = 0x2284504;
constexpr uintptr_t kRvaFpsInt               = 0x2284508;
constexpr uintptr_t kRvaFpsFloat             = 0x228450C;
constexpr uintptr_t kRvaUpdateFrameDeltaTime = 0x4C3640; // App::UpdateFrameDeltaTime (runs once per sim tick)
constexpr uintptr_t kRvaNativePacerFps       = 0x5BCD02; // mov eax, [g_FpsInt] -> feeds game's native frame pacer
constexpr uintptr_t kRvaSetFrameRate         = 0x5B20B0;
constexpr uintptr_t kRvaGetDivisor           = 0x5B20F0;
constexpr uintptr_t kRvaGetDivisorThunk      = 0x80BBB;
constexpr uintptr_t kRvaBlinkFrames          = 0x11511C;
constexpr uintptr_t kRvaUiFixedStep          = 0xB96F55;
constexpr uintptr_t kRvaMotionTime           = 0x1FD61E;
constexpr uintptr_t kRvaMotionTimeSnap       = 0x1FD666;
constexpr uintptr_t kRvaMotionTimeCont       = 0x1FD624;
constexpr uintptr_t kRvaGameFlagsPtr         = 0x2356FA8; // g_GameFlags; bit 26 (0x04000000) of [+0x30] = IsBatonTouchActive (CBatonTouch +0x42EAC8)
constexpr uintptr_t kRvaLockOnDeadZone       = 0x50623A;
// Vantage Point (lamp posts / chandeliers / cover) & aiming camera rotation speed sites
constexpr uintptr_t kRvaVantagePitchCall     = 0x509287; // call 0x140084CED (ComputeCameraPitchDelta)
constexpr uintptr_t kRvaVantagePitchTarget   = 0x84CED;
constexpr uintptr_t kRvaVantageYawCall       = 0x50935C; // call 0x140024CC1 (ComputeCameraYawDelta)
constexpr uintptr_t kRvaVantageYawTarget     = 0x24CC1;
constexpr uintptr_t kRvaAimYawCall           = 0x13546A; // call 0x140081EC1 (ComputeCameraYawDelta wrapper)
constexpr uintptr_t kRvaAimYawTarget         = 0x81EC1;
constexpr uintptr_t kRvaAimTurnRateCall      = 0x135618; // call 0x140066DE7 (GetYawSpeed wrapper)
constexpr uintptr_t kRvaAimTurnRateTarget    = 0x66DE7;
// Animation VFX timeline trigger-window multiplier sites in UpdateMotionTimeline (0x140205120):
// Downstream VFX evaluators (0x140EA849A / 0x140EA964C) check keyframe inclusion within
// [key - 0.05*delta, key + 0.95*delta). Because curr - prev and [r14+3Ch] are ALREADY scaled by
// CaveStep, scaling params.delta by CaveStep again (the legacy 0x2054AF bug) shrank the window to
// CaveStep^2 (6.25%-25%!), causing blended/looped attack VFX (e.g. Sophia X-Y yo-yo spin) to skip!
// Replacing both cvtsi2ss sites with a 1.02f multiplier guarantees 100% keyframe hit with 0% double-fire.
constexpr uintptr_t kRvaVfxWindowNormal      = 0x2054AF; // cvtsi2ss xmm1, rax (MUST preserve EFLAGS from 0x2054A2!)
constexpr uintptr_t kRvaVfxWindowLoop        = 0x2054E5; // cvtsi2ss xmm0, rax
// >120 FPS animation/physics/timer freeze fixes (non-accumulated floor(dt*60 + 0.5) -> 0 at 144/150/165/180/240 FPS!):
// 1. Cloth/hair/spring-bone substep count (Func_DF1C60 +0xDF1D47: call floorf on dt_sec*60 + 0.5)
constexpr uintptr_t kRvaClothFloorfCall      = 0xDF1D47;
constexpr uintptr_t kRvaFloorfThunk          = 0x35B93;
// 2. Per-actor byte timers & timed status bit-flags (+0x1633BA & +0x11A552: cvttss2si r11, xmm0/xmm1 on step + 0.5)
constexpr uintptr_t kRvaActorTimer0          = 0x1633BA;
constexpr uintptr_t kRvaActorTimer1          = 0x11A552;
// 3. Exponential decay/damping helper (Func_F2330 +0x0F237E: rounds dt_sec*60+0.5 to int before powf -> powf(d,0)=1.0!)
constexpr uintptr_t kRvaExpDecayRound        = 0x0F237E;
// 4. Detached/child Katana VFX speed-scale double-scaling fix (+0x205B1A):
//    The motion bridge copies [CActModuleMotion+0x3C] (= CaveStep * animSpeed) directly into Katana
//    property 0x96058F5A, which child EffectNode updater 0x140E23E20 (+0xE24256) multiplies by
//    (dt_sec * 60.0f) — scaling Persona skill / combo sub-effects by (60/fps)^2 (0.5x at 120 FPS,
//    0.33x at 180 FPS, 0.25x at 240 FPS!). Multiplying [rax+3Ch] by CaveFpsRatio (= fps/60)
//    restores exact 1.0x real-time animSpeed (preserving slow-mo & pause) across all framerates.
constexpr uintptr_t kRvaVfxPropSpeed         = 0x205B1A;
constexpr uint32_t  kTickFixedDenominator    = 396000u;  // exact integer divisor for 60/72/90/120/144/150/165/180/240 FPS
constexpr uintptr_t kRvaCodeCave             = 0x96000;
constexpr size_t    kCodeCaveSize            = 0x400;

constexpr uint8_t kSnapOwnerFrom = 80;
constexpr uint8_t kSnapOwnerTo   = 110;
constexpr uint8_t kSnapLength1   = 51;
constexpr uint8_t kSnapLength2   = 81;

constexpr uint8_t kUpdateFrameDeltaTimeOrig[9] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9 };
constexpr uint8_t kNativePacerFpsOrig[6] = { 0x8B, 0x05, 0x00, 0x78, 0xCC, 0x01 };
constexpr uint8_t kSetFrameRateOrig[11] = { 0xB8, 0x3C, 0x00, 0x00, 0x00, 0x89, 0x0D, 0x49, 0x24, 0xCD, 0x01 };
constexpr uint8_t kBlinkFramesOrig[5]   = { 0xF3, 0x44, 0x0F, 0x2C, 0xC0 };
constexpr uint8_t kUiFixedStepOrig[5]   = { 0xF3, 0x0F, 0x10, 0x4A, 0x38 };
constexpr uint8_t kMotionTimeOrig[6]    = { 0x8B, 0x48, 0x20, 0x83, 0xF9, 0x6E };
constexpr uint8_t kGaugeDurationOrig[7] = { 0x0F, 0x5B, 0xC0, 0xF3, 0x0F, 0x5E, 0xF0 };
constexpr uint8_t kLockOnDeadZoneOrig[5]= { 0xF3, 0x41, 0x0F, 0x59, 0xD4 };
constexpr uint8_t kVantagePitchOrig[5]  = { 0xE8, 0x61, 0xBA, 0xB7, 0xFF };
constexpr uint8_t kVantageYawOrig[5]    = { 0xE8, 0x60, 0xB9, 0xB1, 0xFF };
constexpr uint8_t kAimYawOrig[5]        = { 0xE8, 0x52, 0xCA, 0xF4, 0xFF };
constexpr uint8_t kAimTurnRateOrig[5]   = { 0xE8, 0xCA, 0x17, 0xF3, 0xFF };
constexpr uint8_t kClothFloorfOrig[5]   = { 0xE8, 0x47, 0x3E, 0x24, 0xFF };
constexpr uint8_t kActorTimer0Orig[5]   = { 0xF3, 0x4C, 0x0F, 0x2C, 0xD8 };
constexpr uint8_t kActorTimer1Orig[5]   = { 0xF3, 0x4C, 0x0F, 0x2C, 0xD9 };
constexpr uint8_t kVfxPropSpeedOrig[5]    = { 0xF3, 0x0F, 0x10, 0x70, 0x3C }; // movss xmm6, dword ptr [rax+3Ch]
constexpr uint8_t kExpDecayOrig[24]     = {
    0xF3, 0x0F, 0x58, 0x05, 0xB6, 0x36, 0x80, 0x01, // addss xmm0, [0.5f]
    0xF3, 0x0F, 0x2C, 0xC0,                         // cvttss2si eax, xmm0
    0xF3, 0x0F, 0x10, 0x41, 0x14,                   // movss xmm0, [rcx+14h]
    0x66, 0x0F, 0x6E, 0xC8,                         // movd xmm1, eax
    0x0F, 0x5B, 0xC9                                // cvtdq2ps xmm1, xmm1
};
constexpr uint8_t kExpDecayRepl[24]     = {
    0x0F, 0x28, 0xC8,                               // movaps xmm1, xmm0      (continuous dt_sec * 60.0f)
    0xF3, 0x0F, 0x10, 0x41, 0x14,                   // movss xmm0, [rcx+14h]  (decay base)
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, // 8-byte canonical NOP
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00  // 8-byte canonical NOP
};

constexpr int kThunkRegisters[] = { 0, 1, 2, 3, 6, 7, 8, 9 };

struct RegSiteGroup {
    int reg;
    const uintptr_t* rvas;
    size_t count;
};

constexpr uintptr_t kStepReg0[] = {
    0x5BCD26, 0x18967C, 0x4FC39F, 0x455099, 0x419839, 0x189448,
    0x3C2033, 0x835E0D, 0x6D70FE, 0x6D708B, 0x1FA410, 0x1AE843,
    0x6ECAF2, 0x6EE2B5, 0x6E5097, 0x6E50D1, 0x6E506B,
    0x2BB351C, 0x2BE0236, 0x356C1F6, 0x19597532, 0x1967F748,
    0x20FCCE, 0x503C83, 0x503E87,
    // Additional verified combat/motion/effect float timers
    0x14C66B, 0x1FA0CB, 0x458B2D, 0x458F9B, 0x45A0D1,
    // Verified actor turn-yaw, blend-timer & movement float steps (fixes 60Hz stutter at high FPS)
    0x180D97, 0x1F09A8, 0x1F09E7, 0x4B733F,
    // Verified MotNode charge-level (cmd 0xA6) motion-rate denominator sites (+0x14C735 / +0x14C758):
    // [r13+610h] already accumulates CaveStep at +0x14C66B; dividing [r13+3Ch] (CaveStep*animSpeed)
    // by (CaveStep*g_TimeScale) preserves exact 1.0x animSpeed for CActModuleStatus::AddChargeLevel
    // (previously fixed to 1.0f via kFixedOneSites, causing Ryuji's 3-stage Y charge to run 2x/4x too slow!)
    0x14C735, 0x14C758,
    // Verified delta-frame helpers, motion/camera step & UI countdown/scroll sites (eliminates 60Hz stutter)
    0x11CBEE, 0x11CC1E, 0x2E8CD4, 0x6F0064, 0x806F28
};
constexpr uintptr_t kStepReg1[] = {
    // Note: 0x2054AF intentionally moved to kRvaVfxWindowNormal (CaveVfxWindow1 = 1.02f) to fix double-scaling VFX drops!
    0x6DAB16, 0x6DAB96, 0x206880, 0x1F83A1, 0x159991, 0x1EBF07, 0x419817, 0x18F823,
    0x158481, 0x1517BF, 0x1521DE, 0x158610, 0x158795, 0x147443, 0x11F08F, 0x152F94, 0x151FB1,
    0x146177, 0x1589DF, 0x158B47, 0x158C8B, 0x153F5F, 0x3E9FF6,
    // Additional verified slot 0/6 sub-actor weapon tracks & combat/meter float timers
    0x14F6BB, 0x152481, 0x15992D, 0x143B26, 0x143B9D, 0x14F037, 0x1FA074, 0x46E794, 0x46E7F9,
    // Verified actor vertical displacement, XZ position lerp & countdown float steps (fixes 60Hz stutter)
    0x137EBA, 0x16E29D, 0x18BD3D, 0x1B103C, 0x4ED34A,
    // Verified float timer advance (+0x43CB0E -> 0x51235)
    0x43CB0E
};
constexpr uintptr_t kStepReg2[] = {
    0x1599B1, 0x47F254, 0x506DE4, 0x506E5C, 0x1517E6, 0x14746A,
    0x152206, 0x15206E, 0x1520D2, 0x152FBC, 0x153086, 0x151FD9, 0x14619E, 0x153F86,
    // Additional verified slot 0/6 sub-actor weapon tracks
    0x14F6E4, 0x1524A9,
    // Verified 3D actor velocity / gravity integrator (vx, vy, vz) += (ax, ay, az) * dt
    0x1D5A5B, 0x1D5A94
};
constexpr uintptr_t kStepReg3[] = { 0x1640D9 };
constexpr uintptr_t kStepReg6[] = {
    0x4F5B8B, 0x15997F, 0x186B7D,
    // Verified actor velocity/timer float step
    0x17842D
};
constexpr uintptr_t kStepReg7[] = { 0x3F89FE, 0x444ECF, 0x6EB1EB };
constexpr uintptr_t kStepReg8[] = { 0x5C3AFD, 0x4F5BDA };
constexpr uintptr_t kStepReg9[] = { 0x5C3ADF };

constexpr RegSiteGroup kStepGroups[] = {
    { 0, kStepReg0, std::size(kStepReg0) },
    { 1, kStepReg1, std::size(kStepReg1) },
    { 2, kStepReg2, std::size(kStepReg2) },
    { 3, kStepReg3, std::size(kStepReg3) },
    { 6, kStepReg6, std::size(kStepReg6) },
    { 7, kStepReg7, std::size(kStepReg7) },
    { 8, kStepReg8, std::size(kStepReg8) },
    { 9, kStepReg9, std::size(kStepReg9) },
};

constexpr uintptr_t kGaugeDurationSites[] = {
    0x700243, 0x7002BD, 0x704EB3, 0x704F2D, 0x7061C3,
    0x70623D, 0x6FAAE3, 0x6FAB61, 0x6FE753, 0x6FE7CD
};

constexpr uintptr_t kFixedOneSites[] = {
    // Integer divisions
    0x16AD9E, 0x16ADA8, 0x16AE7D, 0x16AE87, 0x188B94, 0x188C2C, 0x188E6E,
    0x188FF2, 0x18908D, 0x2F4F0B, 0x2F4F24, 0x2BD65BE, 0x2BD6629,
    // Float divisions & paired zero-divisor guards
    // Note: 0x14C72B & 0x14C74E intentionally removed (paired cvtsi2ss +0x14C735/+0x14C758 moved to kStepReg0
    // so MotNode cmd 0xA6 charge-stage accumulation computes [r13+3Ch]/(CaveStep*g_TimeScale) = 1.0x animSpeed!)
    0x1B0405, 0x1FB8AE, 0x3C2025,
    // UI animation speed setup & timer duration init (+0x80CF74)
    0x6B8C2E, 0x7719D3, 0x771E43, 0x80CF74,
    // Morgana van summon curve loop
    0x147CF6,
    // Enemy spawning / attack particles & VFX timeline trigger window
    0x135A2D, 0x450D1B, 0x20549D, 0x2054D6,
    // HP/SP gauge floors
    0x70024A, 0x7002C4, 0x704EBA, 0x704F34, 0x7061CA, 0x706244,
    0x6FAAEA, 0x6FAB68, 0x6FE75A, 0x6FE7D4
};

void AppendInt32(std::vector<uint8_t>& out, int32_t v) {
    uint8_t b[4];
    std::memcpy(b, &v, 4);
    out.insert(out.end(), b, b + 4);
}

void AppendRel32(std::vector<uint8_t>& out, uintptr_t fromIp, uintptr_t target) {
    const int64_t diff = static_cast<int64_t>(target) - static_cast<int64_t>(fromIp);
    AppendInt32(out, static_cast<int32_t>(diff));
}

std::vector<uint8_t> MakeCall(uintptr_t from, uintptr_t target) {
    std::vector<uint8_t> b = { 0xE8 };
    AppendRel32(b, from + 5, target);
    return b;
}

std::vector<uint8_t> MakeJmp(uintptr_t from, uintptr_t target) {
    std::vector<uint8_t> b = { 0xE9 };
    AppendRel32(b, from + 5, target);
    return b;
}

bool IsCvtsi2ss(const uint8_t b[5], int reg) {
    if (b[0] != 0xF3 || b[2] != 0x0F || b[3] != 0x2A) return false;
    int rexR = -1;
    if (b[1] == 0x48) rexR = 0;
    else if (b[1] == 0x4C) rexR = 8;
    else return false;
    if ((b[4] >> 6) != 3) return false;
    return (((b[4] >> 3) & 7) + rexR) == reg;
}

bool IsDivisorGetterCall(uintptr_t base, uintptr_t addr, const uint8_t b[5]) {
    if (b[0] != 0xE8) return false;
    int32_t rel = 0;
    std::memcpy(&rel, b + 1, 4);
    const uintptr_t target = static_cast<uintptr_t>(static_cast<int64_t>(addr + 5) + rel);
    return target == (base + kRvaGetDivisorThunk) || target == (base + kRvaGetDivisor);
}

// Suspends all other threads in the current process so code patching is 100% atomic.
// IMPORTANT: Never allocate memory or acquire locks/log while threads are suspended!
class ScopedSuspendOtherThreads {
public:
    ScopedSuspendOtherThreads() {
        const DWORD pid = GetCurrentProcessId();
        const DWORD selfTid = GetCurrentThreadId();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            return;
        }
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == pid && te.th32ThreadID != selfTid && m_count < kMaxThreads) {
                    HANDLE hThread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
                    if (hThread) {
                        if (SuspendThread(hThread) != static_cast<DWORD>(-1)) {
                            m_threads[m_count++] = hThread;
                        } else {
                            CloseHandle(hThread);
                        }
                    }
                }
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }

    ~ScopedSuspendOtherThreads() {
        for (size_t i = 0; i < m_count; ++i) {
            ResumeThread(m_threads[i]);
            CloseHandle(m_threads[i]);
        }
    }

    ScopedSuspendOtherThreads(const ScopedSuspendOtherThreads&) = delete;
    ScopedSuspendOtherThreads& operator=(const ScopedSuspendOtherThreads&) = delete;

private:
    static constexpr size_t kMaxThreads = 256;
    HANDLE m_threads[kMaxThreads]{};
    size_t m_count = 0;
};

// Raw lock-free code write helper (safe to call while other threads are suspended)
void WriteCodeUnchecked(uintptr_t addr, const void* data, size_t len) {
    DWORD oldProt = 0;
    if (VirtualProtect(reinterpret_cast<LPVOID>(addr), len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        std::memcpy(reinterpret_cast<void*>(addr), data, len);
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), len);
        DWORD dummy = 0;
        VirtualProtect(reinterpret_cast<LPVOID>(addr), len, oldProt, &dummy);
    }
}

void WriteDataUnchecked(uintptr_t addr, const void* data, size_t len) {
    std::memcpy(reinterpret_cast<void*>(addr), data, len);
}

} // namespace

P5SHighFpsEngine& P5SHighFpsEngine::Get() {
    static P5SHighFpsEngine instance;
    return instance;
}

bool P5SHighFpsEngine::Initialize(int initialTargetFps) {
    if (m_status.initialized) {
        return true;
    }

    LARGE_INTEGER freq = {};
    QueryPerformanceFrequency(&freq);
    m_qpcFreq = freq.QuadPart;

    if (!m_simHiResTimer) {
        HANDLE hTimer = CreateWaitableTimerExW(nullptr, nullptr, kSimCreateWaitableTimerHighRes, TIMER_ALL_ACCESS);
        if (!hTimer) {
            hTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }
        m_simHiResTimer = hTimer;
    }

    const auto mod = core::memory::GetMainModuleInfo();
    if (!mod) {
        m_status.statusMessage = "Failed to query game.exe module info.";
        return false;
    }

    m_base = mod->base;
    m_caveStart = m_base + kRvaCodeCave;

    if (mod->timeDateStamp != kExpectedTimestamp) {
        m_status.supportedVersion = false;
        m_status.statusMessage = "Unsupported game.exe version (expected Steam v1.03 / 0x6152B712).";
        core::LogWarn("[HighFpsEngine] %s (got 0x%08X)", m_status.statusMessage.c_str(), mod->timeDateStamp);
        return false;
    }
    m_status.supportedVersion = true;

    // Verify SetFrameRate prologue before touching anything
    uint8_t sfrBuf[sizeof(kSetFrameRateOrig)] = {};
    if (!core::memory::SafeReadBytes(m_base + kRvaSetFrameRate, sfrBuf, sizeof(sfrBuf)) ||
        std::memcmp(sfrBuf, kSetFrameRateOrig, sizeof(kSetFrameRateOrig)) != 0) {
        m_status.statusMessage = "SetFrameRate signature mismatch (already patched by another tool?).";
        core::LogWarn("[HighFpsEngine] %s", m_status.statusMessage.c_str());
        return false;
    }

    // Verify App::UpdateFrameDeltaTime (+0x4C3640) prologue for simulation-thread hook
    uint8_t dtBuf[sizeof(kUpdateFrameDeltaTimeOrig)] = {};
    if (!core::memory::SafeReadBytes(m_base + kRvaUpdateFrameDeltaTime, dtBuf, sizeof(dtBuf)) ||
        std::memcmp(dtBuf, kUpdateFrameDeltaTimeOrig, sizeof(kUpdateFrameDeltaTimeOrig)) != 0) {
        m_status.statusMessage = "App::UpdateFrameDeltaTime (+0x4C3640) signature mismatch.";
        core::LogWarn("[HighFpsEngine] %s", m_status.statusMessage.c_str());
        return false;
    }

    // Verify code cave int3 padding is clean (all 0xCC)
    std::vector<uint8_t> caveCheck(kCodeCaveSize);
    if (!core::memory::SafeReadBytes(m_caveStart, caveCheck.data(), caveCheck.size()) ||
        !std::all_of(caveCheck.begin(), caveCheck.end(), [](uint8_t b) { return b == 0xCC; })) {
        m_status.statusMessage = "Code cave at +0x96000 is not empty (another FPS patcher active?).";
        core::LogWarn("[HighFpsEngine] %s", m_status.statusMessage.c_str());
        return false;
    }

    // Capture original frame globals
    ReadLiveGlobals(m_origDivisor, m_origFpsInt, m_origFpsFloat);
    if (m_origDivisor <= 0) m_origDivisor = 1;
    if (m_origFpsInt <= 0) m_origFpsInt = 60;
    if (m_origFpsFloat <= 1.0f) m_origFpsFloat = 60.0f;

    const int seedFps = (initialTargetFps > 60) ? std::clamp(initialTargetFps, 61, 360) : 120;

    if (!WriteInitialCodeCave(seedFps)) {
        m_status.statusMessage = "Failed to write code cave stubs.";
        return false;
    }

    if (!BuildPatches()) {
        m_status.statusMessage = "Failed to build high-FPS memory patches.";
        return false;
    }

    // Install zero-allocation Code-Cave Direct Hook on App::UpdateFrameDeltaTime (+0x4C3640).
    // Avoids MinHook's +-512MB VirtualAlloc search around 0x140000000 which can fail with
    // MH_ERROR_MEMORY_ALLOC (status=9) when RTSS/DX11/game heaps occupy low address space!
    {
        auto simHookBytes = MakeJmp(m_base + kRvaUpdateFrameDeltaTime, CaveUpdateDtRelay());
        simHookBytes.push_back(0x90); // pad 6-byte prologue (push rbx ; sub rsp, 20h)
        m_origUpdateFrameDeltaTime = reinterpret_cast<FnUpdateFrameDeltaTime>(CaveUpdateDtOrig());
        {
            ScopedSuspendOtherThreads freeze;
            WriteCodeUnchecked(m_base + kRvaUpdateFrameDeltaTime, simHookBytes.data(), simHookBytes.size());
        }
        m_simHookInstalled = true;
    }

    m_status.simHookActive = true;
    m_status.initialized = true;
    m_status.statusMessage = "Steam v1.03 Sim-Synced High-FPS Engine Ready.";
    core::LogInfo(
        "[HighFpsEngine] Initialized! SimHook=+0x4C3640 (CodeCave Direct) | Step sites: %zu/%zu | FixedOne: %zu/%zu | Gauges: %zu/10 | Camera: %zu/4 | VfxWin: %zu/2 | AnimTiming: %zu/4 | Total patches: %zu",
        m_status.verifiedStepSites, m_status.totalStepSites,
        m_status.verifiedFixedOneSites, m_status.totalFixedOneSites,
        m_status.verifiedGaugeSites, m_status.verifiedCameraSites,
        m_status.verifiedVfxWindowSites, m_status.verifiedAnimTimingSites,
        m_status.totalPatches
    );
    return true;
}

void P5SHighFpsEngine::Shutdown() {
    if (m_status.initialized && m_status.active) {
        SetEnabled(false, 60);
    }
    if (m_simHookInstalled) {
        {
            ScopedSuspendOtherThreads freeze;
            WriteCodeUnchecked(m_base + kRvaUpdateFrameDeltaTime, kUpdateFrameDeltaTimeOrig, 6);
        }
        m_simHookInstalled = false;
        m_origUpdateFrameDeltaTime = nullptr;
    }
    if (m_simHiResTimer) {
        CloseHandle(static_cast<HANDLE>(m_simHiResTimer));
        m_simHiResTimer = nullptr;
    }
    m_simNextDeadlineQpc = 0.0;
    m_simThreadBoosted = false;
    m_patches.clear();
    m_status.simHookActive = false;
    m_status.initialized = false;
    m_status.active = false;
}

HighFpsEngineStatus P5SHighFpsEngine::GetStatus() const {
    HighFpsEngineStatus snap = m_status;
    snap.liveStep = m_liveStep.load(std::memory_order_relaxed);
    snap.liveSimFps = m_liveSimFps.load(std::memory_order_relaxed);
    snap.effectiveSpeed = m_effectiveSpeed.load(std::memory_order_relaxed);
    snap.simTickCount = m_simTickCount.load(std::memory_order_relaxed);
    return snap;
}

void P5SHighFpsEngine::SetExternalPacerActive(bool active) {
    const bool prev = m_cfgExternalPacer.exchange(active, std::memory_order_acq_rel);
    if (prev != active) {
        m_resetSimPacer.store(true, std::memory_order_release);
    }
    if (m_caveWritten && m_cfgActive.load(std::memory_order_acquire)) {
        const int target = m_cfgTargetFps.load(std::memory_order_relaxed);
        const int32_t pacerFps = active ? 1000 : std::max(target, 60);
        *reinterpret_cast<volatile int32_t*>(CavePacerFps()) = pacerFps;
    }
}

bool P5SHighFpsEngine::ReadLiveGlobals(int& outDivisor, int& outCapInt, float& outCapFloat) const {
    if (m_base == 0) return false;
    return core::memory::SafeReadBytes(m_base + kRvaDivisor, reinterpret_cast<uint8_t*>(&outDivisor), sizeof(int)) &&
           core::memory::SafeReadBytes(m_base + kRvaFpsInt, reinterpret_cast<uint8_t*>(&outCapInt), sizeof(int)) &&
           core::memory::SafeReadBytes(m_base + kRvaFpsFloat, reinterpret_cast<uint8_t*>(&outCapFloat), sizeof(float));
}

bool P5SHighFpsEngine::WriteInitialCodeCave(int seedFps) {
    // Make the 4KB page containing +0x96000 RWX so live floats/stubs inside the cave stay writable
    DWORD oldProt = 0;
    const uintptr_t pageAddr = m_caveStart & ~uintptr_t(0xFFF);
    if (!VirtualProtect(reinterpret_cast<LPVOID>(pageAddr), 0x1000, PAGE_EXECUTE_READWRITE, &oldProt)) {
        core::LogError("[HighFpsEngine] VirtualProtect failed on code cave page 0x%llX", static_cast<unsigned long long>(pageAddr));
        return false;
    }

    auto writeCave = [](uintptr_t addr, const std::vector<uint8_t>& bytes) {
        std::memcpy(reinterpret_cast<void*>(addr), bytes.data(), bytes.size());
    };

    // 1. movss xmmN, [rip+step] ; ret thunks
    for (int reg : kThunkRegisters) {
        const uintptr_t at = CaveThunk(reg);
        std::vector<uint8_t> t = { 0xF3 };
        if (reg >= 8) t.push_back(0x44);
        t.push_back(0x0F);
        t.push_back(0x10);
        t.push_back(static_cast<uint8_t>(((reg & 7) << 3) | 5));
        AppendRel32(t, at + t.size() + 4, CaveStep());
        t.push_back(0xC3);
        writeCave(at, t);
    }

    // 2. Frame counter (u64 = 0)
    const uint64_t zero64 = 0;
    std::memcpy(reinterpret_cast<void*>(CaveFrameCount()), &zero64, 8);

    // 3. ReturnOne stub: mov eax, 1 ; ret
    writeCave(CaveReturnOne(), { 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3 });

    // 4. Eye blink stub: mov r8d, [divisor] ; ret
    {
        std::vector<uint8_t> s = { 0x44, 0x8B, 0x05 };
        AppendRel32(s, CaveBlink() + 7, m_base + kRvaDivisor);
        s.push_back(0xC3);
        writeCave(CaveBlink(), s);
    }

    // 5. UI fixed-step stub: movss xmm1, [rdx+38h] ; mulss xmm1, [step] ; ret
    {
        std::vector<uint8_t> s = { 0xF3, 0x0F, 0x10, 0x4A, 0x38, 0xF3, 0x0F, 0x59, 0x0D };
        AppendRel32(s, CaveUiStep() + 13, CaveStep());
        s.push_back(0xC3);
        writeCave(CaveUiStep(), s);
    }

    // 6. Constants
    const int32_t constOne = 1;
    const float float05 = 0.5f;
    const float float15 = 1.5f;
    const float shortMax = 2.0f;
    const float floatZero = 0.0f;
    std::memcpy(reinterpret_cast<void*>(CaveFloat05()), &float05, 4);
    std::memcpy(reinterpret_cast<void*>(CaveFloat15()), &float15, 4);
    std::memcpy(reinterpret_cast<void*>(CaveConstOne()), &constOne, 4);
    std::memcpy(reinterpret_cast<void*>(CaveShortMotionMax()), &shortMax, 4);
    std::memcpy(reinterpret_cast<void*>(CaveFloatZero()), &floatZero, 4);

    // 6b. Cloth / hair / spring-bone 60Hz substep stub (at +0x0C0, max 64 bytes):
    //     Replaces `call floorf` at +0xDF1D47 where xmm0 = dt_sec*60.0f + 0.5f.
    //     For 0 < dt_sec*60 < 1.0 (every high-FPS preset >60 FPS), returns exact 60Hz float(g_Divisor)
    //     so cloth never freezes at >120 FPS and never runs 2x fast at 120 FPS.
    {
        const uintptr_t a = CaveClothSteps();
        std::vector<uint8_t> s;
        auto emitRel8 = [&](uint8_t opcode) -> size_t {
            s.push_back(opcode);
            const size_t pos = s.size();
            s.push_back(0x00);
            return pos;
        };
        auto patchRel8 = [&](size_t pos, size_t target) {
            const intptr_t disp = static_cast<intptr_t>(target) - static_cast<intptr_t>(pos + 1);
            s[pos] = static_cast<uint8_t>(static_cast<int8_t>(disp));
        };

        // comiss xmm0, [CaveFloat05] ; jbe ret_zero
        s.insert(s.end(), { 0x0F, 0x2F, 0x05 });
        AppendRel32(s, a + s.size() + 4, CaveFloat05());
        const size_t jRetZero = emitRel8(0x76);

        // comiss xmm0, [CaveFloat15] ; jae orig_floorf
        s.insert(s.end(), { 0x0F, 0x2F, 0x05 });
        AppendRel32(s, a + s.size() + 4, CaveFloat15());
        const size_t jOrigFloor = emitRel8(0x73);

        // mov eax, [g_Divisor] ; xorps xmm0, xmm0 ; cvtsi2ss xmm0, eax ; ret
        s.insert(s.end(), { 0x8B, 0x05 });
        AppendRel32(s, a + s.size() + 4, m_base + kRvaDivisor);
        s.insert(s.end(), { 0x0F, 0x57, 0xC0, 0xF3, 0x0F, 0x2A, 0xC0, 0xC3 });

        // ret_zero: xorps xmm0, xmm0 ; ret
        const size_t offRetZero = s.size();
        s.insert(s.end(), { 0x0F, 0x57, 0xC0, 0xC3 });

        // orig_floorf: jmp floorf (+0x35B93)
        const size_t offOrigFloor = s.size();
        s.push_back(0xE9);
        AppendRel32(s, a + s.size() + 4, m_base + kRvaFloorfThunk);

        patchRel8(jRetZero, offRetZero);
        patchRel8(jOrigFloor, offOrigFloor);
        writeCave(a, s);
    }

    // 6c. Per-actor byte timers & timed bit-flag stubs (at +0x140 & +0x180, max 64 bytes each):
    //     Replace `cvttss2si r11, xmm0/xmm1` at +0x1633BA & +0x11A552 where xmmN = step + 0.5f.
    //     Preserves all caller registers except r11; emits exact 60Hz g_Divisor for 0 < step < 1.0.
    auto writeActorTimerStub = [&](uintptr_t a, int xmmReg) {
        std::vector<uint8_t> s;
        auto emitRel8 = [&](uint8_t opcode) -> size_t {
            s.push_back(opcode);
            const size_t pos = s.size();
            s.push_back(0x00);
            return pos;
        };
        auto patchRel8 = [&](size_t pos, size_t target) {
            const intptr_t disp = static_cast<intptr_t>(target) - static_cast<intptr_t>(pos + 1);
            s[pos] = static_cast<uint8_t>(static_cast<int8_t>(disp));
        };
        const uint8_t comissModRm = (xmmReg == 0) ? 0x05 : 0x0D;
        const uint8_t cvtModRm    = (xmmReg == 0) ? 0xD8 : 0xD9;

        // comiss xmmN, [CaveFloat05] ; jbe ret_zero
        s.insert(s.end(), { 0x0F, 0x2F, comissModRm });
        AppendRel32(s, a + s.size() + 4, CaveFloat05());
        const size_t jRetZero = emitRel8(0x76);

        // comiss xmmN, [CaveFloat15] ; jae do_orig
        s.insert(s.end(), { 0x0F, 0x2F, comissModRm });
        AppendRel32(s, a + s.size() + 4, CaveFloat15());
        const size_t jDoOrig = emitRel8(0x73);

        // mov r11d, [g_Divisor] ; ret
        s.insert(s.end(), { 0x44, 0x8B, 0x1D });
        AppendRel32(s, a + s.size() + 4, m_base + kRvaDivisor);
        s.push_back(0xC3);

        // ret_zero: xor r11d, r11d ; ret
        const size_t offRetZero = s.size();
        s.insert(s.end(), { 0x45, 0x31, 0xDB, 0xC3 });

        // do_orig: cvttss2si r11, xmmN ; ret
        const size_t offDoOrig = s.size();
        s.insert(s.end(), { 0xF3, 0x4C, 0x0F, 0x2C, cvtModRm, 0xC3 });

        patchRel8(jRetZero, offRetZero);
        patchRel8(jDoOrig, offDoOrig);
        writeCave(a, s);
    };
    writeActorTimerStub(CaveActorTimer0(), 0);
    writeActorTimerStub(CaveActorTimer1(), 1);

    // 7. Short motion & Baton-Touch-only comic spark snapping stub (at +0x380, max 128 bytes):
    //    - ALWAYS snaps 0 < length <= 2.0f (e.g. 2-frame Persona showcase loop pose).
    //    - ONLY while Baton Touch is active (bit 26 = 0x04000000 of [*(m_base+0x2356FA8) + 0x30],
    //      set exclusively by CBatonTouch::Execute at +0x42EAC8), snaps 51/81-frame clips in slots
    //      [80..110) so the stepped comic starburst & clap-hands flash evaluate cleanly on integer
    //      60Hz keyframes (eliminating half-frame A-B-A-B doubling / lowered perceived opacity)
    //      WITHOUT snapping combat attacks (e.g. Ryuji Y 1st hit) or exploration (Shibuya jump-down)!
    {
        const uintptr_t a = CaveShortMotion();
        std::vector<uint8_t> s;
        auto emitRel8 = [&](uint8_t opcode) -> size_t {
            s.push_back(opcode);
            const size_t pos = s.size();
            s.push_back(0x00);
            return pos;
        };
        auto patchRel8 = [&](size_t pos, size_t target) {
            const intptr_t disp = static_cast<intptr_t>(target) - static_cast<intptr_t>(pos + 1);
            s[pos] = static_cast<uint8_t>(static_cast<int8_t>(disp));
        };

        // mov ecx, [rax+20h]
        s.insert(s.end(), { 0x8B, 0x48, 0x20 });
        // cmp ecx, 80 ; jb len2
        s.insert(s.end(), { 0x83, 0xF9, kSnapOwnerFrom });
        const size_t jJbLen2 = emitRel8(0x72);
        // cmp ecx, 110 ; jae len2
        s.insert(s.end(), { 0x83, 0xF9, kSnapOwnerTo });
        const size_t jJaeLen2 = emitRel8(0x73);
        // push rdx
        s.push_back(0x52);
        // mov rdx, qword ptr [rip + (m_base + kRvaGameFlagsPtr)]
        s.insert(s.end(), { 0x48, 0x8B, 0x15 });
        AppendRel32(s, a + s.size() + 4, m_base + kRvaGameFlagsPtr);
        // test rdx, rdx ; je pop_len2
        s.insert(s.end(), { 0x48, 0x85, 0xD2 });
        const size_t jNullFlags = emitRel8(0x74);
        // test dword ptr [rdx+30h], 0x04000000 (bit 26 = IsBatonTouchActive) ; je pop_len2
        s.insert(s.end(), { 0xF7, 0x42, 0x30, 0x00, 0x00, 0x00, 0x04 });
        const size_t jNotBaton = emitRel8(0x74);
        // cvttss2si edx, dword ptr [rbx+114h]
        s.insert(s.end(), { 0xF3, 0x0F, 0x2C, 0x93, 0x14, 0x01, 0x00, 0x00 });
        // cmp edx, 51 ; je yes
        s.insert(s.end(), { 0x83, 0xFA, kSnapLength1 });
        const size_t jLen51 = emitRel8(0x74);
        // cmp edx, 81 ; je yes
        s.insert(s.end(), { 0x83, 0xFA, kSnapLength2 });
        const size_t jLen81 = emitRel8(0x74);

        // pop_len2: pop rdx
        const size_t offPopLen2 = s.size();
        s.push_back(0x5A);

        // len2: movss xmm1, [rbx+114h]
        const size_t offLen2 = s.size();
        s.insert(s.end(), { 0xF3, 0x0F, 0x10, 0x8B, 0x14, 0x01, 0x00, 0x00 });
        // comiss xmm1, [2.0f] ; ja orig
        s.insert(s.end(), { 0x0F, 0x2F, 0x0D });
        AppendRel32(s, a + s.size() + 4, CaveShortMotionMax());
        const size_t jJaOrig = emitRel8(0x77);
        // comiss xmm1, [0.0f] ; jbe orig
        s.insert(s.end(), { 0x0F, 0x2F, 0x0D });
        AppendRel32(s, a + s.size() + 4, CaveFloatZero());
        const size_t jJbeOrig = emitRel8(0x76);

        // snap: movss xmm1, [rbx+0B8h] ; jmp kRvaMotionTimeSnap
        const size_t offSnap = s.size();
        s.insert(s.end(), { 0xF3, 0x0F, 0x10, 0x8B, 0xB8, 0x00, 0x00, 0x00 });
        s.push_back(0xE9);
        AppendRel32(s, a + s.size() + 4, m_base + kRvaMotionTimeSnap);

        // yes: pop rdx ; jmp snap
        const size_t offYes = s.size();
        s.push_back(0x5A);
        const size_t jJmpSnap = emitRel8(0xEB);

        // orig: cmp ecx, 6Eh ; jmp kRvaMotionTimeCont
        const size_t offOrig = s.size();
        s.insert(s.end(), { 0x83, 0xF9, 0x6E });
        s.push_back(0xE9);
        AppendRel32(s, a + s.size() + 4, m_base + kRvaMotionTimeCont);

        patchRel8(jJbLen2,    offLen2);
        patchRel8(jJaeLen2,   offLen2);
        patchRel8(jNullFlags, offPopLen2);
        patchRel8(jNotBaton,  offPopLen2);
        patchRel8(jLen51,     offYes);
        patchRel8(jLen81,     offYes);
        patchRel8(jJaOrig,    offOrig);
        patchRel8(jJbeOrig,   offOrig);
        patchRel8(jJmpSnap,   offSnap);

        writeCave(a, s);
    }

    // 8. Gauge duration stub: cvtdq2ps xmm0, xmm0 ; mulss xmm0, [liveFps/60] ; divss xmm6, xmm0 ; ret
    {
        std::vector<uint8_t> s = { 0x0F, 0x5B, 0xC0, 0xF3, 0x0F, 0x59, 0x05 };
        AppendRel32(s, CaveGauge() + s.size() + 4, CaveFpsRatio());
        s.insert(s.end(), { 0xF3, 0x0F, 0x5E, 0xF0, 0xC3 });
        writeCave(CaveGauge(), s);
    }

    // 8b. Detached/child Katana VFX speed-scale fix (+0x205B1A -> prop 0x96058F5A):
    //     movss xmm6, dword ptr [rax+3Ch] ; mulss xmm6, [rip + CaveFpsRatio] ; ret
    {
        const uintptr_t a = CaveVfxPropSpeed();
        std::vector<uint8_t> s = { 0xF3, 0x0F, 0x10, 0x70, 0x3C, 0xF3, 0x0F, 0x59, 0x35 };
        AppendRel32(s, a + s.size() + 4, CaveFpsRatio());
        s.push_back(0xC3);
        writeCave(a, s);
    }

    // 9. Lock-on camera dead zone stub: mulss xmm2, xmm12 ; mulss xmm2, [step] ; ret
    {
        std::vector<uint8_t> s = { 0xF3, 0x41, 0x0F, 0x59, 0xD4, 0xF3, 0x0F, 0x59, 0x15 };
        AppendRel32(s, CaveLockOn() + s.size() + 4, CaveStep());
        s.push_back(0xC3);
        writeCave(CaveLockOn(), s);
    }

    // 9b. Vantage Point (lamp post / chandelier / cover) Pitch speed fix:
    //     mulss xmm1, [step] ; jmp 0x140084CED
    {
        const uintptr_t a = CaveVantagePitch();
        std::vector<uint8_t> s = { 0xF3, 0x0F, 0x59, 0x0D };
        AppendRel32(s, a + s.size() + 4, CaveStep());
        s.push_back(0xE9);
        AppendRel32(s, a + s.size() + 4, m_base + kRvaVantagePitchTarget);
        writeCave(a, s);
    }

    // 9c. Vantage Point (lamp post / chandelier / cover) Yaw speed fix:
    //     mulss xmm1, [step] ; jmp 0x140024CC1
    {
        const uintptr_t a = CaveVantageYaw();
        std::vector<uint8_t> s = { 0xF3, 0x0F, 0x59, 0x0D };
        AppendRel32(s, a + s.size() + 4, CaveStep());
        s.push_back(0xE9);
        AppendRel32(s, a + s.size() + 4, m_base + kRvaVantageYawTarget);
        writeCave(a, s);
    }

    // 9d. Aiming Yaw speed fix:
    //     mulss xmm2, [step] ; jmp 0x140081EC1
    {
        const uintptr_t a = CaveAimYaw();
        std::vector<uint8_t> s = { 0xF3, 0x0F, 0x59, 0x15 };
        AppendRel32(s, a + s.size() + 4, CaveStep());
        s.push_back(0xE9);
        AppendRel32(s, a + s.size() + 4, m_base + kRvaAimYawTarget);
        writeCave(a, s);
    }

    // 9e. Aiming Turn Rate speed fix:
    //     sub rsp, 28h ; call 0x140066DE7 ; mulss xmm0, [step] ; add rsp, 28h ; ret
    {
        const uintptr_t a = CaveAimTurnRate();
        std::vector<uint8_t> s = { 0x48, 0x83, 0xEC, 0x28, 0xE8 };
        AppendRel32(s, a + s.size() + 4, m_base + kRvaAimTurnRateTarget);
        s.insert(s.end(), { 0xF3, 0x0F, 0x59, 0x05 });
        AppendRel32(s, a + s.size() + 4, CaveStep());
        s.insert(s.end(), { 0x48, 0x83, 0xC4, 0x28, 0xC3 });
        writeCave(a, s);
    }

    // 9f. Attack VFX timeline trigger-window stubs (EFLAGS-preserving! 1.02f safety margin):
    //     movss xmm0/xmm1, [rip + CaveVfxWindowMul] ; ret
    {
        const float vfxWindowMul = 1.02f;
        std::memcpy(reinterpret_cast<void*>(CaveVfxWindowMul()), &vfxWindowMul, 4);

        const uintptr_t a0 = CaveVfxWindow0();
        std::vector<uint8_t> s0 = { 0xF3, 0x0F, 0x10, 0x05 };
        AppendRel32(s0, a0 + s0.size() + 4, CaveVfxWindowMul());
        s0.push_back(0xC3);
        writeCave(a0, s0);

        const uintptr_t a1 = CaveVfxWindow1();
        std::vector<uint8_t> s1 = { 0xF3, 0x0F, 0x10, 0x0D };
        AppendRel32(s1, a1 + s1.size() + 4, CaveVfxWindowMul());
        s1.push_back(0xC3);
        writeCave(a1, s1);
    }

    // 9g. Zero-allocation direct trampoline + 64-bit relay for App::UpdateFrameDeltaTime (+0x4C3640):
    //     CaveUpdateDtOrig  (+0x360): push rbx ; sub rsp, 20h ; jmp (m_base + 0x4C3646)
    //     CaveUpdateDtRelay (+0x370): jmp qword ptr [rip + 0] ; dq &DetourUpdateFrameDeltaTime
    {
        const uintptr_t aOrig = CaveUpdateDtOrig();
        std::vector<uint8_t> sOrig(kUpdateFrameDeltaTimeOrig, kUpdateFrameDeltaTimeOrig + 6);
        sOrig.push_back(0xE9);
        AppendRel32(sOrig, aOrig + sOrig.size() + 4, m_base + kRvaUpdateFrameDeltaTime + 6);
        writeCave(aOrig, sOrig);

        const uintptr_t aRelay = CaveUpdateDtRelay();
        std::vector<uint8_t> sRelay = { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 };
        const uint64_t detourAddr = reinterpret_cast<uint64_t>(&P5SHighFpsEngine::DetourUpdateFrameDeltaTime);
        uint8_t addrBytes[8];
        std::memcpy(addrBytes, &detourAddr, 8);
        sRelay.insert(sRelay.end(), addrBytes, addrBytes + 8);
        writeCave(aRelay, sRelay);
    }

    // 10. Seed step/ratio, live target FPS slots, native pacer ceiling & SetFrameRate interception stub
    const float step = 60.0f / static_cast<float>(seedFps);
    const float ratio = static_cast<float>(seedFps) / 60.0f;
    const int32_t targetInt = seedFps;
    const float targetFloat = static_cast<float>(seedFps);
    const int32_t pacerFps = m_cfgExternalPacer.load(std::memory_order_relaxed) ? 1000 : seedFps;
    std::vector<uint8_t> sfrStub;
    BuildSetFrameRateStub(sfrStub);

    std::memcpy(reinterpret_cast<void*>(CaveStep()), &step, 4);
    std::memcpy(reinterpret_cast<void*>(CaveFpsRatio()), &ratio, 4);
    std::memcpy(reinterpret_cast<void*>(CaveTargetFpsInt()), &targetInt, 4);
    std::memcpy(reinterpret_cast<void*>(CaveTargetFpsFloat()), &targetFloat, 4);
    std::memcpy(reinterpret_cast<void*>(CavePacerFps()), &pacerFps, 4);
    writeCave(CaveSetFrameRate(), sfrStub);

    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(m_caveStart), kCodeCaveSize);
    m_caveWritten = true;
    return true;
}

void P5SHighFpsEngine::BuildSetFrameRateStub(std::vector<uint8_t>& outStub) const {
    // Dynamic SetFrameRate replacement (35 bytes at +0x100):
    // Reads CaveTargetFpsInt & CaveTargetFpsFloat live so fast-path FPS switches (e.g. 120 -> 180/240)
    // immediately stay synchronized across every scene/battle/cutscene transition without code rewrites!
    outStub.clear();
    const uintptr_t a = CaveSetFrameRate();

    // mov dword ptr [rip + g_Divisor], 1
    outStub.insert(outStub.end(), { 0xC7, 0x05 });
    AppendRel32(outStub, a + outStub.size() + 8, m_base + kRvaDivisor);
    AppendInt32(outStub, 1);

    // mov eax, dword ptr [rip + CaveTargetFpsInt] ; mov dword ptr [rip + g_FpsInt], eax
    outStub.insert(outStub.end(), { 0x8B, 0x05 });
    AppendRel32(outStub, a + outStub.size() + 4, CaveTargetFpsInt());
    outStub.insert(outStub.end(), { 0x89, 0x05 });
    AppendRel32(outStub, a + outStub.size() + 4, m_base + kRvaFpsInt);

    // mov eax, dword ptr [rip + CaveTargetFpsFloat] ; mov dword ptr [rip + g_FpsFloat], eax
    outStub.insert(outStub.end(), { 0x8B, 0x05 });
    AppendRel32(outStub, a + outStub.size() + 4, CaveTargetFpsFloat());
    outStub.insert(outStub.end(), { 0x89, 0x05 });
    AppendRel32(outStub, a + outStub.size() + 4, m_base + kRvaFpsFloat);

    // ret
    outStub.push_back(0xC3);
}

bool P5SHighFpsEngine::BuildPatches() {
    m_patches.clear();
    m_status.verifiedStepSites = 0;
    m_status.totalStepSites = 0;
    m_status.verifiedFixedOneSites = 0;
    m_status.totalFixedOneSites = std::size(kFixedOneSites);
    m_status.verifiedGaugeSites = 0;
    m_status.verifiedCameraSites = 0;
    m_status.verifiedVfxWindowSites = 0;
    m_status.verifiedAnimTimingSites = 0;

    // 1. Simulation step sites (cvtsi2ss xmmN, r64 -> call thunk_N)
    for (const auto& grp : kStepGroups) {
        m_status.totalStepSites += grp.count;
        for (size_t i = 0; i < grp.count; ++i) {
            const uintptr_t rva = grp.rvas[i];
            const uintptr_t addr = m_base + rva;
            uint8_t orig[5] = {};
            if (!core::memory::SafeReadBytes(addr, orig, 5) || !IsCvtsi2ss(orig, grp.reg)) {
                core::LogWarn("[HighFpsEngine] Skipped step site +0x%llX (bytes mismatch)", static_cast<unsigned long long>(rva));
                continue;
            }
            m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, CaveThunk(grp.reg)) });
            m_status.verifiedStepSites++;
        }
    }

    // 2. SetFrameRate redirection + native frame pacer ceiling redirection (+0x5BCD02)
    {
        const uintptr_t addr = m_base + kRvaSetFrameRate;
        m_patches.push_back({
            addr,
            { kSetFrameRateOrig, kSetFrameRateOrig + 5 },
            MakeJmp(addr, CaveSetFrameRate())
        });
    }
    {
        const uintptr_t addr = m_base + kRvaNativePacerFps;
        uint8_t orig[6] = {};
        if (core::memory::SafeReadBytes(addr, orig, 6) && std::memcmp(orig, kNativePacerFpsOrig, 6) == 0) {
            std::vector<uint8_t> repl = { 0x8B, 0x05 };
            AppendRel32(repl, addr + 6, CavePacerFps());
            m_patches.push_back({ addr, { orig, orig + 6 }, std::move(repl) });
        } else {
            core::LogWarn("[HighFpsEngine] Skipped NativePacerFps +0x%llX (bytes mismatch)", static_cast<unsigned long long>(kRvaNativePacerFps));
        }
    }

    // Note: kRvaFrameAnchor (+0x5B6297 inside InputUpdate) is intentionally NOT patched anymore!
    // InputUpdate early-returns during loading screens/unfocused windows, which previously froze g_Divisor=0.
    // g_Divisor is now driven unconditionally once per simulation tick inside App::UpdateFrameDeltaTime (+0x4C3640).

    // 3. UI fixed-step animations
    {
        const uintptr_t addr = m_base + kRvaUiFixedStep;
        uint8_t orig[5] = {};
        if (core::memory::SafeReadBytes(addr, orig, 5) && std::memcmp(orig, kUiFixedStepOrig, 5) == 0) {
            m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, CaveUiStep()) });
        }
    }

    // 4. Short looping motions / character switch spark snapping
    {
        const uintptr_t addr = m_base + kRvaMotionTime;
        uint8_t orig[6] = {};
        if (core::memory::SafeReadBytes(addr, orig, 6) && std::memcmp(orig, kMotionTimeOrig, 6) == 0) {
            auto repl = MakeJmp(addr, CaveShortMotion());
            repl.push_back(0x90);
            m_patches.push_back({ addr, { orig, orig + 6 }, std::move(repl) });
        }
    }

    // 5. Gauge durations (HP/SP bars)
    for (uintptr_t rva : kGaugeDurationSites) {
        const uintptr_t addr = m_base + rva;
        uint8_t orig[7] = {};
        if (core::memory::SafeReadBytes(addr, orig, 7) && std::memcmp(orig, kGaugeDurationOrig, 7) == 0) {
            auto repl = MakeCall(addr, CaveGauge());
            repl.push_back(0x66);
            repl.push_back(0x90);
            m_patches.push_back({ addr, { orig, orig + 7 }, std::move(repl) });
            m_status.verifiedGaugeSites++;
        }
    }

    // 6. Lock-on camera dead zone + Vantage Point (lamp post / chandelier / cover) & Aim camera speed sites
    {
        const uintptr_t addr = m_base + kRvaLockOnDeadZone;
        uint8_t orig[5] = {};
        if (core::memory::SafeReadBytes(addr, orig, 5) && std::memcmp(orig, kLockOnDeadZoneOrig, 5) == 0) {
            m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, CaveLockOn()) });
        }
    }
    struct CameraCallSite {
        uintptr_t rva;
        const uint8_t* expected;
        uintptr_t targetStub;
    };
    const CameraCallSite camSites[] = {
        { kRvaVantagePitchCall, kVantagePitchOrig, CaveVantagePitch() },
        { kRvaVantageYawCall,   kVantageYawOrig,   CaveVantageYaw()   },
        { kRvaAimYawCall,       kAimYawOrig,       CaveAimYaw()       },
        { kRvaAimTurnRateCall,  kAimTurnRateOrig,  CaveAimTurnRate()  },
    };
    for (const auto& cs : camSites) {
        const uintptr_t addr = m_base + cs.rva;
        uint8_t orig[5] = {};
        if (core::memory::SafeReadBytes(addr, orig, 5) && std::memcmp(orig, cs.expected, 5) == 0) {
            m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, cs.targetStub) });
            m_status.verifiedCameraSites++;
        } else {
            core::LogWarn("[HighFpsEngine] Skipped camera site +0x%llX (bytes mismatch)", static_cast<unsigned long long>(cs.rva));
        }
    }

    // 7. Integer counter FixedOneSites + eye blink controller
    for (uintptr_t rva : kFixedOneSites) {
        const uintptr_t addr = m_base + rva;
        uint8_t orig[5] = {};
        if (core::memory::SafeReadBytes(addr, orig, 5) && IsDivisorGetterCall(m_base, addr, orig)) {
            m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, CaveReturnOne()) });
            m_status.verifiedFixedOneSites++;
        }
    }
    {
        const uintptr_t addr = m_base + kRvaBlinkFrames;
        uint8_t orig[5] = {};
        if (core::memory::SafeReadBytes(addr, orig, 5) && std::memcmp(orig, kBlinkFramesOrig, 5) == 0) {
            m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, CaveBlink()) });
        }
    }

    // 8. Attack VFX timeline trigger-window fix (UpdateMotionTimeline +0x2054AF & +0x2054E5)
    {
        struct VfxWinSite {
            uintptr_t rva;
            int reg;
            uintptr_t stub;
        };
        const VfxWinSite vfxSites[] = {
            { kRvaVfxWindowNormal, 1, CaveVfxWindow1() },
            { kRvaVfxWindowLoop,   0, CaveVfxWindow0() },
        };
        for (const auto& vs : vfxSites) {
            const uintptr_t addr = m_base + vs.rva;
            uint8_t orig[5] = {};
            if (core::memory::SafeReadBytes(addr, orig, 5) && IsCvtsi2ss(orig, vs.reg)) {
                m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, vs.stub) });
                m_status.verifiedVfxWindowSites++;
            } else {
                core::LogWarn("[HighFpsEngine] Skipped VFX window site +0x%llX (bytes mismatch)", static_cast<unsigned long long>(vs.rva));
            }
        }
    }

    // 9. >120 FPS animation / secondary physics / actor timer / exponential decay fixes
    {
        struct FixedCallSite {
            uintptr_t rva;
            const uint8_t* expected;
            uintptr_t stub;
            const char* name;
        };
        const FixedCallSite animSites[] = {
            { kRvaClothFloorfCall, kClothFloorfOrig, CaveClothSteps(),  "ClothSteps"  },
            { kRvaActorTimer0,     kActorTimer0Orig, CaveActorTimer0(), "ActorTimer0" },
            { kRvaActorTimer1,     kActorTimer1Orig, CaveActorTimer1(), "ActorTimer1" },
        };
        for (const auto& as : animSites) {
            const uintptr_t addr = m_base + as.rva;
            uint8_t orig[5] = {};
            if (core::memory::SafeReadBytes(addr, orig, 5) && std::memcmp(orig, as.expected, 5) == 0) {
                m_patches.push_back({ addr, { orig, orig + 5 }, MakeCall(addr, as.stub) });
                m_status.verifiedAnimTimingSites++;
            } else {
                core::LogWarn("[HighFpsEngine] Skipped %s site +0x%llX (bytes mismatch)", as.name, static_cast<unsigned long long>(as.rva));
            }
        }

        const uintptr_t decayAddr = m_base + kRvaExpDecayRound;
        uint8_t decayOrig[sizeof(kExpDecayOrig)] = {};
        if (core::memory::SafeReadBytes(decayAddr, decayOrig, sizeof(decayOrig)) &&
            std::memcmp(decayOrig, kExpDecayOrig, sizeof(kExpDecayOrig)) == 0) {
            m_patches.push_back({
                decayAddr,
                { decayOrig, decayOrig + sizeof(decayOrig) },
                { kExpDecayRepl, kExpDecayRepl + sizeof(kExpDecayRepl) }
            });
            m_status.verifiedAnimTimingSites++;
        } else {
            core::LogWarn("[HighFpsEngine] Skipped ExpDecay site +0x%llX (bytes mismatch)", static_cast<unsigned long long>(kRvaExpDecayRound));
        }
    }

    // 10. Detached/child Katana VFX speed-scale double-scaling fix (+0x205B1A -> prop 0x96058F5A)
    {
        const uintptr_t addr = m_base + kRvaVfxPropSpeed;
        uint8_t orig[sizeof(kVfxPropSpeedOrig)] = {};
        if (core::memory::SafeReadBytes(addr, orig, sizeof(orig)) &&
            std::memcmp(orig, kVfxPropSpeedOrig, sizeof(kVfxPropSpeedOrig)) == 0) {
            m_patches.push_back({ addr, { orig, orig + sizeof(orig) }, MakeCall(addr, CaveVfxPropSpeed()) });
            core::LogInfo("[HighFpsEngine] Katana VFX speed-scale fix armed (+0x%llX -> prop 0x96058F5A)", static_cast<unsigned long long>(kRvaVfxPropSpeed));
        } else {
            core::LogWarn("[HighFpsEngine] Skipped Katana VFX speed-scale site +0x%llX (bytes mismatch)", static_cast<unsigned long long>(kRvaVfxPropSpeed));
        }
    }

    m_status.totalPatches = m_patches.size();
    return !m_patches.empty();
}

bool P5SHighFpsEngine::SetEnabled(bool enabled, int targetFps) {
    if (!m_status.initialized) {
        return false;
    }

    // Clamp target FPS cleanly to supported high-FPS range (<=60 restores native 60 FPS).
    const bool turnOn = enabled && (targetFps > 60);
    const int effectiveTarget = turnOn ? std::clamp(targetFps, 61, 360) : 60;

    const float seedStep = 60.0f / static_cast<float>(effectiveTarget);
    const float seedRatio = static_cast<float>(effectiveTarget) / 60.0f;

    const int32_t newDivisor = turnOn ? 1 : m_origDivisor;
    const int32_t newCapInt = turnOn ? effectiveTarget : m_origFpsInt;
    const float newCapFloat = turnOn ? static_cast<float>(effectiveTarget) : m_origFpsFloat;
    const int32_t pacerFps = (turnOn && m_cfgExternalPacer.load(std::memory_order_relaxed)) ? 1000 : effectiveTarget;

    // Fast-path: if already active in high-FPS mode and merely retargeting FPS (e.g. 120 -> 144 -> 180 -> 240),
    // update scalar cave/global values atomically WITHOUT suspending game threads (eliminates 50ms click stutter!).
    // CaveSetFrameRate() dynamically loads CaveTargetFpsInt & CaveTargetFpsFloat, so transitions never revert to 120!
    if (m_status.active && turnOn) {
        if (m_status.activeTargetFps == effectiveTarget) {
            return true;
        }
        m_cfgTargetFps.store(effectiveTarget, std::memory_order_release);
        WriteDataUnchecked(CaveStep(), &seedStep, 4);
        WriteDataUnchecked(CaveFpsRatio(), &seedRatio, 4);
        WriteDataUnchecked(CaveTargetFpsInt(), &newCapInt, 4);
        WriteDataUnchecked(CaveTargetFpsFloat(), &newCapFloat, 4);
        WriteDataUnchecked(CavePacerFps(), &pacerFps, 4);
        WriteDataUnchecked(m_base + kRvaFpsInt, &newCapInt, 4);
        WriteDataUnchecked(m_base + kRvaFpsFloat, &newCapFloat, 4);
        m_resetIntegrator.store(true, std::memory_order_release);
        m_resetSimPacer.store(true, std::memory_order_release);
    } else if (!m_status.active && !turnOn) {
        return true;
    } else {
        ScopedSuspendOtherThreads freeze;

        m_cfgActive.store(turnOn, std::memory_order_release);
        m_cfgTargetFps.store(effectiveTarget, std::memory_order_release);
        m_resetIntegrator.store(true, std::memory_order_release);
        m_resetSimPacer.store(true, std::memory_order_release);

        if (turnOn) {
            WriteDataUnchecked(CaveStep(), &seedStep, 4);
            WriteDataUnchecked(CaveFpsRatio(), &seedRatio, 4);
            WriteDataUnchecked(CaveTargetFpsInt(), &newCapInt, 4);
            WriteDataUnchecked(CaveTargetFpsFloat(), &newCapFloat, 4);
            WriteDataUnchecked(CavePacerFps(), &pacerFps, 4);
        }

        for (const auto& p : m_patches) {
            const auto& bytes = turnOn ? p.replacement : p.original;
            WriteCodeUnchecked(p.address, bytes.data(), bytes.size());
        }

        WriteDataUnchecked(m_base + kRvaDivisor, &newDivisor, 4);
        WriteDataUnchecked(m_base + kRvaFpsInt, &newCapInt, 4);
        WriteDataUnchecked(m_base + kRvaFpsFloat, &newCapFloat, 4);
    }

    m_status.active = turnOn;
    m_status.unlimitedMode = false;
    m_status.activeTargetFps = effectiveTarget;
    m_liveStep.store(seedStep, std::memory_order_relaxed);
    m_heartbeatCount = 0;
    m_lastLogQpc = 0;

    m_status.statusMessage = turnOn
        ? ("Active @ " + std::to_string(effectiveTarget) + " FPS (Sim-Synced 1.00x)")
        : "Inactive (Native 60 FPS)";

    core::LogInfo("[HighFpsEngine] Applied state: %s (%d FPS, step=%.5f, patches=%zu)",
                  turnOn ? "ENABLED" : "DISABLED",
                  effectiveTarget,
                  seedStep,
                  m_patches.size());
    return true;
}

void __fastcall P5SHighFpsEngine::DetourUpdateFrameDeltaTime(void* app) {
    auto& self = P5SHighFpsEngine::Get();
    self.PaceSimulationTick();
    if (self.m_origUpdateFrameDeltaTime) {
        self.m_origUpdateFrameDeltaTime(app);
    }
    self.OnSimulationTick();
}

// Replaces game.exe's coarse Sleep()-based simulation pacer (+0x5BCD02) 1-for-1 with a
// microsecond-accurate QPC WaitableTimer + spin-wait pacer RIGHT on the simulation thread.
// Keeps Simulation Thread locked 1:1 with targetFps (exact 120.000/180.000/240.000 Hz,
// bit-exact CaveStep, 1.000x speed, zero VFX drops!) while eliminating ±2ms Sleep() jitter!
// CRITICAL: 100% lock-free (zero mutexes, zero allocations, zero logging).
void P5SHighFpsEngine::NotifyPresentClock(int64_t presentQpc, int targetFps) {
    m_masterPresentFps.store(targetFps, std::memory_order_relaxed);
    m_masterPresentQpc.store(presentQpc, std::memory_order_release);
}

void P5SHighFpsEngine::PaceSimulationTick() {
    if (!m_cfgActive.load(std::memory_order_acquire) ||
        !m_cfgExternalPacer.load(std::memory_order_acquire) ||
        m_qpcFreq <= 0) {
        m_simNextDeadlineQpc = 0.0;
        return;
    }

    const int targetFps = m_cfgTargetFps.load(std::memory_order_relaxed);
    if (targetFps <= 60) {
        m_simNextDeadlineQpc = 0.0;
        return;
    }

    if (!m_simThreadBoosted) {
        // Keep Sim Thread one notch below Render Thread (HIGHEST) so Render Thread always wins ties
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        m_simThreadBoosted = true;
    }

    if (m_resetSimPacer.exchange(false, std::memory_order_acq_rel)) {
        m_simNextDeadlineQpc = 0.0;
    }

    const double qpcFreqD = static_cast<double>(m_qpcFreq);
    const double frameTicksExact = qpcFreqD / static_cast<double>(targetFps);

    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    const double nowD = static_cast<double>(now.QuadPart);

    if (m_simNextDeadlineQpc <= 0.0 || nowD >= m_simNextDeadlineQpc) {
        m_simNextDeadlineQpc = nowD + frameTicksExact;
        return;
    }

    // Gentle lock-free Master-Slave PLL servo: locks Sim Thread phase to +0.10 frame after Render Thread's
    // Present() (~0.83ms @ 120 FPS), giving Sim Thread the full remaining ~7.5ms window before next flip
    // with zero producer-consumer cliff contention!
    const int64_t masterPresentQpc = m_masterPresentQpc.load(std::memory_order_acquire);
    if (masterPresentQpc > 0 &&
        m_masterPresentFps.load(std::memory_order_relaxed) == targetFps &&
        std::fabs(nowD - static_cast<double>(masterPresentQpc)) < frameTicksExact * 3.0) {
        const double desiredAnchor = static_cast<double>(masterPresentQpc) + frameTicksExact * 0.10;
        double phaseErr = std::fmod(m_simNextDeadlineQpc - desiredAnchor, frameTicksExact);
        if (phaseErr > frameTicksExact * 0.5)  phaseErr -= frameTicksExact;
        if (phaseErr < -frameTicksExact * 0.5) phaseErr += frameTicksExact;
        if (std::fabs(phaseErr) > frameTicksExact * 0.03) {
            const double maxStep = frameTicksExact * 0.02;
            const double nudge = std::clamp(phaseErr * 0.15, -maxStep, maxStep);
            m_simNextDeadlineQpc -= nudge;
        }
    }

    const int64_t targetQpc = static_cast<int64_t>(std::llround(m_simNextDeadlineQpc));
    const double remainSec = static_cast<double>(targetQpc - now.QuadPart) / qpcFreqD;

    // Stage 1: Lean high-resolution waitable timer spin cushion (<= 1.0ms) so Sim Thread never fights Render Thread
    const double frameSec = 1.0 / static_cast<double>(targetFps);
    const double spinCushionSec = std::clamp(frameSec * 0.15, 0.0006, 0.0010);
    const double sleepThresholdSec = spinCushionSec + 0.0003;
    if (remainSec > sleepThresholdSec) {
        const double sleepSec = remainSec - spinCushionSec;
        HANDLE hTimer = static_cast<HANDLE>(m_simHiResTimer);
        if (hTimer) {
            LARGE_INTEGER dueTime{};
            dueTime.QuadPart = -static_cast<LONGLONG>(sleepSec * 10000000.0);
            if (dueTime.QuadPart < 0 && SetWaitableTimer(hTimer, &dueTime, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(hTimer, INFINITE);
            }
        }
    }

    // Stage 2: Microsecond QPC spin-wait
    while (true) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= targetQpc) {
            break;
        }
        YieldProcessor();
    }

    const double exitD = static_cast<double>(now.QuadPart);
    if (exitD - m_simNextDeadlineQpc > frameTicksExact * 0.25) {
        m_simNextDeadlineQpc = exitD + frameTicksExact;
    } else {
        m_simNextDeadlineQpc += frameTicksExact;
    }
}

// Runs synchronously at the start of EVERY simulation tick on the game's simulation thread.
// CRITICAL: Must remain 100% lock-free (zero mutexes, zero allocations, zero logging) so
// ScopedSuspendOtherThreads in SetEnabled() can never deadlock!
void P5SHighFpsEngine::OnSimulationTick() {
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    const int64_t nowQpc = now.QuadPart;

    m_lastSimTickQpc.store(nowQpc, std::memory_order_relaxed);
    m_simTickCount.fetch_add(1, std::memory_order_relaxed);

    double rawDtSec = 0.0;
    const bool hadPrev = m_hasPrevSimQpc;
    if (hadPrev && m_qpcFreq > 0 && nowQpc > m_prevSimQpc) {
        rawDtSec = static_cast<double>(nowQpc - m_prevSimQpc) / static_cast<double>(m_qpcFreq);
    }
    m_prevSimQpc = nowQpc;
    m_hasPrevSimQpc = true;

    if (hadPrev && rawDtSec > 0.00005 && rawDtSec <= 0.15) {
        m_emaSimDt = m_emaSimDt * 0.90 + rawDtSec * 0.10;
    }
    const double simFpsD = 1.0 / std::max(m_emaSimDt, 1e-4);
    m_liveSimFps.store(static_cast<float>(simFpsD), std::memory_order_relaxed);

    if (!m_cfgActive.load(std::memory_order_acquire) || !m_caveWritten) {
        m_liveStep.store(1.0f, std::memory_order_relaxed);
        m_effectiveSpeed.store(static_cast<float>(simFpsD / 60.0), std::memory_order_relaxed);
        return;
    }

    const int targetFps = m_cfgTargetFps.load(std::memory_order_relaxed);
    if (targetFps <= 60) {
        return;
    }
    const double baseStep = 60.0 / static_cast<double>(targetFps);

    if (m_resetIntegrator.exchange(false, std::memory_order_acq_rel)) {
        m_emaSimDt = 1.0 / static_cast<double>(targetFps);
        m_tickAcc = 0;
        m_adaptiveSpeedActive = false;
        m_liveStep.store(static_cast<float>(baseStep), std::memory_order_relaxed);
        m_effectiveSpeed.store(1.0f, std::memory_order_relaxed);
        return;
    }

    // Hybrid Locked / Adaptive Real-Time Speed Guard:
    // - When simulation keeps pace with targetFps (normal locked state), hold BIT-EXACT CaveStep,
    //   CaveFpsRatio, and integer 60Hz tick cadence (zero jitter, 100% deterministic across all 9 presets).
    // - If a sustained CPU/GPU/refresh bottleneck drops simFps below targetFps*0.95, smoothly adapt
    //   CaveStep / CaveFpsRatio / 60Hz tick cadence to actual simFps so slow-motion can NEVER occur!
    const double targetFpsD = static_cast<double>(targetFps);
    if (!m_adaptiveSpeedActive) {
        if (simFpsD < targetFpsD * 0.95) {
            m_adaptiveSpeedActive = true;
        }
    } else {
        if (simFpsD >= targetFpsD * 0.975) {
            m_adaptiveSpeedActive = false;
        }
    }

    const double effectiveFpsD = m_adaptiveSpeedActive
        ? std::clamp(simFpsD, 30.0, targetFpsD)
        : targetFpsD;
    const double activeStep = 60.0 / effectiveFpsD;

    const uint32_t stepTicks = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround(activeStep * static_cast<double>(kTickFixedDenominator))),
        1u,
        kTickFixedDenominator * 2u
    );
    uint32_t emitDivisor = 1u;
    if (hadPrev && rawDtSec > 0.10) {
        m_tickAcc = 0u;
        emitDivisor = 1u;
    } else {
        m_tickAcc += stepTicks;
        emitDivisor = m_tickAcc / kTickFixedDenominator;
        m_tickAcc %= kTickFixedDenominator;
    }

    const float fStep = static_cast<float>(activeStep);
    const float fRatio = static_cast<float>(effectiveFpsD / 60.0);

    *reinterpret_cast<volatile float*>(CaveStep()) = fStep;
    *reinterpret_cast<volatile float*>(CaveFpsRatio()) = fRatio;
    *reinterpret_cast<volatile int32_t*>(m_base + kRvaDivisor) = static_cast<int32_t>(emitDivisor);

    // Keep g_FpsInt (+0x2284508) and g_FpsFloat (+0x228450C) strictly synchronized so
    // GetFpsInt()/GetFpsFloat() consumers (actor step, slow-mo, timers) never drift or revert to 120.
    // Under Native Pacer, keep them locked at targetFps so game.exe's pacer never ratchets down!
    const bool extPacer = m_cfgExternalPacer.load(std::memory_order_relaxed);
    const int32_t desiredCapInt = (extPacer && m_adaptiveSpeedActive)
        ? std::clamp<int32_t>(static_cast<int32_t>(std::lround(effectiveFpsD)), 30, targetFps)
        : static_cast<int32_t>(targetFps);
    auto* pFpsInt = reinterpret_cast<volatile int32_t*>(m_base + kRvaFpsInt);
    auto* pFpsFloat = reinterpret_cast<volatile float*>(m_base + kRvaFpsFloat);
    if (*pFpsInt != desiredCapInt) {
        *pFpsInt = desiredCapInt;
        *pFpsFloat = static_cast<float>(desiredCapInt);
    }

    m_liveStep.store(fStep, std::memory_order_relaxed);
    m_effectiveSpeed.store(static_cast<float>((simFpsD * activeStep) / 60.0), std::memory_order_relaxed);
}

void P5SHighFpsEngine::OnPresentWatchdog(float presentFps, float onePercentLowFps, float minMs, float maxMs, float presentCallMs) {
    if (!m_status.initialized || !m_cfgActive.load(std::memory_order_relaxed) || m_qpcFreq <= 0) {
        return;
    }

    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    const int64_t nowQpc = now.QuadPart;

    // Failsafe: if the simulation loop stops calling App::UpdateFrameDeltaTime for > 80ms while Present
    // is still pumping (e.g. an internal blocking WaitFrames loop waiting on g_Divisor), force g_Divisor = 1
    // so loading screens can NEVER freeze!
    const int64_t lastSim = m_lastSimTickQpc.load(std::memory_order_relaxed);
    if (lastSim > 0 && nowQpc > lastSim) {
        const double msSinceSim = static_cast<double>(nowQpc - lastSim) * 1000.0 / static_cast<double>(m_qpcFreq);
        if (msSinceSim > 80.0) {
            *reinterpret_cast<volatile int32_t*>(m_base + kRvaDivisor) = 1;
        }
    }

    // Periodic compact speed + frametime stability telemetry (first 12 samples after each mode switch, every 8s)
    if (m_heartbeatCount < 12) {
        const double secSinceLog = (m_lastLogQpc > 0 && nowQpc > m_lastLogQpc)
                                       ? static_cast<double>(nowQpc - m_lastLogQpc) / static_cast<double>(m_qpcFreq)
                                       : 999.0;
        if (secSinceLog >= 8.0) {
            m_lastLogQpc = nowQpc;
            m_heartbeatCount++;
            int div = 0, capInt = 0;
            float capFloat = 0.0f;
            ReadLiveGlobals(div, capInt, capFloat);
            const int tgt = m_cfgTargetFps.load(std::memory_order_relaxed);
            core::LogInfo(
                "[HighFpsEngine] Telemetry #%u: Present=%.1f FPS (1%%Low=%.1f, %.2f..%.2f ms, Call=%.2f ms) | Sim=%.1f Hz | Step=%.4f | Speed=%.3fx | CapInt=%d (%.0f) | Pacer=%s | Target=%d",
                m_heartbeatCount,
                presentFps,
                onePercentLowFps,
                minMs,
                maxMs,
                presentCallMs,
                m_liveSimFps.load(std::memory_order_relaxed),
                m_liveStep.load(std::memory_order_relaxed),
                m_effectiveSpeed.load(std::memory_order_relaxed),
                capInt,
                capFloat,
                m_cfgExternalPacer.load(std::memory_order_relaxed) ? "PLL-FlatLine" : "Native",
                tgt
            );
        }
    }
}

} // namespace p5s::hooks
