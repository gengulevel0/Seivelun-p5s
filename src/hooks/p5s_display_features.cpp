#include "hooks/p5s_display_features.hpp"
#include "hooks/p5s_highres_text.hpp"
#include "hooks/hook_manager.hpp"
#include "mods/plugin_manager.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "core/memory.hpp"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace p5s::hooks {

namespace {

constexpr uint32_t kSteamV103TimeDateStamp = 0x6152B712u;

// Verified Steam v1.03 game.exe RVAs:
constexpr uintptr_t kRvaResWidthTable      = 0x018F7300u; // uint32_t[10]
constexpr uintptr_t kRvaResHeightTable     = 0x018F7328u; // uint32_t[10]
constexpr uintptr_t kRvaIsResSupported     = 0x000C3260u; // bool IsResolutionSupported(void* mgr, uint32_t idx)
constexpr uintptr_t kRvaRenderSystem       = 0x02490C10u; // g_RenderSystem static singleton
constexpr uintptr_t kRvaMatrixPerspective  = 0x00B3F8E0u; // CView::BuildPerspectiveMatrix
constexpr uintptr_t kRvaLayoutSubmit       = 0x006B8710u; // CScreenLayoutLayer::SubmitToRenderQueue

constexpr uintptr_t kOffSysWinWidth        = 0x2A8u;
constexpr uintptr_t kOffSysWinHeight       = 0x2ACu;
constexpr uintptr_t kOffSysDirtyFlag       = 0x2C5u;
constexpr uintptr_t kOffSysDevWrapper      = 0x308u;
constexpr uintptr_t kOffWrapperDevice      = 0x50u;
constexpr uintptr_t kOffDeviceRebuildMask  = 0x2190u;

constexpr uint32_t kExpectedOrigWidths[10]  = { 640, 800, 1024, 1280, 1360, 1600, 1920, 2560, 3840, 7680 };
constexpr uint32_t kExpectedOrigHeights[10] = { 360, 450,  576,  720,  765,  900, 1080, 1440, 2160, 4320 };

constexpr uint8_t kOrigIsResSupported[7]    = { 0x4C, 0x8D, 0x05, 0x99, 0xCD, 0xF3, 0xFF };
constexpr uint8_t kPatchIsResSupported[7]   = { 0xB0, 0x01, 0xC3, 0x90, 0x90, 0x90, 0x90 }; // mov al, 1; ret

constexpr uint8_t kOrigPerspectivePrologue[8]  = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0xF3, 0x0F };
constexpr uint8_t kOrigLayoutSubmitPrologue[8] = { 0x40, 0x56, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8B };

struct HudVtableEntry {
    uint32_t vtblRva;
    uint32_t bit;
};

// Sorted exact Steam v1.03 CScreenLayoutLayer subobject VTable RVAs for all 65 Battle & Field HUD elements (13 categories).
// Note: Multiple-inheritance classes (CSL_GetItemWin, CSL_KeyGuide, CSL_MiniMap) use their CScreenLayoutLayer subobject VTables!
// Excludes: Pause Menu, Camp/Persona/Equip/System Menus, Skill Wheel, Title Screen, Tutorials, Event Dialogues,
// Game Over, Entrance Select, Party Select.
constexpr std::array<HudVtableEntry, 65> kHudVtableEntries = {{
    { 0x01BD8720u, core::kHudBitKeyGuide },      // CSL_AllOutAttack (prompt)
    { 0x01BD8818u, core::kHudBitKeyGuide },      // CSL_GuideTarget
    { 0x01BD8A00u, core::kHudBitKeyGuide },      // CSL_OnemoreGuide
    { 0x01BD9A30u, core::kHudBitLockOnReticle }, // CSL_AimIcon
    { 0x01BD9B28u, core::kHudBitAlertNavi },     // CSL_AlertLevel
    { 0x01BD9C10u, core::kHudBitFinishers },     // CSL_AllOutAttackCapture
    { 0x01BD9CF8u, core::kHudBitFinishers },     // CSL_AllOutAttackEffect
    { 0x01BD9DE0u, core::kHudBitEnemyBoss },     // CSL_Analyze
    { 0x01BD9ED8u, core::kHudBitKeyGuide },      // CSL_AttackGuide
    { 0x01BD9FC0u, core::kHudBitBatonTouch },    // CSL_BatonTouchBalloon
    { 0x01BDA0B8u, core::kHudBitBatonTouch },    // CSL_BatonTouchPad
    { 0x01BDA380u, core::kHudBitEnemyBoss },     // CSL_BossGauge
    { 0x01BDA478u, core::kHudBitLockOnReticle }, // CSL_BulletGauge
    { 0x01BDA560u, core::kHudBitDamageNumbers }, // CSL_ChanceEffect
    { 0x01BDA648u, core::kHudBitDamageNumbers }, // CSL_DamageEffect
    { 0x01BDA730u, core::kHudBitEnemyBoss },     // CSL_DamageHpBar
    { 0x01BDA828u, core::kHudBitDamageNumbers }, // CSL_DamageHpValue
    { 0x01BDA920u, core::kHudBitDamageNumbers }, // CSL_DangerEffect
    { 0x01BDAA08u, core::kHudBitEnemyBoss },     // CSL_DownGauge
    { 0x01BDB110u, core::kHudBitEnemyBoss },     // CSL_EscapeGauge
    { 0x01BDB818u, core::kHudBitKeyGuide },      // CSL_GuideStick
    { 0x01BDB900u, core::kHudBitEnemyBoss },     // CSL_HackingGauge
    { 0x01BDB9F8u, core::kHudBitDamageNumbers }, // CSL_HitEffect
    { 0x01BDBAE0u, core::kHudBitLockOnReticle }, // CSL_LockOn
    { 0x01BDBBD8u, core::kHudBitMission },       // CSL_Mission
    { 0x01BDBCC0u, core::kHudBitMission },       // CSL_MissionWin
    { 0x01BDBDB8u, core::kHudBitAlertNavi },     // CSL_NaviInfo
    { 0x01BDBEA0u, core::kHudBitPhantomMove },   // CSL_PhantomMovePoint
    { 0x01BDBF90u, core::kHudBitPhantomMove },   // CSL_PhantomMoveGimmick
    { 0x01BDC080u, core::kHudBitPhantomMove },   // CSL_PhantomMoveBreak
    { 0x01BDC170u, core::kHudBitPhantomMove },   // CSL_PhantomMoveGuide
    { 0x01BDC258u, core::kHudBitPlayerHpSp },    // CSL_PlayerInfoDisp
    { 0x01BDC478u, core::kHudBitPlayerHpSp },    // CSL_PlayerInfoDispSubRight
    { 0x01BDC5B0u, core::kHudBitPlayerHpSp },    // CSL_PlayerInfoDispSubUp
    { 0x01BDC6E8u, core::kHudBitPlayerHpSp },    // CSL_PlayerInfoDispSubLeft
    { 0x01BDC820u, core::kHudBitDamageNumbers }, // CSL_ProtectCoverEffect
    { 0x01BDC908u, core::kHudBitEnemyBoss },     // CSL_RailGunGauge
    { 0x01BDCAF8u, core::kHudBitLockOnReticle }, // CSL_Reticle
    { 0x01BDCBF0u, core::kHudBitFinishers },     // CSL_ShowTimeCapture
    { 0x01BDCCD8u, core::kHudBitFinishers },     // CSL_ShowTimeCut
    { 0x01BDCEA8u, core::kHudBitFinishers },     // CSL_ShowTimeJoker
    { 0x01BDCF90u, core::kHudBitFinishers },     // CSL_ShowTimeSkull
    { 0x01BDD078u, core::kHudBitFinishers },     // CSL_ShowTimeMona
    { 0x01BDD160u, core::kHudBitFinishers },     // CSL_ShowTimePanther
    { 0x01BDD248u, core::kHudBitFinishers },     // CSL_ShowTimeFox
    { 0x01BDD330u, core::kHudBitFinishers },     // CSL_ShowTimeQueen
    { 0x01BDD418u, core::kHudBitFinishers },     // CSL_ShowTimeNoir
    { 0x01BDD500u, core::kHudBitFinishers },     // CSL_ShowTimeSophie
    { 0x01BDD5E8u, core::kHudBitFinishers },     // CSL_ShowTimeWolf
    { 0x01BDD6D0u, core::kHudBitFinishers },     // CSL_ShowTimeOver
    { 0x01BDD7B8u, core::kHudBitEnemyBoss },     // CSL_SkillEnemyWin
    { 0x01BDDDE8u, core::kHudBitAlertNavi },     // CSL_SpeechMes
    { 0x01BDDED0u, core::kHudBitPhantomMove },   // CSL_SuggestGimmickTarget
    { 0x01BDDFC8u, core::kHudBitPhantomMove },   // CSL_SuggestSkill
    { 0x01BDE0C0u, core::kHudBitPhantomMove },   // CSL_SuggestSkillHeadDisp
    { 0x01BDE1B8u, core::kHudBitPhantomMove },   // CSL_SuggestSkillTarget
    { 0x01BE3520u, core::kHudBitDate },          // CSL_Date
    { 0x01BE3608u, core::kHudBitMission },       // CSL_DestinationDistance
    { 0x01BE36F0u, core::kHudBitLocation },      // CSL_DispAreaNameText
    { 0x01BE3FB0u, core::kHudBitAlertNavi },     // CSL_GetItemWin (CScreenLayoutLayer subobject +0x28C8)
    { 0x01BEC208u, core::kHudBitKeyGuide },      // CSL_KeyGuide (CScreenLayoutLayer subobject +0x188)
    { 0x01BEC9F8u, core::kHudBitMission },       // CSL_MissionMes
    { 0x01BED468u, core::kHudBitAlertNavi },     // CSL_SituationMes
    { 0x01BF0CD0u, core::kHudBitKeyGuide },      // CSL_ActionGuide (CScreenLayoutLayer subobject +0xB8)
    { 0x01BF5F20u, core::kHudBitMinimap }        // CSL_MiniMap (CScreenLayoutLayer subobject +0xA138)
}};

using FnBuildPerspective = float* (__fastcall*)(float*, float, float, float, float, uint32_t, float);
using FnLayoutSubmit     = void (__fastcall*)(void*);

FnBuildPerspective g_origBuildPerspective = nullptr;
FnLayoutSubmit     g_origLayoutSubmit     = nullptr;

std::atomic<uint32_t> g_hiddenThisWindow{0};
std::atomic<uint64_t> g_lastCountResetMs{0};

bool ShouldHideLayoutVtable(uint32_t vtblRva, const core::Config& cfg) {
    if (cfg.battleHudMask == 0u) {
        return false;
    }
    const auto it = std::lower_bound(
        kHudVtableEntries.begin(),
        kHudVtableEntries.end(),
        vtblRva,
        [](const HudVtableEntry& entry, uint32_t rva) { return entry.vtblRva < rva; }
    );
    if (it != kHudVtableEntries.end() && it->vtblRva == vtblRva) {
        return (cfg.battleHudMask & it->bit) != 0u;
    }
    return false;
}

} // namespace

P5SDisplayFeatures& P5SDisplayFeatures::Get() {
    static P5SDisplayFeatures instance;
    return instance;
}

bool P5SDisplayFeatures::VerifySteamV103(uintptr_t& outBase) const {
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

bool P5SDisplayFeatures::IsResTableReadable(uintptr_t base) const {
    uint32_t w[10]{};
    uint32_t h[10]{};
    if (!core::memory::SafeReadBytes(base + kRvaResWidthTable, reinterpret_cast<uint8_t*>(w), sizeof(w)) ||
        !core::memory::SafeReadBytes(base + kRvaResHeightTable, reinterpret_cast<uint8_t*>(h), sizeof(h))) {
        return false;
    }
    if (m_savedOrigTable) {
        return true;
    }
    return std::memcmp(w, kExpectedOrigWidths, sizeof(w)) == 0 &&
           std::memcmp(h, kExpectedOrigHeights, sizeof(h)) == 0;
}

void P5SDisplayFeatures::TryApplyStartupCustomResolution() {
    const auto& cfg = core::ConfigManager::Get();
    if (!cfg.customResEnabled) {
        return;
    }

    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        return;
    }

    // Wait briefly for Denuvo to unpack .data2 if needed (typically already unpacked within ~100ms)
    for (int i = 0; i < 100; ++i) {
        if (IsResTableReadable(base)) {
            ApplyCustomResolution(true, cfg.customResWidth, cfg.customResHeight, false);
            return;
        }
        Sleep(20);
    }
    core::LogWarn("[Display] Timed out waiting for resolution table at startup; will retry when rendering starts.");
}

bool P5SDisplayFeatures::ApplyCustomResolution(bool enable, int width, int height, bool triggerRebuild) {
    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        return false;
    }

    if (!m_savedOrigTable) {
        uint32_t curW[10]{}, curH[10]{};
        if (!core::memory::SafeReadBytes(base + kRvaResWidthTable, reinterpret_cast<uint8_t*>(curW), sizeof(curW)) ||
            !core::memory::SafeReadBytes(base + kRvaResHeightTable, reinterpret_cast<uint8_t*>(curH), sizeof(curH))) {
            return false;
        }
        if (std::memcmp(curW, kExpectedOrigWidths, sizeof(curW)) != 0 ||
            std::memcmp(curH, kExpectedOrigHeights, sizeof(curH)) != 0) {
            core::LogWarn("[Display] Resolution table signature mismatch (another ultrawide mod may already be active).");
            return false;
        }
        std::memcpy(m_origWidths, curW, sizeof(curW));
        std::memcpy(m_origHeights, curH, sizeof(curH));
        m_savedOrigTable = true;
    }

    if (!enable) {
        if (m_customResPatched) {
            core::memory::SafeWriteBytes(base + kRvaResWidthTable, reinterpret_cast<const uint8_t*>(m_origWidths), sizeof(m_origWidths));
            core::memory::SafeWriteBytes(base + kRvaResHeightTable, reinterpret_cast<const uint8_t*>(m_origHeights), sizeof(m_origHeights));
            if (m_isResSupportedPatched) {
                core::memory::SafeWriteBytes(base + kRvaIsResSupported, kOrigIsResSupported, sizeof(kOrigIsResSupported));
                FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(base + kRvaIsResSupported), sizeof(kOrigIsResSupported));
                m_isResSupportedPatched = false;
            }
            m_customResPatched = false;
            m_patchedW = 0;
            m_patchedH = 0;
            core::LogInfo("[Display] Restored original 16:9 resolution table.");
        }
        return true;
    }

    uint32_t targetW = (width > 0) ? static_cast<uint32_t>(width) : static_cast<uint32_t>(GetSystemMetrics(SM_CXSCREEN));
    uint32_t targetH = (height > 0) ? static_cast<uint32_t>(height) : static_cast<uint32_t>(GetSystemMetrics(SM_CYSCREEN));
    targetW = std::clamp<uint32_t>(targetW & ~1u, 640u, 7680u);
    targetH = std::clamp<uint32_t>(targetH & ~1u, 360u, 4320u);

    uint32_t newW[10], newH[10];
    for (int i = 0; i < 10; ++i) {
        newW[i] = targetW;
        newH[i] = targetH;
    }

    if (!core::memory::SafeWriteBytes(base + kRvaResWidthTable, reinterpret_cast<const uint8_t*>(newW), sizeof(newW)) ||
        !core::memory::SafeWriteBytes(base + kRvaResHeightTable, reinterpret_cast<const uint8_t*>(newH), sizeof(newH))) {
        core::LogError("[Display] Failed to patch resolution table to %ux%u.", targetW, targetH);
        return false;
    }

    // Allow arbitrary custom resolutions (including ultrawide / DSR) to pass IsResolutionSupported()
    if (!m_isResSupportedPatched) {
        uint8_t cur[7]{};
        if (core::memory::SafeReadBytes(base + kRvaIsResSupported, cur, sizeof(cur)) &&
            std::memcmp(cur, kOrigIsResSupported, sizeof(cur)) == 0) {
            if (core::memory::SafeWriteBytes(base + kRvaIsResSupported, kPatchIsResSupported, sizeof(kPatchIsResSupported))) {
                FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(base + kRvaIsResSupported), sizeof(kPatchIsResSupported));
                m_isResSupportedPatched = true;
            }
        }
    }

    m_customResPatched = true;
    m_patchedW = targetW;
    m_patchedH = targetH;
    core::LogInfo("[Display] Patched resolution table -> %ux%u (aspect %.3f).",
                  targetW, targetH, static_cast<float>(targetW) / static_cast<float>(targetH));

    // Optionally request an in-place display/RT rebuild if called live from UI
    if (triggerRebuild) {
        const uintptr_t sysBase = base + kRvaRenderSystem;
        core::memory::SafeWriteBytes(sysBase + kOffSysWinWidth, reinterpret_cast<const uint8_t*>(&targetW), sizeof(targetW));
        core::memory::SafeWriteBytes(sysBase + kOffSysWinHeight, reinterpret_cast<const uint8_t*>(&targetH), sizeof(targetH));
        const uint8_t one = 1;
        core::memory::SafeWriteBytes(sysBase + kOffSysDirtyFlag, &one, 1);

        uintptr_t devWrapper = 0;
        uintptr_t renderDev = 0;
        if (core::memory::SafeReadBytes(sysBase + kOffSysDevWrapper, reinterpret_cast<uint8_t*>(&devWrapper), sizeof(devWrapper)) &&
            devWrapper > 0x10000000ULL &&
            core::memory::SafeReadBytes(devWrapper + kOffWrapperDevice, reinterpret_cast<uint8_t*>(&renderDev), sizeof(renderDev)) &&
            renderDev > 0x10000000ULL) {
            auto* rebuildMask = reinterpret_cast<volatile LONG*>(renderDev + kOffDeviceRebuildMask);
            InterlockedOr(rebuildMask, static_cast<LONG>(0x80000000u));
            core::LogInfo("[Display] Triggered live RenderDevice rebuild for %ux%u.", targetW, targetH);
        }
    }
    return true;
}

void P5SDisplayFeatures::EnsureRuntimeHooksReady() {
    if (m_runtimeHooksInstalled) {
        return;
    }

    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        m_runtimeHooksInstalled = true;
        return;
    }

    const auto& cfg = core::ConfigManager::Get();
    if (cfg.customResEnabled && !m_customResPatched) {
        ApplyCustomResolution(true, cfg.customResWidth, cfg.customResHeight, false);
    }

    // 1. Hook CView::BuildPerspectiveMatrix (+0xB3F8E0) for Ultrawide Hor+ Aspect & Extra FOV
    {
        uint8_t bytes[8]{};
        const uintptr_t target = base + kRvaMatrixPerspective;
        if (core::memory::SafeReadBytes(target, bytes, sizeof(bytes)) &&
            std::memcmp(bytes, kOrigPerspectivePrologue, sizeof(bytes)) == 0) {
            if (HookManager::CreateAndEnable(
                    reinterpret_cast<void*>(target),
                    reinterpret_cast<void*>(&DetourBuildPerspective),
                    reinterpret_cast<void**>(&g_origBuildPerspective),
                    "CView::BuildPerspectiveMatrix")) {
                m_fovHookActive = true;
                core::LogInfo("[Display] Ultrawide Hor+ FOV & Aspect hook armed (+0xB3F8E0).");
            }
        } else {
            core::LogWarn("[Display] +0xB3F8E0 prologue mismatch; Ultrawide FOV hook skipped.");
        }
    }

    // 2. Hook CScreenLayoutLayer::SubmitToRenderQueue (+0x6B8710) for instant Battle UI Hide Toggle
    {
        uint8_t bytes[8]{};
        const uintptr_t target = base + kRvaLayoutSubmit;
        if (core::memory::SafeReadBytes(target, bytes, sizeof(bytes)) &&
            std::memcmp(bytes, kOrigLayoutSubmitPrologue, sizeof(bytes)) == 0) {
            if (HookManager::CreateAndEnable(
                    reinterpret_cast<void*>(target),
                    reinterpret_cast<void*>(&DetourLayoutSubmit),
                    reinterpret_cast<void**>(&g_origLayoutSubmit),
                    "CScreenLayoutLayer::SubmitToRenderQueue")) {
                m_battleUiHookActive = true;
                core::LogInfo("[BattleUI] Battle HUD toggle hook armed (+0x6B8710, %zu HUD VTables across 13 categories).",
                              kHudVtableEntries.size());
            }
        } else {
            core::LogWarn("[BattleUI] +0x6B8710 prologue mismatch; Battle UI toggle hook skipped.");
        }
    }

    m_runtimeHooksInstalled = true;
    P5SHighResText::Get().EnsureRuntimeHooksReady();
}

void P5SDisplayFeatures::UpdateDisplayDimensions(uint32_t width, uint32_t height) {
    if (width > 0 && height > 0) {
        m_displayW.store(width, std::memory_order_relaxed);
        m_displayH.store(height, std::memory_order_relaxed);
        P5SHighResText::Get().UpdateDisplayDimensions(width, height);
    }
}

void P5SDisplayFeatures::RestoreHiddenA8Flags() {
    std::lock_guard<std::mutex> lock(m_a8Mutex);
    for (uintptr_t ptr : m_maskedA8Layouts) {
        uint8_t flags = 0;
        if (core::memory::SafeReadBytes(ptr + 0xE30u, &flags, 1)) {
            flags |= 0x02u;
            core::memory::SafeWriteBytes(ptr + 0xE30u, &flags, 1);
        }
    }
    m_maskedA8Layouts.clear();
}

void P5SDisplayFeatures::ToggleHideBattleUi() {
    auto& cfg = core::ConfigManager::Get();
    cfg.hideBattleUi = !cfg.hideBattleUi;
    if (!cfg.hideBattleUi) {
        RestoreHiddenA8Flags();
    }
    core::LogInfo("[BattleUI] Hide Battle UI toggled -> %s (mask=0x%04X)",
                  cfg.hideBattleUi ? "HIDDEN" : "VISIBLE", cfg.battleHudMask);
}

void P5SDisplayFeatures::NotifyBattleHudMaskChanged() {
    RestoreHiddenA8Flags();
}

void P5SDisplayFeatures::SetProjectionJitter(bool active, float m20Offset, float m21Offset) {
    m_projJitterM20.store(active ? m20Offset : 0.0f, std::memory_order_relaxed);
    m_projJitterM21.store(active ? m21Offset : 0.0f, std::memory_order_relaxed);
    m_projJitterActive.store(active, std::memory_order_release);
}

float* __fastcall P5SDisplayFeatures::DetourBuildPerspective(
    float* outMat,
    float fovY,
    float aspect,
    float nearZ,
    float farZ,
    uint32_t flags,
    float zoomScale) {
    const auto& self = P5SDisplayFeatures::Get();
    const auto& cfg = core::ConfigManager::Get();

    const bool isMainCameraAspect = (aspect >= 1.70f && aspect <= 1.85f);

    // Only touch standard 16:9 game cameras (never shadow maps, cube maps, or 1:1 offscreen cameras)
    if (isMainCameraAspect) {
        const uint32_t w = self.m_displayW.load(std::memory_order_relaxed);
        const uint32_t h = self.m_displayH.load(std::memory_order_relaxed);
        if (cfg.ultrawideFixFov && w > 0 && h > 0) {
            const float dispAspect = static_cast<float>(w) / static_cast<float>(h);
            constexpr float kBase169 = 16.0f / 9.0f;
            if (dispAspect > 0.5f && dispAspect < 6.0f && std::fabs(dispAspect - kBase169) > 0.01f) {
                aspect = dispAspect;
                // Narrower than 16:9 (e.g. 16:10, 4:3): preserve horizontal FOV via Hor+ vertical expansion
                if (dispAspect < kBase169 && fovY > 0.05f && fovY < 2.8f) {
                    const float halfTan = std::tanf(fovY * 0.5f);
                    fovY = 2.0f * std::atanf(halfTan * (kBase169 / dispAspect));
                }
            }
        }
        if (cfg.ultrawideFixFov && std::fabs(cfg.additionalFovDeg) > 0.01f && fovY > 0.05f && fovY < 2.8f) {
            constexpr float kDegToRad = 0.017453292519943295f;
            fovY = std::clamp(fovY + cfg.additionalFovDeg * kDegToRad, 0.25f, 2.35f);
        }
    }

    float* ret = g_origBuildPerspective(outMat, fovY, aspect, nearZ, farZ, flags, zoomScale);

    // Inject subpixel temporal upscaler jitter directly into the RH perspective matrix (m[2][0], m[2][1])
    // when active: keeps clipPos, SV_Position, Depth, 2nd-pass reflective floors, and InvViewProj 100% aligned.
    if (isMainCameraAspect && outMat && self.m_projJitterActive.load(std::memory_order_acquire)) {
        if (std::fabs(outMat[11] + 1.0f) < 1e-4f) {
            outMat[8] += self.m_projJitterM20.load(std::memory_order_relaxed);
            outMat[9] += self.m_projJitterM21.load(std::memory_order_relaxed);
            if (!const_cast<P5SDisplayFeatures&>(self).m_loggedProjJitter.exchange(true, std::memory_order_relaxed)) {
                core::LogInfo("[Display] Projection-matrix subpixel jitter active (+0xB3F8E0).");
            }
        }
    }

    return ret;
}

void __fastcall P5SDisplayFeatures::DetourLayoutSubmit(void* layoutSelf) {
    auto& self = P5SDisplayFeatures::Get();
    const auto& cfg = core::ConfigManager::Get();

    if (layoutSelf && self.m_gameBase != 0) {
        const uintptr_t objAddr = reinterpret_cast<uintptr_t>(layoutSelf);
        const uintptr_t vtblPtr = *reinterpret_cast<const uintptr_t*>(objAddr);
        const bool inExe = (vtblPtr > self.m_gameBase && (vtblPtr - self.m_gameBase) < 0x02400000u);
        const uint32_t vtblRva = inExe ? static_cast<uint32_t>(vtblPtr - self.m_gameBase) : 0u;

        if (vtblRva != 0u) {
            mods::PluginManager::Get().DispatchLayoutSubmit(layoutSelf, vtblRva);
        }

        if (cfg.hideBattleUi && vtblRva != 0u && ShouldHideLayoutVtable(vtblRva, cfg)) {
            // Also temporarily mask secondary pass A8h bit (offset +0xE30 bit 1) so blur/overlay sub-passes hide cleanly
            auto* flagsByte = reinterpret_cast<uint8_t*>(objAddr + 0xE30u);
            if ((*flagsByte & 0x02u) != 0u) {
                *flagsByte &= static_cast<uint8_t>(~0x02u);
                std::lock_guard<std::mutex> lock(self.m_a8Mutex);
                self.m_maskedA8Layouts.insert(objAddr);
            }

            const uint64_t nowMs = GetTickCount64();
            uint64_t prevMs = g_lastCountResetMs.load(std::memory_order_relaxed);
            if (nowMs - prevMs >= 500) {
                if (g_lastCountResetMs.compare_exchange_weak(prevMs, nowMs, std::memory_order_relaxed)) {
                    self.m_hiddenCountLastSec.store(g_hiddenThisWindow.exchange(0, std::memory_order_relaxed),
                                                    std::memory_order_relaxed);
                }
            }
            g_hiddenThisWindow.fetch_add(1, std::memory_order_relaxed);
            return; // Skip submitting this Battle HUD layout to render pass A0h
        }

        // If previously masked for A8h and now visible again, restore bit 1 cleanly
        if (!self.m_maskedA8Layouts.empty()) {
            std::lock_guard<std::mutex> lock(self.m_a8Mutex);
            auto it = self.m_maskedA8Layouts.find(objAddr);
            if (it != self.m_maskedA8Layouts.end()) {
                *reinterpret_cast<uint8_t*>(objAddr + 0xE30u) |= 0x02u;
                self.m_maskedA8Layouts.erase(it);
            }
        }
    }

    if (!cfg.hideBattleUi) {
        self.m_hiddenCountLastSec.store(0, std::memory_order_relaxed);
    }

    g_origLayoutSubmit(layoutSelf);
}

DisplayFeaturesStatus P5SDisplayFeatures::GetStatus() const {
    DisplayFeaturesStatus st{};
    uintptr_t base = 0;
    st.supported = VerifySteamV103(base);
    st.customResPatched = m_customResPatched;
    st.fovHookActive = m_fovHookActive;
    st.battleUiHookActive = m_battleUiHookActive;
    st.desktopWidth = static_cast<uint32_t>(GetSystemMetrics(SM_CXSCREEN));
    st.desktopHeight = static_cast<uint32_t>(GetSystemMetrics(SM_CYSCREEN));
    st.activeDisplayWidth = m_displayW.load(std::memory_order_relaxed);
    st.activeDisplayHeight = m_displayH.load(std::memory_order_relaxed);
    st.patchedCustomWidth = m_patchedW;
    st.patchedCustomHeight = m_patchedH;
    st.hiddenBattleUiCount = m_hiddenCountLastSec.load(std::memory_order_relaxed);
    return st;
}

void P5SDisplayFeatures::Shutdown() {
    P5SHighResText::Get().Shutdown();
    SetProjectionJitter(false, 0.0f, 0.0f);
    RestoreHiddenA8Flags();
    if (m_customResPatched) {
        ApplyCustomResolution(false, 0, 0, false);
    }
    if (m_fovHookActive && m_gameBase) {
        HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaMatrixPerspective), "CView::BuildPerspectiveMatrix");
        m_fovHookActive = false;
    }
    if (m_battleUiHookActive && m_gameBase) {
        HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaLayoutSubmit), "CScreenLayoutLayer::SubmitToRenderQueue");
        m_battleUiHookActive = false;
    }
    m_runtimeHooksInstalled = false;
}

} // namespace p5s::hooks
