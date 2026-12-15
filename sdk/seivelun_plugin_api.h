#pragma once

// ============================================================================
// Seivelun Framework Native Plugin API (C ABI v2 — Append-Only Compatible with v1)
//
// Standalone C/C++ DLL mods placed in Seivelun\mods\<ModName>\ can:
//   - Render ImGui UI embedded directly inside Seivelun's Mod Loader panel
//   - Render standalone floating ImGui windows (with automatic cursor/input lock)
//   - Receive per-frame Present tick callbacks & WndProc hotkey callbacks
//   - Observe game-specific UI layout submission events (when provided by host)
//   - Install/remove MinHook detours via the shared Seivelun HookManager
//   - Scan module memory with IDA-style byte patterns ("48 8B ? ? E8 ??")
//   - Access the host D3D11 device/context/HWND for custom textures/overlays
//   - Publish & consume cross-plugin interfaces via the Seivelun Service Bus
//   - Register extra UTF-8 glyph text into the shared ImGui font atlas
//   - Safely read/write memory and log into Seivelun.log
//
// Compatibility rule:
//   v2 is strictly append-only relative to v1. Plugins should check:
//     api->apiVersion >= 1 && api->structSize >= SEIVELUN_API_SIZE_V1
//   (or SEIVELUN_API_SIZE_V2 when using v2 fields).
// ============================================================================

#include <windows.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SEIVELUN_PLUGIN_API_MIN_VERSION 1u
#define SEIVELUN_PLUGIN_API_VERSION     2u

// Matches p5s::core::Language resolved values
typedef enum SeivelunLanguage {
    SEIVELUN_LANG_AUTO = 0,
    SEIVELUN_LANG_ZH_CN = 1,
    SEIVELUN_LANG_EN_US = 2,
    SEIVELUN_LANG_JA_JP = 3,
    SEIVELUN_LANG_KO_KR = 4,
    SEIVELUN_LANG_FR_FR = 5,
    SEIVELUN_LANG_IT_IT = 6,
    SEIVELUN_LANG_DE_DE = 7,
    SEIVELUN_LANG_ES_ES = 8
} SeivelunLanguage;

typedef void (*SeivelunDrawUiFn)(void* userData);
typedef void (*SeivelunFrameFn)(float deltaSeconds, void* userData);
typedef void (*SeivelunLayoutSubmitFn)(void* layoutSelf, uint32_t vtblRva, void* userData);
// Return true to consume the message (stop game from seeing it)
typedef bool (*SeivelunWndProcFn)(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, void* userData);

typedef struct SeivelunPluginContext {
    uint32_t structSize;
    const char* pluginId;       // Unique folder name inside Seivelun\mods\ (UTF-8)
    const char* modDirUtf8;     // Full path to this mod's folder (UTF-8)
    const char* dataDirUtf8;    // Full path to Seivelun\ data directory (UTF-8)
} SeivelunPluginContext;

typedef struct SeivelunHostApi {
    // ---- ABI v1 (stable offsets, never reorder) ----
    uint32_t apiVersion;        // Host API version (SEIVELUN_PLUGIN_API_VERSION)
    uint32_t structSize;        // sizeof(SeivelunHostApi)
    const char* frameworkVersion;

    // Target game process metadata
    uintptr_t gameBase;         // Base address of main game executable
    uint32_t gameTimeDateStamp; // PE TimeDateStamp (e.g. 0x6152B712 for P5S Steam v1.03)
    bool isSteamV103;           // Legacy convenience flag (true for verified P5S Steam v1.03)

    // Framework UI state
    int   (*GetActiveLanguage)(void);
    float (*GetUiScale)(void);
    bool  (*IsMainMenuVisible)(void);

    // ImGui context sharing across DLL boundary:
    // Plugins statically linking core Dear ImGui v1.91.8 must call:
    //   ImGui::SetCurrentContext((ImGuiContext*)api->GetImGuiContext());
    //   ImGui::SetAllocatorFunctions((ImGuiMemAllocFunc)allocFn, (ImGuiMemFreeFunc)freeFn, userData);
    // before issuing any ImGui calls inside Draw callbacks.
    void* (*GetImGuiContext)(void);
    void  (*GetImGuiAllocators)(void** outAllocFn, void** outFreeFn, void** outUserData);

    // Register UTF-8 text whose unique characters should be included in Seivelun's shared ImGui font atlas.
    // Safe to call from any thread; atlas rebuild happens automatically between frames.
    void  (*AddFontGlyphText)(const char* utf8Text);

    // Logging to Seivelun.log
    void  (*LogInfo)(const char* msg);
    void  (*LogWarn)(const char* msg);
    void  (*LogError)(const char* msg);

    // Safe memory access (ReadProcessMemory / VirtualProtect guarded)
    bool  (*SafeReadBytes)(uintptr_t addr, void* outBuf, size_t len);
    bool  (*SafeWriteBytes)(uintptr_t addr, const void* data, size_t len);

    // Shared MinHook wrapper
    bool  (*CreateAndEnableHook)(void* target, void* detour, void** outOriginal, const char* name);
    bool  (*DisableAndRemoveHook)(void* target, const char* name);

    // UI & Runtime Callbacks (all callbacks are SEH-sandboxed by the host!)
    // 1. Embedded collapsible section rendered inside Seivelun's Mod Loader under this mod's card
    bool  (*RegisterMenuSection)(const char* pluginId, const char* displayTitle, SeivelunDrawUiFn drawFn, void* userData);
    // 2. Standalone overlay window rendered each frame (even when main Seivelun menu is hidden)
    bool  (*RegisterOverlayWindow)(const char* pluginId, SeivelunDrawUiFn drawFn, void* userData);
    // 3. Per-frame game layout observer (P5S: CScreenLayoutLayer::SubmitToRenderQueue on UI thread)
    bool  (*RegisterLayoutObserver)(const char* pluginId, SeivelunLayoutSubmitFn fn, void* userData);
    // 4. WndProc observer (called even when Seivelun menu is hidden, e.g., for plugin hotkeys)
    bool  (*RegisterWndProcObserver)(const char* pluginId, SeivelunWndProcFn fn, void* userData);

    // Remove all callbacks, services & input locks registered by pluginId
    void  (*UnregisterAll)(const char* pluginId);

    // Tell Seivelun whether this plugin currently displays an interactive standalone window
    // that needs mouse cursor visibility + game mouse/input locking.
    void  (*SetPluginWantsInput)(const char* pluginId, bool wantsInput);

    // ---- ABI v2 additions ----
    const char* gameId;         // Lowercase target game identifier (e.g. "p5s")
    const char* gameExeName;    // Main executable name (e.g. "game.exe")
    size_t      gameImageSize;  // Main module SizeOfImage in bytes

    // IDA-style byte signature scan ("48 8B 05 ? ? ? ? E8 ?? ?? ?? ??"); returns count written to outMatches.
    // Pass start == 0 and/or size == 0 to default to the main game module range.
    size_t (*PatternScan)(uintptr_t start, size_t size, const char* idaPattern, uintptr_t* outMatches, size_t maxMatches);

    // Host graphics/window accessors (may return NULL until SwapChain::Present initializes)
    void* (*GetD3D11Device)(void);
    void* (*GetD3D11Context)(void);
    HWND  (*GetGameHwnd)(void);

    // Per-frame tick callback invoked once per SwapChain::Present (even when overlay is hidden)
    bool  (*RegisterFrameObserver)(const char* pluginId, SeivelunFrameFn fn, void* userData);

    // Cross-plugin Service Bus: allows plugins to publish versioned C interfaces
    // consumable by other plugins without coupling into Seivelun core.
    // Registered services are automatically removed if the provider plugin unloads or faults.
    bool  (*RegisterService)(const char* pluginId, const char* serviceName, void* ifacePtr, uint32_t ifaceVersion);
    void* (*GetService)(const char* serviceName, uint32_t* outIfaceVersion);
} SeivelunHostApi;

#define SEIVELUN_API_SIZE_V1 (offsetof(SeivelunHostApi, SetPluginWantsInput) + sizeof(((SeivelunHostApi*)0)->SetPluginWantsInput))
#define SEIVELUN_API_SIZE_V2 sizeof(SeivelunHostApi)

// Required DLL export: return true if initialized successfully
typedef bool (*SeivelunPluginInitFn)(const SeivelunHostApi* api, const SeivelunPluginContext* ctx);
// Optional DLL export: clean up hooks/resources before DLL unload
typedef void (*SeivelunPluginShutdownFn)(void);

#ifdef __cplusplus
}
#endif
