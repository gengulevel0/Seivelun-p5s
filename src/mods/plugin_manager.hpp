#pragma once

#include "seivelun_plugin_api.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace p5s::mods {

struct ModEntry;

struct PluginRuntimeStatus {
    bool loaded = false;
    bool faulted = false;
    uint32_t faultCode = 0;
    std::string faultSite;
};

class PluginManager {
public:
    static PluginManager& Get();

    // Synchronizes loaded plugin DLLs with the active enabled mods list from ModManager.
    // Loads newly enabled plugins and cleanly unloads newly disabled ones.
    void SyncWithMods(const std::vector<ModEntry>& mods, const std::filesystem::path& dataDir, bool loaderEnabled);

    // Unloads all plugins cleanly during framework shutdown.
    void Shutdown();

    bool IsPluginLoaded(const std::string& folderName) const;
    PluginRuntimeStatus GetPluginStatus(const std::string& folderName) const;
    uint32_t GetLoadedPluginCount() const;

    // UI & Runtime dispatchers called by Overlay, D3D11Hook, and Game Adapters
    void DrawMenuSections(float uiScale);
    void DrawPluginMenuSection(const std::string& pluginId, float uiScale);
    void DrawOverlayWindows();
    bool HasOverlayWindows() const;
    bool AnyPluginWantsInput() const;

    void DispatchFrame(float deltaSeconds);
    void DispatchLayoutSubmit(void* layoutSelf, uint32_t vtblRva);
    bool DispatchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

private:
    PluginManager() = default;

    struct LoadedPlugin {
        std::string pluginId;
        std::filesystem::path dllPath;
        HMODULE module = nullptr;
        SeivelunPluginShutdownFn shutdownFn = nullptr;
    };

    struct FaultInfo {
        uint32_t code = 0;
        uintptr_t address = 0;
        std::string site;
    };

    struct MenuSectionEntry {
        std::string pluginId;
        std::string title;
        SeivelunDrawUiFn drawFn = nullptr;
        void* userData = nullptr;
    };

    struct OverlayWindowEntry {
        std::string pluginId;
        SeivelunDrawUiFn drawFn = nullptr;
        void* userData = nullptr;
    };

    struct FrameObserverEntry {
        std::string pluginId;
        SeivelunFrameFn fn = nullptr;
        void* userData = nullptr;
    };

    struct LayoutObserverEntry {
        std::string pluginId;
        SeivelunLayoutSubmitFn fn = nullptr;
        void* userData = nullptr;
    };

    struct WndProcObserverEntry {
        std::string pluginId;
        SeivelunWndProcFn fn = nullptr;
        void* userData = nullptr;
    };

    struct ServiceEntry {
        std::string pluginId;
        void* ifacePtr = nullptr;
        uint32_t ifaceVersion = 0;
    };

    void EnsureHostApiInitialized();
    bool LoadPluginLocked(const ModEntry& mod, const std::filesystem::path& dataDir);
    void UnloadPluginLocked(LoadedPlugin& plugin);
    void UnregisterAllForPlugin(const std::string& pluginId);
    void HandlePluginFault(const std::string& pluginId, const char* site, uint32_t code, uintptr_t address);
    bool IsPluginFaultedFast(const std::string& pluginId) const;

    // Static C ABI thunks exposed in SeivelunHostApi
    static int    ApiGetActiveLanguage();
    static float  ApiGetUiScale();
    static bool   ApiIsMainMenuVisible();
    static void*  ApiGetImGuiContext();
    static void   ApiGetImGuiAllocators(void** outAllocFn, void** outFreeFn, void** outUserData);
    static void   ApiAddFontGlyphText(const char* utf8Text);
    static void   ApiLogInfo(const char* msg);
    static void   ApiLogWarn(const char* msg);
    static void   ApiLogError(const char* msg);
    static bool   ApiSafeReadBytes(uintptr_t addr, void* outBuf, size_t len);
    static bool   ApiSafeWriteBytes(uintptr_t addr, const void* data, size_t len);
    static bool   ApiCreateAndEnableHook(void* target, void* detour, void** outOriginal, const char* name);
    static bool   ApiDisableAndRemoveHook(void* target, const char* name);
    static bool   ApiRegisterMenuSection(const char* pluginId, const char* displayTitle, SeivelunDrawUiFn drawFn, void* userData);
    static bool   ApiRegisterOverlayWindow(const char* pluginId, SeivelunDrawUiFn drawFn, void* userData);
    static bool   ApiRegisterLayoutObserver(const char* pluginId, SeivelunLayoutSubmitFn fn, void* userData);
    static bool   ApiRegisterWndProcObserver(const char* pluginId, SeivelunWndProcFn fn, void* userData);
    static void   ApiUnregisterAll(const char* pluginId);
    static void   ApiSetPluginWantsInput(const char* pluginId, bool wantsInput);

    // ABI v2 thunks
    static size_t ApiPatternScan(uintptr_t start, size_t size, const char* idaPattern, uintptr_t* outMatches, size_t maxMatches);
    static void*  ApiGetD3D11Device();
    static void*  ApiGetD3D11Context();
    static HWND   ApiGetGameHwnd();
    static bool   ApiRegisterFrameObserver(const char* pluginId, SeivelunFrameFn fn, void* userData);
    static bool   ApiRegisterService(const char* pluginId, const char* serviceName, void* ifacePtr, uint32_t ifaceVersion);
    static void*  ApiGetService(const char* serviceName, uint32_t* outIfaceVersion);

    mutable std::mutex m_loadMutex;
    std::unordered_map<std::string, LoadedPlugin> m_loadedPlugins;

    mutable std::shared_mutex m_faultMutex;
    std::unordered_map<std::string, FaultInfo> m_faultedPlugins;

    mutable std::shared_mutex m_cbMutex;
    mutable std::shared_mutex m_execMutex;
    std::vector<MenuSectionEntry> m_menuSections;
    std::vector<OverlayWindowEntry> m_overlayWindows;
    std::vector<FrameObserverEntry> m_frameObservers;
    std::vector<LayoutObserverEntry> m_layoutObservers;
    std::vector<WndProcObserverEntry> m_wndProcObservers;
    std::unordered_set<std::string> m_pluginsWantingInput;
    std::unordered_map<std::string, ServiceEntry> m_services;

    std::atomic<uint32_t> m_frameObserverCount{0};
    std::atomic<uint32_t> m_layoutObserverCount{0};
    std::atomic<uint32_t> m_wndProcObserverCount{0};
    std::atomic<uint32_t> m_overlayWindowCount{0};
    std::atomic<uint32_t> m_inputRequestCount{0};
    std::atomic<uint32_t> m_faultedCount{0};

    std::string m_gameExeNameStorage;
    SeivelunHostApi m_hostApi{};
    bool m_apiInitialized = false;
};

} // namespace p5s::mods
