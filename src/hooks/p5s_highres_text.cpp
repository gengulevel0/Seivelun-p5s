#include "hooks/p5s_highres_text.hpp"
#include "hooks/hook_manager.hpp"
#include "core/config.hpp"
#include "core/logger.hpp"
#include "core/memory.hpp"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace p5s::hooks {

namespace {

constexpr uint32_t kSteamV103TimeDateStamp = 0x6152B712u;

// Verified Steam v1.03 game.exe RVAs:
constexpr uintptr_t kRvaScreenLayoutMgrPtr    = 0x024ABC20u; // void** g_ScreenLayoutMgr
constexpr uintptr_t kRvaCreateRenderTargetTex = 0x00019F88u; // thunk -> Denuvo-VM 0x140AC5850 (CALL ONLY, NEVER HOOK!)

constexpr uintptr_t kRvaEmit2DQuadFloat       = 0x00AB9FC0u; // op 0x4B
constexpr uintptr_t kRvaEmit2DQuadFloatSingle = 0x00ABA270u; // op 0x4A
constexpr uintptr_t kRvaBakeSharedTextCache   = 0x00BAEE30u;
constexpr uintptr_t kRvaBakePerElementRT      = 0x00BDD330u;
constexpr uintptr_t kRvaSubmitPerElementRT    = 0x00BFEFC0u;
constexpr uintptr_t kRvaReleasePerElementRTs  = 0x00BFC240u;

// Verified struct offsets:
constexpr uintptr_t kOffMgrRenderDev          = 0x250u;
constexpr uintptr_t kOffMgrUseSharedTextCache = 0x344u;
constexpr uintptr_t kOffRendererSharedCacheRT = 0x38u;
constexpr uintptr_t kOffTexWidth              = 0x40u;
constexpr uintptr_t kOffTexHeight             = 0x42u;
constexpr uintptr_t kOffTexSurface            = 0x58u;
constexpr uintptr_t kOffSurfPhysWidth         = 0x50u;
constexpr uintptr_t kOffSurfPhysHeight        = 0x54u;
constexpr uintptr_t kOffTextObjFlags          = 0x104u;
constexpr uint32_t  kTextFlagRtEnabled        = 0x00100000u;
constexpr uintptr_t kOffTextObjOverrideSurf   = 0x2E0u;
constexpr uintptr_t kTextRtSlotOffsets[3]     = { 0x2C8u, 0x2D0u, 0x2D8u };

// Verified 8-byte prologues (clean non-Denuvo .arch functions):
constexpr uint8_t kOrigEmit2DQuadFloat[8]       = { 0x40, 0x53, 0x48, 0x8B, 0x81, 0x58, 0x2B, 0x00 };
constexpr uint8_t kOrigEmit2DQuadFloatSingle[8] = { 0x44, 0x89, 0x4C, 0x24, 0x20, 0x48, 0x83, 0xEC };
constexpr uint8_t kOrigBakeSharedTextCache[8]   = { 0x48, 0x89, 0x4C, 0x24, 0x08, 0x53, 0x56, 0x48 };
constexpr uint8_t kOrigBakePerElementRT[8]      = { 0x40, 0x53, 0x56, 0x41, 0x56, 0x41, 0x57, 0x48 };
constexpr uint8_t kOrigSubmitPerElementRT[8]    = { 0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x18, 0x49 };
constexpr uint8_t kOrigReleasePerElementRTs[8]  = { 0x48, 0x8B, 0xC4, 0x56, 0x57, 0x41, 0x55, 0x41 };

constexpr uint32_t kMaxSharedCacheDim  = 8192u;
constexpr uint64_t kMaxSharedCacheArea = 4096ULL * 8192ULL; // 32 MP cap
constexpr uint32_t kMaxPerElemDim      = 4096u;
constexpr size_t   kMaxPerElemEntries  = 4096u;

using FnCreateRenderTargetTex = void* (__fastcall*)(
    void* renderDev,
    int32_t width,
    int32_t height,
    uint32_t mipLevels,
    uint32_t format,
    uint32_t unk5,
    uint32_t unk6);

using FnEmit2DQuadFloat = void (__fastcall*)(
    void* cmdBuf,
    const float* posXY8,
    const float* uv8,
    const uint32_t* colors4,
    float z);

using FnEmit2DQuadFloatSingle = void (__fastcall*)(
    void* cmdBuf,
    const float* posXY8,
    const float* uv8,
    uint32_t color,
    float z);

using FnBakeSharedTextCache = uint8_t (__fastcall*)(
    void* renderer,
    void* itemList);

using FnBakePerElementRT = uint8_t (__fastcall*)(
    void* self,
    uint32_t passMask,
    void* fontRes,
    void* rtSurface,
    uint64_t a5,
    uint64_t a6,
    uint64_t a7,
    uint64_t a8,
    uint64_t a9,
    uint64_t a10,
    uint64_t a11,
    uint64_t a12,
    uint64_t a13);

using FnSubmitPerElementRT = void (__fastcall*)(
    void* textObj,
    void* param);

using FnReleasePerElementRTs = void (__fastcall*)(
    void* textObj);

FnCreateRenderTargetTex g_fnCreateRenderTargetTex = nullptr;
FnEmit2DQuadFloat       g_origEmit2DQuadFloat     = nullptr;
FnEmit2DQuadFloatSingle g_origEmit2DQuadSingle    = nullptr;
FnBakeSharedTextCache   g_origBakeSharedCache     = nullptr;
FnBakePerElementRT      g_origBakePerElementRT    = nullptr;
FnSubmitPerElementRT    g_origSubmitPerElementRT  = nullptr;
FnReleasePerElementRTs  g_origReleasePerElemRTs   = nullptr;

thread_local float t_textBakeScaleX = 1.0f;
thread_local float t_textBakeScaleY = 1.0f;

struct ScopedBakeScale {
    float prevX;
    float prevY;
    ScopedBakeScale(float sx, float sy)
        : prevX(t_textBakeScaleX), prevY(t_textBakeScaleY) {
        t_textBakeScaleX = sx;
        t_textBakeScaleY = sy;
    }
    ~ScopedBakeScale() {
        t_textBakeScaleX = prevX;
        t_textBakeScaleY = prevY;
    }
};

// Pure SEH helpers (no C++ objects with destructors so MSVC allows __try/__except).
bool IsReadablePtr(const void* ptr, size_t len) {
    if (!ptr || len == 0) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        volatile const uint8_t* p = reinterpret_cast<volatile const uint8_t*>(addr);
        uint8_t dummy = p[0];
        if (len > 1) {
            dummy ^= p[len - 1];
        }
        (void)dummy;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadPtr(const void* base, uintptr_t offset, void*& outVal) {
    outVal = nullptr;
    if (!base) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        outVal = *reinterpret_cast<void* const*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU8(const void* base, uintptr_t offset, uint8_t& outVal) {
    outVal = 0;
    if (!base) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        outVal = *reinterpret_cast<const uint8_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU16(const void* base, uintptr_t offset, uint16_t& outVal) {
    outVal = 0;
    if (!base) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        outVal = *reinterpret_cast<const uint16_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU32(const void* base, uintptr_t offset, uint32_t& outVal) {
    outVal = 0;
    if (!base) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        outVal = *reinterpret_cast<const uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWritePtr(void* base, uintptr_t offset, void* val) {
    if (!base) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        *reinterpret_cast<void**>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteU16(void* base, uintptr_t offset, uint16_t val) {
    if (!base) {
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + offset;
    if (addr < 0x10000ULL) {
        return false;
    }
    __try {
        *reinterpret_cast<uint16_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void* SafeCallCreateRT(void* renderDev, int32_t w, int32_t h) {
    if (!g_fnCreateRenderTargetTex || !renderDev || w <= 0 || h <= 0) {
        return nullptr;
    }
    __try {
        return g_fnCreateRenderTargetTex(renderDev, w, h, 1u, 1u, 0u, 0u);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

bool VerifyPrologueAndHook(
    uintptr_t base,
    uintptr_t rva,
    const uint8_t expected[8],
    void* detour,
    void** original,
    const char* name) {
    uint8_t bytes[8]{};
    const uintptr_t target = base + rva;
    if (!core::memory::SafeReadBytes(target, bytes, sizeof(bytes)) ||
        std::memcmp(bytes, expected, sizeof(bytes)) != 0) {
        core::LogWarn("[HighResText] +0x%llX (%s) prologue mismatch; hook skipped.",
                      static_cast<unsigned long long>(rva), name);
        return false;
    }
    if (!HookManager::CreateAndEnable(reinterpret_cast<void*>(target), detour, original, name)) {
        core::LogWarn("[HighResText] Failed to install hook %s (+0x%llX).",
                      name, static_cast<unsigned long long>(rva));
        return false;
    }
    return true;
}

} // namespace

P5SHighResText& P5SHighResText::Get() {
    static P5SHighResText instance;
    return instance;
}

bool P5SHighResText::VerifySteamV103(uintptr_t& outBase) const {
    if (m_checked) {
        outBase = m_gameBase;
        return m_supported;
    }
    m_checked = true;

    const HMODULE exeMod = GetModuleHandleW(nullptr);
    if (!exeMod) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(exeMod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (!nt || nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    if (nt->FileHeader.TimeDateStamp != kSteamV103TimeDateStamp) {
        core::LogWarn("[HighResText] Unsupported game.exe TimeDateStamp 0x%08X (expected 0x%08X).",
                      nt->FileHeader.TimeDateStamp, kSteamV103TimeDateStamp);
        return false;
    }

    m_gameBase = base;
    m_supported = true;
    outBase = base;
    return true;
}

void* P5SHighResText::GetScreenLayoutMgr() const {
    if (m_gameBase == 0) {
        return nullptr;
    }
    void* mgr = nullptr;
    if (!SafeReadPtr(reinterpret_cast<const void*>(m_gameBase), kRvaScreenLayoutMgrPtr, mgr)) {
        return nullptr;
    }
    return mgr;
}

void* P5SHighResText::GetRenderDev(bool& outUseSharedTextCache) const {
    outUseSharedTextCache = false;
    void* mgr = GetScreenLayoutMgr();
    if (!mgr) {
        return nullptr;
    }
    uint8_t flag = 0;
    if (SafeReadU8(mgr, kOffMgrUseSharedTextCache, flag)) {
        outUseSharedTextCache = (flag != 0u);
    }
    void* renderDev = nullptr;
    if (!SafeReadPtr(mgr, kOffMgrRenderDev, renderDev) || !IsReadablePtr(renderDev, 0x10)) {
        return nullptr;
    }
    return renderDev;
}

void P5SHighResText::EnsureRuntimeHooksReady() {
    if (m_hooksInstalled) {
        return;
    }

    uintptr_t base = 0;
    if (!VerifySteamV103(base)) {
        m_hooksInstalled = true;
        return;
    }

    // Callable thunk to Denuvo-VM CreateRenderTargetTexture (+0x19F88) — NEVER MinHook this!
    g_fnCreateRenderTargetTex = reinterpret_cast<FnCreateRenderTargetTex>(base + kRvaCreateRenderTargetTex);

    m_hookEmitQuad = VerifyPrologueAndHook(
        base, kRvaEmit2DQuadFloat, kOrigEmit2DQuadFloat,
        reinterpret_cast<void*>(&DetourEmit2DQuadFloat),
        reinterpret_cast<void**>(&g_origEmit2DQuadFloat),
        "Emit2DQuadFloat");

    m_hookEmitQuadSingle = VerifyPrologueAndHook(
        base, kRvaEmit2DQuadFloatSingle, kOrigEmit2DQuadFloatSingle,
        reinterpret_cast<void*>(&DetourEmit2DQuadFloatSingleColor),
        reinterpret_cast<void**>(&g_origEmit2DQuadSingle),
        "Emit2DQuadFloatSingleColor");

    if (m_hookEmitQuad) {
        m_hookBakeShared = VerifyPrologueAndHook(
            base, kRvaBakeSharedTextCache, kOrigBakeSharedTextCache,
            reinterpret_cast<void*>(&DetourBakeSharedTextCache),
            reinterpret_cast<void**>(&g_origBakeSharedCache),
            "BakeSharedTextCache");

        m_hookBakePerElem = VerifyPrologueAndHook(
            base, kRvaBakePerElementRT, kOrigBakePerElementRT,
            reinterpret_cast<void*>(&DetourBakePerElementRT),
            reinterpret_cast<void**>(&g_origBakePerElementRT),
            "BakePerElementRT");

        m_hookSubmitPerElem = VerifyPrologueAndHook(
            base, kRvaSubmitPerElementRT, kOrigSubmitPerElementRT,
            reinterpret_cast<void*>(&DetourSubmitPerElementRT),
            reinterpret_cast<void**>(&g_origSubmitPerElementRT),
            "SubmitPerElementRT");

        m_hookReleasePerElem = VerifyPrologueAndHook(
            base, kRvaReleasePerElementRTs, kOrigReleasePerElementRTs,
            reinterpret_cast<void*>(&DetourReleasePerElementRTs),
            reinterpret_cast<void**>(&g_origReleasePerElemRTs),
            "ReleasePerElementRTs");
    } else {
        core::LogWarn("[HighResText] Emit2DQuadFloat hook unavailable; skipping text RT supersampling hooks.");
    }

    const bool active = m_hookEmitQuad && (m_hookBakeShared || (m_hookBakePerElem && m_hookSubmitPerElem));
    core::LogInfo("[HighResText] Runtime hooks initialized: active=%s (quad4B=%d quad4A=%d shared=%d bakeElem=%d submitElem=%d releaseElem=%d)",
                  active ? "YES" : "NO",
                  m_hookEmitQuad ? 1 : 0,
                  m_hookEmitQuadSingle ? 1 : 0,
                  m_hookBakeShared ? 1 : 0,
                  m_hookBakePerElem ? 1 : 0,
                  m_hookSubmitPerElem ? 1 : 0,
                  m_hookReleasePerElem ? 1 : 0);

    m_hooksInstalled = true;
}

void P5SHighResText::UpdateDisplayDimensions(uint32_t width, uint32_t height) {
    if (width > 0 && height > 0) {
        m_displayW.store(width, std::memory_order_relaxed);
        m_displayH.store(height, std::memory_order_relaxed);
    }
}

void __fastcall P5SHighResText::DetourEmit2DQuadFloat(
    void* cmdBuf,
    const float* posXY8,
    const float* uv8,
    const uint32_t* colors4,
    float z) {
    const float sx = t_textBakeScaleX;
    const float sy = t_textBakeScaleY;
    if ((sx <= 1.001f && sy <= 1.001f) || !posXY8) {
        g_origEmit2DQuadFloat(cmdBuf, posXY8, uv8, colors4, z);
        return;
    }

    const float scaledPos[8] = {
        posXY8[0] * sx, posXY8[1] * sy,
        posXY8[2] * sx, posXY8[3] * sy,
        posXY8[4] * sx, posXY8[5] * sy,
        posXY8[6] * sx, posXY8[7] * sy
    };
    g_origEmit2DQuadFloat(cmdBuf, scaledPos, uv8, colors4, z);
}

void __fastcall P5SHighResText::DetourEmit2DQuadFloatSingleColor(
    void* cmdBuf,
    const float* posXY8,
    const float* uv8,
    uint32_t color,
    float z) {
    const float sx = t_textBakeScaleX;
    const float sy = t_textBakeScaleY;
    if ((sx <= 1.001f && sy <= 1.001f) || !posXY8) {
        g_origEmit2DQuadSingle(cmdBuf, posXY8, uv8, color, z);
        return;
    }

    const float scaledPos[8] = {
        posXY8[0] * sx, posXY8[1] * sy,
        posXY8[2] * sx, posXY8[3] * sy,
        posXY8[4] * sx, posXY8[5] * sy,
        posXY8[6] * sx, posXY8[7] * sy
    };
    g_origEmit2DQuadSingle(cmdBuf, scaledPos, uv8, color, z);
}

uint8_t __fastcall P5SHighResText::DetourBakeSharedTextCache(
    void* renderer,
    void* itemList) {
    auto& self = P5SHighResText::Get();
    if (!renderer) {
        return g_origBakeSharedCache(renderer, itemList);
    }

    const bool wantHiRes = core::ConfigManager::Get().highResDynamicText &&
                           (self.m_displayH.load(std::memory_order_relaxed) > 1080u);

    void* curTex = nullptr;
    if (!SafeReadPtr(renderer, kOffRendererSharedCacheRT, curTex) || !curTex) {
        return g_origBakeSharedCache(renderer, itemList);
    }

    // Lock-free 1-slot fast path (skips GetRenderDev SEH reads and mutex lock on steady-state bakes)
    if (wantHiRes && renderer == self.m_fastRenderer.load(std::memory_order_acquire)) {
        void* fastHi = self.m_fastHiTex.load(std::memory_order_relaxed);
        void* fastOrig = self.m_fastOrigTex.load(std::memory_order_relaxed);
        if (fastHi && (curTex == fastHi || curTex == fastOrig)) {
            if (curTex != fastHi) {
                SafeWritePtr(renderer, kOffRendererSharedCacheRT, fastHi);
            }
            const float fsx = self.m_fastScaleX.load(std::memory_order_relaxed);
            const float fsy = self.m_fastScaleY.load(std::memory_order_relaxed);
            self.m_activeThisSession.store(true, std::memory_order_relaxed);
            self.m_activeScale.store(fsx, std::memory_order_relaxed);
            ScopedBakeScale guard(fsx, fsy);
            return g_origBakeSharedCache(renderer, itemList);
        }
    }

    bool useShared = false;
    void* renderDev = self.GetRenderDev(useShared);
    self.m_useSharedTextCache.store(useShared, std::memory_order_relaxed);

    if (!self.m_loggedRuntimeMode.exchange(true, std::memory_order_relaxed)) {
        core::LogInfo("[HighResText] First BakeSharedTextCache: g_ScreenLayoutMgr=0x%p useSharedTextCache=%u renderDev=0x%p display=%ux%u",
                      self.GetScreenLayoutMgr(),
                      useShared ? 1u : 0u,
                      renderDev,
                      self.m_displayW.load(std::memory_order_relaxed),
                      self.m_displayH.load(std::memory_order_relaxed));
    }

    if (!wantHiRes) {
        void* origToRestore = nullptr;
        {
            std::lock_guard<std::mutex> lock(self.m_mutex);
            auto it = self.m_sharedSlots.find(renderer);
            if (it != self.m_sharedSlots.end() && curTex == it->second.hiTex && it->second.origTex) {
                origToRestore = it->second.origTex;
            }
        }
        if (origToRestore) {
            SafeWritePtr(renderer, kOffRendererSharedCacheRT, origToRestore);
        }
        self.m_activeScale.store(1.0f, std::memory_order_relaxed);
        return g_origBakeSharedCache(renderer, itemList);
    }

    SharedCacheSlot activeSlot{};
    bool needAlloc = false;
    uint32_t origW = 0;
    uint32_t origH = 0;
    uint32_t hiW = 0;
    uint32_t hiH = 0;

    {
        std::lock_guard<std::mutex> lock(self.m_mutex);
        auto it = self.m_sharedSlots.find(renderer);
        if (it != self.m_sharedSlots.end() &&
            (curTex == it->second.origTex || curTex == it->second.hiTex) &&
            it->second.hiTex != nullptr) {
            activeSlot = it->second;
        } else {
            needAlloc = true;
        }
    }

    if (needAlloc && renderDev) {
        uint16_t texW = 0;
        uint16_t texH = 0;
        if (SafeReadU16(curTex, kOffTexWidth, texW) &&
            SafeReadU16(curTex, kOffTexHeight, texH) &&
            texW > 0 && texH > 0) {
            origW = texW;
            origH = texH;
            const float maxScaleW = static_cast<float>(kMaxSharedCacheDim) / static_cast<float>(origW);
            const float maxScaleH = static_cast<float>(kMaxSharedCacheDim) / static_cast<float>(origH);
            const float maxScaleArea = std::sqrt(
                static_cast<float>(kMaxSharedCacheArea) /
                (static_cast<float>(origW) * static_cast<float>(origH)));
            const float effScale = std::min({ 2.0f, maxScaleW, maxScaleH, maxScaleArea });

            if (effScale > 1.05f) {
                hiW = static_cast<uint32_t>(std::lround(static_cast<double>(origW) * effScale)) & ~1u;
                hiH = static_cast<uint32_t>(std::lround(static_cast<double>(origH) * effScale)) & ~1u;
                hiW = std::clamp(hiW, origW, kMaxSharedCacheDim);
                hiH = std::clamp(hiH, origH, kMaxSharedCacheDim);

                void* hiTex = SafeCallCreateRT(renderDev, static_cast<int32_t>(hiW), static_cast<int32_t>(hiH));
                void* hiSurf = nullptr;
                if (hiTex && SafeReadPtr(hiTex, kOffTexSurface, hiSurf) && hiSurf) {
                    SharedCacheSlot slot{};
                    slot.origTex = curTex;
                    slot.hiTex = hiTex;
                    slot.origW = origW;
                    slot.origH = origH;
                    slot.hiW = hiW;
                    slot.hiH = hiH;
                    slot.scaleX = static_cast<float>(hiW) / static_cast<float>(origW);
                    slot.scaleY = static_cast<float>(hiH) / static_cast<float>(origH);

                    size_t slotCount = 0;
                    {
                        std::lock_guard<std::mutex> lock(self.m_mutex);
                        self.m_sharedSlots[renderer] = slot;
                        slotCount = self.m_sharedSlots.size();
                    }

                    self.m_sharedSlotCount.store(static_cast<uint32_t>(slotCount), std::memory_order_relaxed);
                    self.m_sharedOrigW.store(origW, std::memory_order_relaxed);
                    self.m_sharedOrigH.store(origH, std::memory_order_relaxed);
                    self.m_sharedHiW.store(hiW, std::memory_order_relaxed);
                    self.m_sharedHiH.store(hiH, std::memory_order_relaxed);
                    self.m_fastOrigTex.store(slot.origTex, std::memory_order_relaxed);
                    self.m_fastHiTex.store(slot.hiTex, std::memory_order_relaxed);
                    self.m_fastScaleX.store(slot.scaleX, std::memory_order_relaxed);
                    self.m_fastScaleY.store(slot.scaleY, std::memory_order_relaxed);
                    self.m_fastRenderer.store(renderer, std::memory_order_release);
                    core::LogInfo("[HighResText] Upgraded SharedTextCache slot #%zu (renderer=0x%p): %ux%u -> %ux%u (%.2fx)",
                                  slotCount, renderer, origW, origH, hiW, hiH, slot.scaleX);
                    activeSlot = slot;
                } else {
                    core::LogWarn("[HighResText] Failed to allocate SharedTextCache RT %ux%u for renderer=0x%p.",
                                  hiW, hiH, renderer);
                }
            }
        }
    }

    if (activeSlot.hiTex) {
        if (curTex != activeSlot.hiTex) {
            SafeWritePtr(renderer, kOffRendererSharedCacheRT, activeSlot.hiTex);
        }
        self.m_activeThisSession.store(true, std::memory_order_relaxed);
        self.m_activeScale.store(activeSlot.scaleX, std::memory_order_relaxed);
        ScopedBakeScale guard(activeSlot.scaleX, activeSlot.scaleY);
        return g_origBakeSharedCache(renderer, itemList);
    }

    return g_origBakeSharedCache(renderer, itemList);
}

void __fastcall P5SHighResText::DetourSubmitPerElementRT(
    void* textObj,
    void* param) {
    auto& self = P5SHighResText::Get();
    if (!textObj) {
        g_origSubmitPerElementRT(textObj, param);
        return;
    }

    uint32_t flags = 0;
    if (!SafeReadU32(textObj, kOffTextObjFlags, flags) || (flags & kTextFlagRtEnabled) == 0u) {
        g_origSubmitPerElementRT(textObj, param);
        return;
    }

    void* overrideSurf = nullptr;
    if (!SafeReadPtr(textObj, kOffTextObjOverrideSurf, overrideSurf) || overrideSurf != nullptr) {
        g_origSubmitPerElementRT(textObj, param);
        return;
    }

    const bool wantHiRes = core::ConfigManager::Get().highResDynamicText &&
                           (self.m_displayH.load(std::memory_order_relaxed) > 1080u);

    if (wantHiRes && g_origReleasePerElemRTs) {
        bool present[3]{};
        uint16_t logicalW[3]{};
        uint16_t logicalH[3]{};
        bool needsUpgrade = false;

        for (int i = 0; i < 3; ++i) {
            void* tex = nullptr;
            if (!SafeReadPtr(textObj, kTextRtSlotOffsets[i], tex) || !tex) {
                continue;
            }
            uint16_t w = 0;
            uint16_t h = 0;
            void* surf = nullptr;
            uint32_t physW = 0;
            uint32_t physH = 0;
            if (!SafeReadU16(tex, kOffTexWidth, w) ||
                !SafeReadU16(tex, kOffTexHeight, h) ||
                !SafeReadPtr(tex, kOffTexSurface, surf) || !surf ||
                !SafeReadU32(surf, kOffSurfPhysWidth, physW) ||
                !SafeReadU32(surf, kOffSurfPhysHeight, physH)) {
                continue;
            }
            present[i] = true;
            logicalW[i] = w;
            logicalH[i] = h;
            if (w > 0 && h > 0 && w <= 2048u && h <= 2048u && physW == w && physH == h) {
                needsUpgrade = true;
            }
        }

        if (needsUpgrade) {
            bool useShared = false;
            void* renderDev = self.GetRenderDev(useShared);
            self.m_useSharedTextCache.store(useShared, std::memory_order_relaxed);

            if (!self.m_loggedRuntimeMode.exchange(true, std::memory_order_relaxed)) {
                core::LogInfo("[HighResText] First PerElementRT upgrade: g_ScreenLayoutMgr=0x%p useSharedTextCache=%u renderDev=0x%p display=%ux%u",
                              self.GetScreenLayoutMgr(),
                              useShared ? 1u : 0u,
                              renderDev,
                              self.m_displayW.load(std::memory_order_relaxed),
                              self.m_displayH.load(std::memory_order_relaxed));
            }

            if (renderDev) {
                // Purge pending queue items and deferred-delete old 1x RTs safely via game's own function.
                DetourReleasePerElementRTs(textObj);

                bool upgradedAny = false;
                for (int i = 0; i < 3; ++i) {
                    if (!present[i] || logicalW[i] == 0 || logicalH[i] == 0) {
                        continue;
                    }
                    const uint32_t hiW = std::min<uint32_t>(static_cast<uint32_t>(logicalW[i]) * 2u, kMaxPerElemDim);
                    const uint32_t hiH = std::min<uint32_t>(static_cast<uint32_t>(logicalH[i]) * 2u, kMaxPerElemDim);
                    void* hiTex = SafeCallCreateRT(renderDev, static_cast<int32_t>(hiW), static_cast<int32_t>(hiH));
                    void* hiSurf = nullptr;
                    if (hiTex && SafeReadPtr(hiTex, kOffTexSurface, hiSurf) && hiSurf) {
                        // Keep logical (W, H) at +0x40/+0x42 so +0xBFE547 resize check never spuriously reallocates!
                        SafeWriteU16(hiTex, kOffTexWidth, logicalW[i]);
                        SafeWriteU16(hiTex, kOffTexHeight, logicalH[i]);
                        SafeWritePtr(textObj, kTextRtSlotOffsets[i], hiTex);

                        PerElemSurfaceEntry entry{};
                        entry.physW = hiW;
                        entry.physH = hiH;
                        entry.scaleX = static_cast<float>(hiW) / static_cast<float>(logicalW[i]);
                        entry.scaleY = static_cast<float>(hiH) / static_cast<float>(logicalH[i]);

                        {
                            std::lock_guard<std::mutex> lock(self.m_mutex);
                            if (self.m_perElemSurfaces.size() >= kMaxPerElemEntries) {
                                self.m_perElemSurfaces.erase(self.m_perElemSurfaces.begin());
                            }
                            self.m_perElemSurfaces[hiSurf] = entry;
                            self.m_perElemTrackedCount.store(static_cast<uint32_t>(self.m_perElemSurfaces.size()),
                                                             std::memory_order_relaxed);
                        }

                        self.m_perElemUpgradedCount.fetch_add(1u, std::memory_order_relaxed);
                        self.m_activeThisSession.store(true, std::memory_order_relaxed);
                        self.m_activeScale.store(entry.scaleX, std::memory_order_relaxed);
                        upgradedAny = true;
                    } else {
                        // Fallback: allocate 1x RT so the slot is never left null unexpectedly.
                        void* fbTex = SafeCallCreateRT(renderDev, static_cast<int32_t>(logicalW[i]), static_cast<int32_t>(logicalH[i]));
                        if (fbTex) {
                            SafeWritePtr(textObj, kTextRtSlotOffsets[i], fbTex);
                        }
                    }
                }

                if (upgradedAny) {
                    static std::atomic<bool> s_loggedFirstElem{false};
                    if (!s_loggedFirstElem.exchange(true, std::memory_order_relaxed)) {
                        core::LogInfo("[HighResText] PerElementRT supersampling active (first element logical %ux%u -> %ux%u).",
                                      logicalW[0], logicalH[0],
                                      std::min<uint32_t>(logicalW[0] * 2u, kMaxPerElemDim),
                                      std::min<uint32_t>(logicalH[0] * 2u, kMaxPerElemDim));
                    }
                }
            }
        }
    }

    g_origSubmitPerElementRT(textObj, param);
}

void __fastcall P5SHighResText::DetourReleasePerElementRTs(void* textObj) {
    auto& self = P5SHighResText::Get();
    if (textObj && self.m_perElemTrackedCount.load(std::memory_order_relaxed) != 0u) {
        void* surfsToRemove[3]{};
        int removeCount = 0;
        for (int i = 0; i < 3; ++i) {
            void* tex = nullptr;
            void* surf = nullptr;
            if (SafeReadPtr(textObj, kTextRtSlotOffsets[i], tex) && tex &&
                SafeReadPtr(tex, kOffTexSurface, surf) && surf) {
                surfsToRemove[removeCount++] = surf;
            }
        }
        if (removeCount > 0) {
            std::lock_guard<std::mutex> lock(self.m_mutex);
            for (int i = 0; i < removeCount; ++i) {
                self.m_perElemSurfaces.erase(surfsToRemove[i]);
            }
            self.m_perElemTrackedCount.store(static_cast<uint32_t>(self.m_perElemSurfaces.size()),
                                             std::memory_order_relaxed);
        }
    }

    g_origReleasePerElemRTs(textObj);
}

uint8_t __fastcall P5SHighResText::DetourBakePerElementRT(
    void* selfPtr,
    uint32_t passMask,
    void* fontRes,
    void* rtSurface,
    uint64_t a5,
    uint64_t a6,
    uint64_t a7,
    uint64_t a8,
    uint64_t a9,
    uint64_t a10,
    uint64_t a11,
    uint64_t a12,
    uint64_t a13) {
    auto& self = P5SHighResText::Get();
    if (rtSurface && self.m_perElemTrackedCount.load(std::memory_order_relaxed) != 0u) {
        PerElemSurfaceEntry entry{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(self.m_mutex);
            auto it = self.m_perElemSurfaces.find(rtSurface);
            if (it != self.m_perElemSurfaces.end()) {
                entry = it->second;
                found = true;
            }
        }

        if (found) {
            uint32_t physW = 0;
            uint32_t physH = 0;
            if (SafeReadU32(rtSurface, kOffSurfPhysWidth, physW) &&
                SafeReadU32(rtSurface, kOffSurfPhysHeight, physH) &&
                physW == entry.physW && physH == entry.physH) {
                ScopedBakeScale guard(entry.scaleX, entry.scaleY);
                return g_origBakePerElementRT(selfPtr, passMask, fontRes, rtSurface,
                                              a5, a6, a7, a8, a9, a10, a11, a12, a13);
            }
        }
    }

    return g_origBakePerElementRT(selfPtr, passMask, fontRes, rtSurface,
                                  a5, a6, a7, a8, a9, a10, a11, a12, a13);
}

HighResTextStatus P5SHighResText::GetStatus() const {
    HighResTextStatus st{};
    uintptr_t base = 0;
    st.supported = VerifySteamV103(base);
    st.hooksActive = m_hookEmitQuad && (m_hookBakeShared || (m_hookBakePerElem && m_hookSubmitPerElem));
    st.activeThisSession = m_activeThisSession.load(std::memory_order_relaxed);
    st.useSharedTextCache = m_useSharedTextCache.load(std::memory_order_relaxed);
    st.sharedCacheSlotCount = m_sharedSlotCount.load(std::memory_order_relaxed);
    st.sharedOrigW = m_sharedOrigW.load(std::memory_order_relaxed);
    st.sharedOrigH = m_sharedOrigH.load(std::memory_order_relaxed);
    st.sharedHiW = m_sharedHiW.load(std::memory_order_relaxed);
    st.sharedHiH = m_sharedHiH.load(std::memory_order_relaxed);
    st.perElemUpgradedCount = m_perElemUpgradedCount.load(std::memory_order_relaxed);
    st.activeScale = m_activeScale.load(std::memory_order_relaxed);
    return st;
}

void P5SHighResText::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& [renderer, slot] : m_sharedSlots) {
            void* curTex = nullptr;
            if (slot.origTex && SafeReadPtr(renderer, kOffRendererSharedCacheRT, curTex) && curTex == slot.hiTex) {
                SafeWritePtr(renderer, kOffRendererSharedCacheRT, slot.origTex);
            }
        }
        m_sharedSlots.clear();
        m_perElemSurfaces.clear();
    }
    m_sharedSlotCount.store(0, std::memory_order_relaxed);
    m_perElemTrackedCount.store(0, std::memory_order_relaxed);
    m_activeScale.store(1.0f, std::memory_order_relaxed);
    m_fastRenderer.store(nullptr, std::memory_order_release);
    m_fastOrigTex.store(nullptr, std::memory_order_relaxed);
    m_fastHiTex.store(nullptr, std::memory_order_relaxed);

    if (m_gameBase) {
        if (m_hookReleasePerElem) {
            HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaReleasePerElementRTs), "ReleasePerElementRTs");
            m_hookReleasePerElem = false;
        }
        if (m_hookSubmitPerElem) {
            HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaSubmitPerElementRT), "SubmitPerElementRT");
            m_hookSubmitPerElem = false;
        }
        if (m_hookBakePerElem) {
            HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaBakePerElementRT), "BakePerElementRT");
            m_hookBakePerElem = false;
        }
        if (m_hookBakeShared) {
            HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaBakeSharedTextCache), "BakeSharedTextCache");
            m_hookBakeShared = false;
        }
        if (m_hookEmitQuadSingle) {
            HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaEmit2DQuadFloatSingle), "Emit2DQuadFloatSingleColor");
            m_hookEmitQuadSingle = false;
        }
        if (m_hookEmitQuad) {
            HookManager::DisableAndRemove(reinterpret_cast<void*>(m_gameBase + kRvaEmit2DQuadFloat), "Emit2DQuadFloat");
            m_hookEmitQuad = false;
        }
    }
    m_hooksInstalled = false;
}

} // namespace p5s::hooks
