#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace p5s::hooks {

struct HighResTextStatus {
    bool supported = false;
    bool hooksActive = false;
    bool activeThisSession = false;
    bool useSharedTextCache = false;
    uint32_t sharedCacheSlotCount = 0;
    uint32_t sharedOrigW = 0;
    uint32_t sharedOrigH = 0;
    uint32_t sharedHiW = 0;
    uint32_t sharedHiH = 0;
    uint32_t perElemUpgradedCount = 0;
    float activeScale = 1.0f;
};

class P5SHighResText {
public:
    static P5SHighResText& Get();

    // Called from P5SDisplayFeatures::EnsureRuntimeHooksReady() once game rendering starts.
    void EnsureRuntimeHooksReady();

    // Called whenever SwapChain dimensions are queried or resized.
    void UpdateDisplayDimensions(uint32_t width, uint32_t height);

    HighResTextStatus GetStatus() const;
    void Shutdown();

private:
    P5SHighResText() = default;

    struct SharedCacheSlot {
        void* origTex = nullptr;
        void* hiTex = nullptr;
        uint32_t origW = 0;
        uint32_t origH = 0;
        uint32_t hiW = 0;
        uint32_t hiH = 0;
        float scaleX = 1.0f;
        float scaleY = 1.0f;
    };

    struct PerElemSurfaceEntry {
        uint32_t physW = 0;
        uint32_t physH = 0;
        float scaleX = 1.0f;
        float scaleY = 1.0f;
    };

    bool VerifySteamV103(uintptr_t& outBase) const;
    void* GetScreenLayoutMgr() const;
    void* GetRenderDev(bool& outUseSharedTextCache) const;

    static void __fastcall DetourEmit2DQuadFloat(
        void* cmdBuf,
        const float* posXY8,
        const float* uv8,
        const uint32_t* colors4,
        float z);

    static void __fastcall DetourEmit2DQuadFloatSingleColor(
        void* cmdBuf,
        const float* posXY8,
        const float* uv8,
        uint32_t color,
        float z);

    static uint8_t __fastcall DetourBakeSharedTextCache(
        void* renderer,
        void* itemList);

    static uint8_t __fastcall DetourBakePerElementRT(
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

    static void __fastcall DetourSubmitPerElementRT(
        void* textObj,
        void* param);

    static void __fastcall DetourReleasePerElementRTs(
        void* textObj);

    mutable bool m_checked = false;
    mutable bool m_supported = false;
    mutable uintptr_t m_gameBase = 0;

    bool m_hooksInstalled = false;
    bool m_hookEmitQuad = false;
    bool m_hookEmitQuadSingle = false;
    bool m_hookBakeShared = false;
    bool m_hookBakePerElem = false;
    bool m_hookSubmitPerElem = false;
    bool m_hookReleasePerElem = false;

    std::atomic<uint32_t> m_displayW{1920};
    std::atomic<uint32_t> m_displayH{1080};
    std::atomic<bool> m_loggedRuntimeMode{false};
    std::atomic<bool> m_activeThisSession{false};
    std::atomic<bool> m_useSharedTextCache{false};
    std::atomic<uint32_t> m_sharedSlotCount{0};
    std::atomic<uint32_t> m_sharedOrigW{0};
    std::atomic<uint32_t> m_sharedOrigH{0};
    std::atomic<uint32_t> m_sharedHiW{0};
    std::atomic<uint32_t> m_sharedHiH{0};
    std::atomic<uint32_t> m_perElemUpgradedCount{0};
    std::atomic<uint32_t> m_perElemTrackedCount{0};
    std::atomic<float> m_activeScale{1.0f};

    // Lock-free 1-slot fast path for the primary SharedTextCache renderer
    std::atomic<void*> m_fastRenderer{nullptr};
    std::atomic<void*> m_fastOrigTex{nullptr};
    std::atomic<void*> m_fastHiTex{nullptr};
    std::atomic<float> m_fastScaleX{1.0f};
    std::atomic<float> m_fastScaleY{1.0f};

    mutable std::mutex m_mutex;
    std::unordered_map<void*, SharedCacheSlot> m_sharedSlots;
    std::unordered_map<void*, PerElemSurfaceEntry> m_perElemSurfaces;
};

} // namespace p5s::hooks
